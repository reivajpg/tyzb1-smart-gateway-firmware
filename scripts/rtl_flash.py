#!/usr/bin/env python3
"""Guarded RTL8721D (AmebaD) flash writer for the TYZB1 gateway.

Every byte sent to the chip passes through WriteGuard, which allows the
read-only commands plus sector erase and flash writes strictly inside the ranges of the plan,
and refuses everything else (status-register writes, dword writes, eFuse/OTP style access,
anything outside the plan, and the protected Tuya key/config area at the top of the flash).

  flash PLAN.json   erase + write the plan's images, verify by read-back and device checksum
  flash --over-tyzb1 PLAN.json   the same over an earlier TYZB1 flash (keeps the Wi-Fi credentials)
  restore --range A-B ...  write the ranges of the preserved original dump back

Both default to a dry run: the chip is read and compared with the original dump, nothing
is erased or written. Add `--confirm WRITE` to really write.

The chip must be in UART download mode (see scripts/rtl_readonly.py probe). The original dump
is required: the tool refuses to write unless the chip content in the affected ranges equals
the dump (flash) and the dump must always match the checksum recorded at backup time.
"""
import argparse
import datetime
import hashlib
import io
import json
import os
import struct
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import rtl_readonly as ro  # noqa: E402

rtltool = ro.rtltool
log = ro.log

FLASH_BASE = 0x08000000
SECTOR = 4096
FLASH_SIZE = 0x800000
BOARD_ID = "TYZB1"
BOOT_SIG = (0x96969999, 0xFC66CC3F)
IMAGE2_SIG = b"81958711"
IMAGE2_ADDRESSES = {
    "KM0 XIP": 0x0C000020,
    "KM0 RAM": 0x00084000,
    "KM4 XIP": 0x0E000020,
    "KM4 RAM": 0x10005000,
    "KM4 PSRAM": 0x02000020,
}
PINNED_BOOT_SHA256 = {
    "km0_boot": "417bf401dc50d079bb09655c6c445bdd4b0e11c553c29dd90338f511d64be2e7",
    "km4_boot": "1d08b3aa451f9977bdc5d8f67ce339e8f256418c4b49a3b82af10d5d4eb6f7a4",
}
# Tuya key/config records near the top of the flash: never erased or written by this tool.
PROTECTED = ((0x7D7000, 0x800000),)
DEFAULT_DUMP = os.path.join(HERE, "..", "dumps", "original", "original-1.bin")
CONFIRM_WORD = "WRITE"
ERASE_TRIES = 3
# --preflight-end may not stop below this: every write window and the credential record.
MIN_PREFLIGHT_END = 0x262000
# The stock Tuya application keeps writing its runtime data (UF/RCD/KV) here while it runs, so a
# later full read of the same chip may differ from the preserved original only inside this area.
TUYA_RUNTIME_DATA = (0x500000, 0x800000)


class PlanError(ValueError):
    pass


def round_up(value, unit=SECTOR):
    return (value + unit - 1) // unit * unit


def check_ranges(ranges, flash_size, protected=PROTECTED):
    """Validate sector-aligned, in-bounds, non-overlapping, non-protected ranges."""
    last = 0
    for start, end in sorted(ranges):
        if start % SECTOR or end % SECTOR or start >= end:
            raise PlanError("range 0x%x-0x%x is not sector aligned or empty" % (start, end))
        if end > flash_size:
            raise PlanError("range 0x%x-0x%x is beyond the flash (0x%x)" % (start, end, flash_size))
        if start < last:
            raise PlanError("ranges overlap at 0x%x" % start)
        for p_start, p_end in protected:
            if start < p_end and end > p_start:
                raise PlanError("range 0x%x-0x%x touches the protected area 0x%x-0x%x" % (
                    start, end, p_start, p_end))
        last = end
    return sorted(ranges)


