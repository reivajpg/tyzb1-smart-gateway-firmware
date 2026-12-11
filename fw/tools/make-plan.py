#!/usr/bin/env python3
"""Turn fw/tools/build.sh outputs into a flash plan for scripts/rtl_flash.py.

Layout (TYZB1, 8 MiB flash, AmebaD boot chain, custom app in slot A):

  km0_boot             km0_boot_all.bin     0x000000  window 0x000000-0x002000
  km4_boot             km4_boot_all.bin     0x004000  window 0x004000-0x006000
  image2               km0_km4_image2.bin   0x006000  window 0x006000-0x0FC000 (OTA1)
  erase-sdk-settings   all 0xFF             0x0FC000  exactly 0x0FC000-0x107000

The last image clears the stale stock bytes in the SDK UART/AP settings, FTL, fast-connect
profile and OTA2 header sectors. Everything else (stock Tuya slot B at 0x286000, the Tuya FTL,
the credential sectors at 0x260000/0x261000 and every byte from 0x282000 up) is never part
of the plan. The script refuses any image that leaves its window, checks the Realtek image
headers, and requires the pinned AmebaD bootloaders for a flashable plan. The optional unpinned
override creates a candidate plan only; rtl_flash.py still refuses to flash bootloaders whose
hashes are not pinned there. The script re-loads the written plan with rtl_flash.load_plan
(FLASH_SIZE 8 MiB) before publishing it.

It never opens a serial port and never talks to a device.
"""
import argparse
import hashlib
import json
import os
import shutil
import struct
import sys
import tempfile
import types

HERE = os.path.dirname(os.path.abspath(__file__))
PROJECT = os.path.normpath(os.path.join(HERE, "..", ".."))
SCRIPTS = os.path.join(PROJECT, "scripts")
BASE_LOCK = os.path.join(HERE, "base.lock")
DEFAULT_OUT = os.path.join(PROJECT, "build", "flash-plan")

SECTOR = 0x1000
FLASH_SIZE = 0x800000
BOARD = "TYZB1"

# (name, file, offset, window start, window end); windows are the only writable ranges.
LAYOUT = (
    ("km0_boot", "km0_boot_all.bin", 0x000000, 0x000000, 0x002000),
    ("km4_boot", "km4_boot_all.bin", 0x004000, 0x004000, 0x006000),
    ("image2", "km0_km4_image2.bin", 0x006000, 0x006000, 0x0FC000),
    ("erase-sdk-settings", "erase-sdk-settings.bin", 0x0FC000, 0x0FC000, 0x107000),
)
ALLOWED = tuple((start, end) for _, _, _, start, end in LAYOUT)
ERASE_NAME = "erase-sdk-settings"
ERASE_START, ERASE_END = 0x0FC000, 0x107000

BOOT_SIG = (0x96969999, 0xFC66CC3F)
IMAGE2_SIG = b"81958711"
HEADER = 32


class PlanError(ValueError):
    pass


def round_up(value, unit=SECTOR):
    return (value + unit - 1) // unit * unit


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def import_rtl_flash():
    """Import scripts/rtl_flash.py for its plan loader without needing a serial port.

    rtl_flash imports the vendored rtltool, which imports pyserial at module level. Plan
    loading uses neither; when pyserial is absent (as on the development host) an inert
    placeholder module is registered so the import succeeds. No port is ever opened here.
    """
    if SCRIPTS not in sys.path:
        sys.path.insert(0, SCRIPTS)
    try:
        import serial  # noqa: F401
    except ImportError:
        stub = types.ModuleType("serial")
        stub.__doc__ = "placeholder registered by fw/tools/make-plan.py (no serial I/O)"
        sys.modules["serial"] = stub
    import rtl_flash
    return rtl_flash


def read_lock(path=BASE_LOCK):
    values = {}
    with open(path) as fh:
        for line in fh:
            parts = line.split()
            if len(parts) == 2 and not parts[0].startswith("#"):
                values[parts[0]] = parts[1]
    return values