class WriteGuard:
    """Decides which transmissions may reach the chip."""

    def __init__(self, ranges, flash_size=FLASH_SIZE):
        self.ranges = check_ranges(ranges, flash_size)
        self.flash_size = flash_size
        self.erased = []
        self.written = []

    def _inside(self, start, end, what):
        for r_start, r_end in self.ranges:
            if r_start <= start and end <= r_end:
                return
        raise ro.Blocked("%s of 0x%x-0x%x is outside the plan" % (what, start, end))

    def check(self, data):
        data = bytes(data)
        if not data:
            raise ro.Blocked("empty write")
        try:
            ro.check_tx(data)
            return
        except ro.Blocked:
            pass
        cmd, size = data[0], len(data)
        if cmd == 0x17 and size == 6:  # erase flash sectors
            low, high, count = struct.unpack("<HBH", data[1:])
            address = low | high << 16
            if count != 1 or address % SECTOR:
                raise ro.Blocked("erase must be exactly one aligned sector, got 0x%x x%d" % (address, count))
            self._inside(address, address + SECTOR, "erase")
            self.erased.append(address)
            return
        if cmd in (0x01, 0x02) and size == (136 if cmd == 0x01 else 1032):
            if data[1] ^ data[2] != 0xFF:
                raise ro.Blocked("bad XMODEM sequence bytes")
            address = struct.unpack("<I", data[3:7])[0]
            if FLASH_BASE <= address < FLASH_BASE + self.flash_size:
                offset = address - FLASH_BASE
                self._inside(offset, offset + size - 8, "write")
                self.written.append(offset)
                return
        raise ro.Blocked("command 0x%02x (%d bytes) is not allowed" % (cmd, size))


class WritePort(ro.GuardedPort):
    def __init__(self, port, guard):
        super().__init__(port)
        object.__setattr__(self, "_guard", guard)

    def write(self, data):
        self._guard.check(data)
        return self._inner.write(data)


def attach_write(rtl, guard):
    rtl._port = WritePort(rtl._port, guard)
    rtltool.rtl = rtl
    rtltool.RTLZ_FLOADER = ro.LOADER
    return rtl


def load_original(path, expected_sha256):
    with open(path, "rb") as fh:
        data = fh.read()
    if len(data) != FLASH_SIZE:
        raise PlanError("%s is not a full 8 MiB flash dump" % path)
    if hashlib.sha256(data).hexdigest() != expected_sha256.lower():
        raise PlanError("%s is not the preserved original dump (SHA-256 differs)" % path)
    return data


def load_snapshot(path, original, runtime=TUYA_RUNTIME_DATA):
    """A later full read of this chip, used as the preflight reference instead of the original.

    It must have the original's size and may differ from it only inside the Tuya runtime data
    area; every write and restore window keeps coming from the preserved original.
    """
    with open(path, "rb") as fh:
        data = fh.read()
    if len(data) != len(original):
        raise PlanError("%s is not a full read of the chip (size %d)" % (path, len(data)))
    lo, hi = runtime
    if data[:lo] != original[:lo] or data[hi:] != original[hi:]:
        first = next(i for i in range(len(data)) if data[i] != original[i] and not lo <= i < hi)
        raise PlanError("%s differs from the original outside the Tuya runtime data area at 0x%06x"
                        % (path, first))
    return data


def load_plan(path, flash_size=FLASH_SIZE):
    """Return a list of (name, offset, data) after checking every hash and range."""
    with open(path) as fh:
        plan = json.load(fh)
    if not isinstance(plan, dict) or plan.get("board") != BOARD_ID:
        raise PlanError("plan is not marked for " + BOARD_ID)
    base = os.path.dirname(os.path.abspath(path))
    images = []
    for item in plan["images"]:
        with open(os.path.join(base, item["file"]), "rb") as fh:
            data = fh.read()
        if hashlib.sha256(data).hexdigest() != item["sha256"]:
            raise PlanError("%s does not match its SHA-256 in the plan" % item["file"])
        offset = int(item["offset"], 0)
        if not data:
            raise PlanError("%s is empty" % item["file"])
        images.append((item.get("name", item["file"]), offset, data))
    check_ranges([(o, o + round_up(len(d))) for _, o, d in images], flash_size)
    return images


# Physical map is independent of the manifest supplied by the caller.
FLASH_WINDOWS = {
    "km0_boot": (0x000000, 0x002000),
    "km4_boot": (0x004000, 0x006000),
    "image2": (0x006000, 0x0FC000),
    "erase-sdk-settings": (0x0FC000, 0x107000),
}
# Exclusive end of what the firmware's own LAN OTA may write: the SDK slots
# OTA1 0x006000-0x0FC000 and OTA2 0x106000-0x1FC000 (GW_OTA_SLOT_B_END in
# fw/component/common/example/gw_prov/gw_prov_ota.h). Restore covers it; writes do not.
RUNTIME_OTA_END = 0x1FC000
RESTORE_WINDOWS = ((0, 0x2000), (0x4000, RUNTIME_OTA_END), (0x260000, 0x262000))
# The TYZB1 firmware's credential record (GW_PROV_RECORD_A/B in gw_prov_config.h).
TYZB1_CREDENTIALS = (0x260000, 0x262000)


def tyzb1_runtime_ranges(images):
    """What a running TYZB1 build (tyzb1-v1.0 and later) may itself have changed outside the
    plan's write ranges, so `flash --over-tyzb1` does not compare it with the reference:
    the rest of slot A behind the new image2 (an earlier, longer image2 or a runtime OTA into
    OTA1), the OTA2 slot behind the erased header sector (runtime OTA into OTA2) and the
    credential record. Nothing else."""
    ends = [o + round_up(len(d)) for n, o, d in images if n == "image2"]
    if len(ends) != 1:
        raise PlanError("--over-tyzb1 needs exactly one image2 entry")
    ranges = [(FLASH_WINDOWS["erase-sdk-settings"][1], RUNTIME_OTA_END), TYZB1_CREDENTIALS]
    if ends[0] < FLASH_WINDOWS["image2"][1]:
        ranges.insert(0, (ends[0], FLASH_WINDOWS["image2"][1]))
    return ranges


def check_previous_tyzb1(name, current, expected, body_len=None):
    """`flash --over-tyzb1`: what a plan window must hold before it is rewritten.

    Boot windows: the pinned TYZB1 bootloader being written (it never changes). Bytes behind it
    in the window are not compared: before f8eb12f the flasher left a stale copy of the previous
    XMODEM packet there (0x1080-0x1400, 0x5080-0x53a0 on the board); the whole window is rewritten.
    image2: a TYZB1 image2 (signature intact, or word 0 cleared by a runtime OTA slot switch)
    that carries the board identity. erase-sdk-settings: anything; the running SDK writes its
    settings, FTL and fast-connect sectors there and a runtime OTA writes the OTA2 header sector."""
    if name in ("km0_boot", "km4_boot"):
        # The pinned bootloader, or an interrupted earlier --over-tyzb1 write of it: that write
        # only ever erases/programs these windows, so an erased or partly written window is
        # also accepted. The image2
        # identity and the comparison of everything else still decide that this is the board.
        n = len(expected) if body_len is None else body_len
        if len(current) != len(expected):
            return False
        # A NOR erase only sets bits, so an interrupted erase leaves each byte between the
        # bootloader byte and 0xFF: every bit set in the bootloader is still set.
        return current[:n] == expected[:n] or all(
            c & e == e for c, e in zip(current[:n], expected[:n]))
    if name == "image2":
        return (current[:8] in (IMAGE2_SIG, b"\0\0\0\0" + IMAGE2_SIG[4:]) and
                BOARD_ID.encode("ascii") in current)
    return name == "erase-sdk-settings"


def _check_boot_image(name, data, dest):
    if len(data) < 64:
        raise PlanError("%s is too small for a boot image" % name)
    sig1, sig2, size, address = struct.unpack_from("<IIII", data, 0)
    if (sig1, sig2) != BOOT_SIG or address != dest:
        raise PlanError("%s has an invalid Realtek boot header" % name)
    second = 32 + size
    if second + 32 > len(data) or struct.unpack_from("<II", data, second) != BOOT_SIG:
        raise PlanError("%s has no valid second boot segment" % name)


def validate_image2(data):
    """Validate KM0/KM4 XIP and RAM segments, the PSRAM trailer, and padding."""
    def segment(label, offset, allow_empty=False):
        if offset + 32 > len(data) or data[offset:offset + 8] != IMAGE2_SIG:
            raise PlanError("image2 has no %s header" % label)
        size, address = struct.unpack_from("<II", data, offset + 8)
        if address != IMAGE2_ADDRESSES[label]:
            raise PlanError("image2 %s address is invalid" % label)
        if not allow_empty and size == 0:
            raise PlanError("image2 %s payload is empty" % label)
        end = offset + 32 + size
        if end > len(data):
            raise PlanError("image2 %s payload is truncated" % label)
        return end, offset + 32, end

    km0_xip_end, _, _ = segment("KM0 XIP", 0)
    km0_ram_end, _, _ = segment("KM0 RAM", km0_xip_end)
    km4 = round_up(km0_ram_end)
    if any(byte != 0xFF for byte in data[km0_ram_end:km4]):
        raise PlanError("image2 KM0 padding is invalid")

    km4_xip_end, km4_xip_start, km4_xip_payload_end = segment("KM4 XIP", km4)
    km4_ram_end, _, _ = segment("KM4 RAM", km4_xip_end)
    psram_end, _, _ = segment("KM4 PSRAM", km4_ram_end, allow_empty=True)
    if BOARD_ID.encode("ascii") not in data[km4_xip_start:km4_xip_payload_end]:
        raise PlanError("image2 does not contain the TYZB1 board identity in KM4 XIP")

    padded_end = round_up(psram_end)
    if len(data) != padded_end or any(byte != 0xFF for byte in data[psram_end:padded_end]):
        raise PlanError("image2 trailing data or padding is invalid")