def _boot_header(data, name, dest):
    if len(data) < 2 * HEADER:
        raise PlanError("%s is too small for a boot image (%d bytes)" % (name, len(data)))
    sig1, sig2, size, addr = struct.unpack_from("<IIII", data, 0)
    if (sig1, sig2) != BOOT_SIG:
        raise PlanError("%s does not start with the Realtek boot signature" % name)
    if addr != dest:
        raise PlanError("%s is linked for 0x%08x, expected 0x%08x" % (name, addr, dest))
    second = HEADER + size
    if second + HEADER > len(data) or struct.unpack_from("<II", data, second) != BOOT_SIG:
        raise PlanError("%s has no valid second (RAM) boot segment" % name)


def check_headers(km0_boot, km4_boot, image2):
    """Check the headers the ROM and the AmebaD bootloader look at."""
    _boot_header(km0_boot, "km0_boot_all.bin", 0x08000020)
    _boot_header(km4_boot, "km4_boot_all.bin", 0x08004020)
    rtl_flash = import_rtl_flash()
    try:
        rtl_flash.validate_image2(image2)
    except rtl_flash.PlanError as exc:
        raise PlanError("km0_km4_image2.bin: %s" % exc) from exc


def build_items(km0_boot, km4_boot, image2):
    """Return the plan entries as (name, file, offset, data)."""
    datas = (km0_boot, km4_boot, image2, b"\xFF" * (ERASE_END - ERASE_START))
    return [(name, fname, offset, data) for (name, fname, offset, _, _), data in zip(LAYOUT, datas)]


def check_layout(items):
    """Refuse any entry whose sector-rounded range is not inside the allowed set."""
    expected = {name: (offset, start, end) for name, _, offset, start, end in LAYOUT}
    seen = set()
    for name, _, offset, data in items:
        if name not in expected or name in seen:
            raise PlanError("unexpected or duplicate plan entry %r" % name)
        seen.add(name)
        if not data:
            raise PlanError("%s is empty" % name)
        want_offset, w_start, w_end = expected[name]
        if offset != want_offset:
            raise PlanError("%s must be written at 0x%x, not 0x%x" % (name, want_offset, offset))
        start, end = offset, offset + round_up(len(data))
        if not any(a <= start and end <= b for a, b in ALLOWED) or not (w_start <= start and end <= w_end):
            raise PlanError("%s range 0x%x-0x%x is outside its allowed window 0x%x-0x%x" % (
                name, start, end, w_start, w_end))
        if name == ERASE_NAME and ((start, end) != (ERASE_START, ERASE_END) or data.strip(b"\xFF")):
            raise PlanError("%s must be all 0xFF covering exactly 0x%x-0x%x" % (name, ERASE_START, ERASE_END))
    if seen != set(expected):
        raise PlanError("plan must contain exactly %s" % ", ".join(n for n, *_ in LAYOUT))


# Runtime LAN OTA writes the inactive SDK slot: OTA1 up to 0x0FC000 or OTA2
# 0x106000-0x1FC000 (gw_prov_ota.h). The restore list therefore covers the whole of slot A and
# the OTA2 window, not just the planned image2 bytes.
SLOT_A_START, SLOT_A_END = 0x006000, 0x0FC000
OTA2_TAIL_START, OTA2_END = ERASE_END, 0x1FC000


def restore_ranges(items):
    ranges = []
    for name, _, offset, data in items:
        end = offset + round_up(len(data))
        if name == "image2":
            offset, end = SLOT_A_START, SLOT_A_END
        ranges.append((offset, end))
    return ranges + [
        (OTA2_TAIL_START, OTA2_END),  # runtime OTA2 slot beyond the erased header sector
        (0x260000, 0x262000),  # A/B records may have changed after provisioning
    ]


def plan_document(items, source):
    return {
        "board": BOARD,
        "flash_size": "0x%x" % FLASH_SIZE,
        "source": source,
        "images": [{"name": name, "file": fname, "offset": "0x%x" % offset,
                    "size": len(data), "sha256": sha256(data)}
                   for name, fname, offset, data in items],
        "restore_ranges": ["0x%x-0x%x" % r for r in restore_ranges(items)],
    }


def verify_with_loader(plan_path, items, rtl_flash):
    if rtl_flash.FLASH_SIZE != FLASH_SIZE:
        raise PlanError("rtl_flash.FLASH_SIZE is 0x%x, expected 8 MiB" % rtl_flash.FLASH_SIZE)
    loaded = rtl_flash.load_plan(plan_path, flash_size=FLASH_SIZE)
    if [(n, o, d) for n, o, d in loaded] != [(n, o, d) for n, _, o, d in items]:
        raise PlanError("rtl_flash.load_plan returned a different plan")
    return loaded