def check_board_images(op, images):
    if op == "flash" and (len(images) != len(FLASH_WINDOWS) or
                          {name for name, _, _ in images} != set(FLASH_WINDOWS)):
        raise PlanError("plan must contain the four TYZB1 images")
    for name, start, data in images:
        end = start + round_up(len(data))
        if op == "restore":
            if not any(a <= start < end <= b for a, b in RESTORE_WINDOWS):
                raise PlanError("restore outside reviewed board windows")
        else:
            a, b = FLASH_WINDOWS[name]
            if start != a or end > b:
                raise PlanError("image outside its board window")
            if name in PINNED_BOOT_SHA256 and hashlib.sha256(data).hexdigest() != PINNED_BOOT_SHA256[name]:
                raise PlanError("%s differs from the pinned TYZB1 bootloader" % name)
            if name == "km0_boot":
                _check_boot_image(name, data, 0x08000020)
            elif name == "km4_boot":
                _check_boot_image(name, data, 0x08004020)
            elif name == "image2":
                validate_image2(data)
            if name == "erase-sdk-settings" and (len(data) != b - a or data.strip(b"\xff")):
                raise PlanError("invalid SDK settings erase")


def sector_range(offset, length):
    return offset, offset + round_up(length)


def write_images(rtl, guard, images, original, confirm, expect_original, flash_size, baud=115200,
                 reference=None, over_tyzb1=False, extra_skip=(), any_boot_window=False):
    """Core flow shared by flash and restore. images: (name, offset, data).

    reference: what the chip must hold outside the plan (default: the original dump).
    over_tyzb1: the plan windows may hold an earlier TYZB1 flash instead of the original
    (check_previous_tyzb1) and tyzb1_runtime_ranges() are not compared."""
    reference = original if reference is None else reference
    ranges = [sector_range(o, len(d)) for _, o, d in images]
    skip = [*(tyzb1_runtime_ranges(images) if over_tyzb1 else ()), *extra_skip]
    ro.start_loader(rtl, baud)
    status = [(rtl.GetFlashStatus(n) or b"").hex() for n in range(3)]
    if any(len(value) != 2 for value in status):
        raise RuntimeError("could not read flash status registers")
    log("flash status registers before: %s" % status)

    # Confirm the target against the immutable bytes before the first erase,
    # including a restore where changed bytes inside the plan are expected.
    verify_rest(rtl, reference, ranges, flash_size, skip=skip)
    for name, offset, data in images:
        start, end = sector_range(offset, len(data))
        current = ro.read_range(rtl, start, end - start)
        if over_tyzb1:
            expected = data + b"\xFF" * (end - start - len(data))
            if any_boot_window and name in ("km0_boot", "km4_boot"):
                log("%s: window content not checked (--any-boot-window); it is rewritten" % name)
            elif not check_previous_tyzb1(name, current, expected, len(data)):
                raise RuntimeError("%s: the chip does not hold an earlier TYZB1 flash at 0x%06x-0x%06x; "
                                   "refusing to write" % (name, start, end))
        elif expect_original and current != original[start:end]:
            raise RuntimeError("%s: the chip does not hold the original data at 0x%06x-0x%06x; "
                               "refusing to write" % (name, start, end))
        log("%s: 0x%06x-0x%06x read back %s" % (
            name, start, end, "equals the original dump" if current == original[start:end] else
            "holds an earlier TYZB1 flash" if over_tyzb1 else "differs"))
    if not confirm:
        log("DRY RUN: would erase and write %s. Nothing was changed." % ", ".join(
            "%s 0x%06x-0x%06x" % (n, o, o + round_up(len(d))) for n, o, d in images))
        return {"dry_run": True}

    for name, offset, data in images:
        start, end = sector_range(offset, len(data))
        log("%s: erasing 0x%06x-0x%06x" % (name, start, end))
        for sector in range(start, end, SECTOR):
            # A sector erase is idempotent, so a lost acknowledgement (a dropped byte on the
            # serial link) is retried instead of aborting mid-plan.
            for attempt in range(1, ERASE_TRIES + 1):
                rtl._port.reset_input_buffer()
                if rtl.EraseSectorsFlash(sector, SECTOR):
                    break
                log("%s: erase of 0x%06x not acknowledged (attempt %d of %d)" % (
                    name, sector, attempt, ERASE_TRIES))
                time.sleep(1)
            else:
                raise RuntimeError("erase failed at 0x%06x" % sector)
        log("%s: writing %d bytes at 0x%06x" % (name, len(data), offset))
        # Send only full 1024-byte XMODEM packets: the AmebaD flashloader programs a final 128-byte
        # packet as a whole 1024-byte buffer with stale bytes from the previous packet. The 0xFF padding stays inside the erased sector range.
        payload = data + b"\xFF" * (-len(data) % 1024)
        if not rtl.WriteBlockFlash(io.BytesIO(payload), FLASH_BASE + offset, len(payload)):
            raise RuntimeError("write failed in %s" % name)
        rtl._port.reset_input_buffer()

    ro.start_loader(rtl, baud)  # the loader answers again after the EOT
    for name, offset, data in images:
        start, end = sector_range(offset, len(data))
        expected = data + b"\xFF" * (end - start - len(data))
        back = ro.read_range(rtl, start, end - start)
        remote = rtl.FlashWrChkSum(start, end - start)
        if back != expected:
            first = next(i for i in range(len(expected)) if back[i] != expected[i])
            raise RuntimeError("VERIFY FAILED in %s: first difference at 0x%06x" % (name, start + first))
        if remote is None or remote[0] != ro.word_sum(back):
            raise RuntimeError("VERIFY FAILED in %s: device checksum disagrees" % name)
        log("%s: verified by read-back and device checksum" % name)
    after = [(rtl.GetFlashStatus(n) or b"").hex() for n in range(3)]
    if after != status:
        raise RuntimeError("flash status registers changed: %s -> %s" % (status, after))
    log("flash status registers unchanged")
    return {"dry_run": False, "ranges": ranges, "status": status}