def write_plan(items, out_dir, source, rtl_flash):
    """Write images and plan.json to a private temporary directory, verify, then publish."""
    out_dir = os.path.abspath(out_dir)
    parent = os.path.dirname(out_dir)
    os.makedirs(parent, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix=".flash-plan.", dir=parent)
    try:
        for _, fname, _, data in items:
            with open(os.path.join(tmp, fname), "wb") as fh:
                fh.write(data)
        plan_path = os.path.join(tmp, "plan.json")
        with open(plan_path, "w") as fh:
            json.dump(plan_document(items, source), fh, indent=2)
            fh.write("\n")
        verify_with_loader(plan_path, items, rtl_flash)
        old = None
        if os.path.lexists(out_dir):
            if os.path.islink(out_dir) or not os.path.isdir(out_dir):
                raise PlanError("%s exists and is not a directory" % out_dir)
            old = tempfile.mkdtemp(prefix=".flash-plan.old.", dir=parent)
            os.rename(out_dir, os.path.join(old, "plan"))
        os.rename(tmp, out_dir)
        tmp = None
        if old:
            shutil.rmtree(old)
    finally:
        if tmp:
            shutil.rmtree(tmp, ignore_errors=True)
    return os.path.join(out_dir, "plan.json")


def load_inputs(images_dir):
    datas = []
    for _, fname, _, _, _ in LAYOUT[:3]:
        path = os.path.join(images_dir, fname)
        with open(path, "rb") as fh:
            datas.append(fh.read())
    return datas


def make_plan(images_dir, out_dir, allow_unpinned_boot=False, lock_path=BASE_LOCK, rtl_flash=None):
    km0_boot, km4_boot, image2 = load_inputs(images_dir)
    check_headers(km0_boot, km4_boot, image2)
    lock = read_lock(lock_path)
    for label, data, key in (("km0_boot_all.bin", km0_boot, "BASELINE_KM0_BOOT_SHA256"),
                             ("km4_boot_all.bin", km4_boot, "BASELINE_KM4_BOOT_SHA256")):
        if sha256(data) != lock.get(key) and not allow_unpinned_boot:
            raise PlanError("%s differs from the pinned AmebaD bootloader (%s in base.lock); "
                            "pass --allow-unpinned-boot only after reviewing why" % (label, key))
    items = build_items(km0_boot, km4_boot, image2)
    check_layout(items)
    plan_path = write_plan(items, out_dir, os.path.abspath(images_dir), rtl_flash or import_rtl_flash())
    return plan_path, items


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("images", help="directory with km0_boot_all.bin, km4_boot_all.bin and "
                    "km0_km4_image2.bin (build/runs/run.*/images printed by build.sh)")
    ap.add_argument("--out", default=DEFAULT_OUT, help="plan directory (default build/flash-plan)")
    ap.add_argument("--allow-unpinned-boot", action="store_true",
                    help="draft only: accept unpinned bootloaders (rtl_flash.py still refuses them)")
    ap.add_argument("--lock", default=BASE_LOCK, help="base.lock with the pinned bootloader digests")
    args = ap.parse_args(argv)
    os.umask(0o077)
    try:
        plan_path, items = make_plan(args.images, args.out, args.allow_unpinned_boot, args.lock)
    except (PlanError, OSError) as exc:
        print("make-plan: REFUSED: %s" % exc, file=sys.stderr)
        return 2
    print("plan: %s (verified with rtl_flash.load_plan, flash 0x%x)" % (plan_path, FLASH_SIZE))
    for name, fname, offset, data in items:
        print("  %-19s 0x%06x-0x%06x %7d B  sha256 %s" % (
            name, offset, offset + round_up(len(data)), len(data), sha256(data)))
    print('restore: python3 scripts/rtl_flash.py --port "$serial_port" --original "$original" '
          '--original-sha256 "$original_sha256" restore ' +
          " ".join("--range 0x%x-0x%x" % r for r in restore_ranges(items)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