def verify_rest(rtl, original, ranges, flash_size, chunk=0x10000, skip=()):
    """Read the flash outside the written ranges (and the skip ranges) and compare with the
    original dump."""
    cursor = 0
    for start, end in [*sorted([*ranges, *skip]), (flash_size, flash_size)]:
        for offset in range(cursor, start, chunk):
            length = min(chunk, start - offset)
            if ro.read_range(rtl, offset, length) != original[offset:offset + length]:
                raise RuntimeError("regions outside the plan differ from the original at 0x%06x" % offset)
        cursor = max(cursor, end)
    log("everything outside the written ranges%s equals the original dump" % (
        " and the TYZB1 runtime areas %s" % ", ".join("0x%06x-0x%06x" % r for r in skip) if skip else ""))


def run(op, port_name, plan_images, original, confirm, check_rest, flash_size=FLASH_SIZE, baud=115200,
        report_dir=None, reference=None, over_tyzb1=False, preflight_end=None, any_boot_window=False):
    if over_tyzb1 and op != "flash":
        raise PlanError("--over-tyzb1 applies to flash only")
    if any_boot_window and not over_tyzb1:
        raise PlanError("--any-boot-window needs --over-tyzb1")
    if preflight_end is not None and (not over_tyzb1 or preflight_end % SECTOR or
                                      not MIN_PREFLIGHT_END <= preflight_end <= flash_size):
        raise PlanError("--preflight-end needs --over-tyzb1 and a sector address in 0x%x..0x%x"
                        % (MIN_PREFLIGHT_END, flash_size))
    if flash_size == FLASH_SIZE:
        check_board_images(op, plan_images)
    # Re-flash over our own build on a flaky link: the area above --preflight-end has just been
    # compared in full by an earlier preflight of the same download session and is never written.
    extra_skip = [(preflight_end, flash_size)] if preflight_end is not None and preflight_end < flash_size else []
    skip = [*(tyzb1_runtime_ranges(plan_images) if over_tyzb1 else ()), *extra_skip]
    ranges = [sector_range(o, len(d)) for _, o, d in plan_images]
    guard = WriteGuard(ranges, flash_size)
    rtl = attach_write(rtltool.RTLXMD(port_name, timeout=3), guard) if isinstance(port_name, str) else \
        attach_write(port_name, guard)
    try:
        result = write_images(rtl, guard, plan_images, original, confirm, op == "flash", flash_size, baud,
                              reference, over_tyzb1, extra_skip, any_boot_window)
        if confirm and check_rest:
            verify_rest(rtl, original if reference is None else reference, ranges, flash_size, skip=skip)
        result["erased_sectors"] = len(guard.erased)
        result["written_packets"] = len(guard.written)
    finally:
        try:
            rtl.RestoreBaud()
        except Exception:  # noqa: BLE001 - best effort, never mask the real error
            pass
    if report_dir and confirm:
        os.makedirs(report_dir, exist_ok=True)
        name = os.path.join(report_dir, "%s-%s.json" % (op, datetime.datetime.now().strftime("%Y%m%d-%H%M%S")))
        with open(name, "w") as fh:
            json.dump({"op": op, "over_tyzb1": over_tyzb1, "images": [(n, hex(o), len(d), hashlib.sha256(d).hexdigest())
                                            for n, o, d in plan_images], **{
                k: v for k, v in result.items() if k != "ranges"}}, fh, indent=2)
        log("report written to " + name)
    return result


def parse_range(text):
    start, end = text.split("-")
    return int(start, 0), int(end, 0)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default="/dev/serial0")
    ap.add_argument("--original", default=DEFAULT_DUMP)
    ap.add_argument("--original-sha256", required=True, help="SHA-256 recorded after comparing two full backups")
    ap.add_argument("--snapshot", help="later full read of this chip; may differ from the original only "
                    "in the Tuya runtime data area 0x500000-0x800000; used as the preflight reference")
    ap.add_argument("--confirm", default="", help="type %s to really write" % CONFIRM_WORD)
    ap.add_argument("--verify-rest", action="store_true", help="after writing, re-read everything else (13 min)")
    ap.add_argument("--report-dir", default=os.path.join(HERE, "..", "logs"))
    sub = ap.add_subparsers(dest="op", required=True)
    f = sub.add_parser("flash")
    f.add_argument("--over-tyzb1", action="store_true",
                   help="the chip holds an earlier TYZB1 flash: accept it in the plan windows and do not "
                   "compare the slot A tail, the OTA2 slot 0x107000-0x1FC000 or the credentials "
                   "0x260000-0x262000 (they are not written)")
    f.add_argument("--preflight-end", type=lambda x: int(x, 0),
                   help="with --over-tyzb1: compare the chip only below this address (>= 0x262000), "
                   "for a retry after a full preflight in the same download session")
    f.add_argument("--any-boot-window", action="store_true",
                   help="with --over-tyzb1: do not check what the two bootloader windows hold (after an "
                   "interrupted write left foreign bytes there); image2 identity and the comparison "
                   "of everything else still apply")
    f.add_argument("plan")
    r = sub.add_parser("restore")
    r.add_argument("--range", action="append", required=True, type=parse_range, dest="ranges")
    args = ap.parse_args()
    os.umask(0o077)
    confirm = args.confirm == CONFIRM_WORD
    if args.confirm and not confirm:
        sys.exit("--confirm must be exactly %s" % CONFIRM_WORD)
    try:
        original = load_original(args.original, args.original_sha256)
        reference = load_snapshot(args.snapshot, original) if args.snapshot else None
        if args.op == "flash":
            images = load_plan(args.plan)
        else:
            images = [("restore-0x%x" % s, s, original[s:e]) for s, e in check_ranges(args.ranges, FLASH_SIZE)]
        run(args.op, args.port, images, original, confirm, args.verify_rest, report_dir=args.report_dir,
            reference=reference, over_tyzb1=getattr(args, "over_tyzb1", False),
            preflight_end=getattr(args, "preflight_end", None),
            any_boot_window=getattr(args, "any_boot_window", False))
    except (PlanError, ro.Blocked, RuntimeError, OSError) as exc:
        log("FAILED: %s" % exc)
        sys.exit(2)


if __name__ == "__main__":
    main()
