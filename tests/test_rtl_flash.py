"""Exercise the guarded flash writer against a simulated chip."""
import hashlib
import json
import os
import struct
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "scripts"))
import rtl_flash as rf  # noqa: E402
import rtl_readonly as ro  # noqa: E402
from test_rtl_readonly import FakeChip  # noqa: E402

FLASH = 0x100000


class FakeWriteChip(FakeChip):
    def __init__(self):
        super().__init__()
        self.erased = []
        self.writes = []
        self.corrupt_packet = None
        self.lie_checksum = False
        self.status_after_write = None
        # Observed on the AmebaD flashloader: a 128-byte SOH packet is programmed
        # as a full 1024-byte buffer whose last 896 bytes are left over from the previous packet.
        self.buffer = bytes(1024)

    def write(self, d):
        d = bytes(d)
        if d[0] == 0x17 and len(d) == 6:
            low, high, count = struct.unpack("<HBH", d[1:])
            address = low | high << 16
            self.erased.append(address)
            self.flash = self.flash[:address] + b"\xFF" * 4096 * count + self.flash[address + 4096 * count:]
            self.sent.append(0x17)
            self.rx += b"\x06"
            return len(d)
        if d[0] in (1, 2) and struct.unpack("<I", d[3:7])[0] >= rf.FLASH_BASE:
            self.sent.append(d[0])
            address = struct.unpack("<I", d[3:7])[0] - rf.FLASH_BASE
            body = bytearray(d[7:-1])
            if sum(d[3:-1]) & 0xFF != d[-1]:
                self.rx += b"\x15"
                return len(d)
            if self.corrupt_packet is not None and len(self.writes) == self.corrupt_packet:
                body[0] ^= 0x01
            self.writes.append(address)
            if len(body) == 128:
                body = body + self.buffer[128:]
            self.buffer = bytes(body)
            self.flash = self.flash[:address] + bytes(body) + self.flash[address + len(body):]
            self.rx += b"\x06"
            return len(d)
        if d[0] == 0x21 and self.writes and self.status_after_write is not None:
            self.sent.append(0x21)
            self.rx += b"\x21" + bytes([self.status_after_write])
            return len(d)
        if d[0] == 0x27 and self.lie_checksum and self.writes:
            self.sent.append(0x27)
            self.rx += b"\x27" + struct.pack("<I", 0x12345678)
            return len(d)
        return super().write(d)


def make_plan(directory, images):
    entries = []
    for name, offset, data in images:
        with open(os.path.join(directory, name), "wb") as fh:
            fh.write(data)
        entries.append({"name": name, "file": name, "offset": hex(offset),
                        "sha256": hashlib.sha256(data).hexdigest()})
    path = os.path.join(directory, "plan.json")
    with open(path, "w") as fh:
        json.dump({"board": rf.BOARD_ID, "images": entries}, fh)
    return path


def fresh():
    chip = FakeWriteChip()
    original = bytes(chip.flash)
    rtl = object.__new__(ro.rtltool.RTLXMD)
    rtl._port, rtl.timeout = chip, 1
    return chip, original, rtl


class FlashTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.images = [("boot.bin", 0x0, os.urandom(0x2000)),
                       ("app.bin", 0x6000, os.urandom(0x9000 + 77))]

    def plan(self):
        return rf.load_plan(make_plan(self.tmp.name, self.images), FLASH)

    def run_flash(self, chip, original, rtl, confirm=True, rest=False, op="flash", images=None):
        return rf.run(op, rtl, images or self.plan(), original, confirm, rest, flash_size=FLASH)

    def test_flash_writes_only_the_plan_and_verifies(self):
        chip, original, rtl = self.fresh_chip()
        result = self.run_flash(chip, original, rtl, rest=True)
        self.assertFalse(result["dry_run"])
        for _, offset, data in self.images:
            end = offset + rf.round_up(len(data))
            self.assertEqual(chip.flash[offset:end], data + b"\xFF" * (end - offset - len(data)))
        keep = bytearray(original)
        for _, offset, data in self.images:
            keep[offset:offset + rf.round_up(len(data))] = chip.flash[offset:offset + rf.round_up(len(data))]
        self.assertEqual(bytes(keep), bytes(chip.flash))  # nothing else changed
        self.assertEqual(sorted(set(chip.erased)), sorted(chip.erased))
        self.assertTrue(all(a % 4096 == 0 for a in chip.erased))
        self.assertFalse({0x26, 0x29} & set(chip.sent))

    def fresh_chip(self):
        return fresh()

    @staticmethod
    def board_images(image2_offset=0x6000, marker=True, marker_in_xip=True,
                     include_km4_ram=True, km4_xip_size=None, km4_ram_size_delta=0):
        km0 = struct.pack("<IIII16x", *rf.BOOT_SIG, 0, 0x08000020)
        km0 += struct.pack("<IIII16x", *rf.BOOT_SIG, 0, 0x00082000)
        km4 = struct.pack("<IIII16x", *rf.BOOT_SIG, 0, 0x08004020)
        km4 += struct.pack("<IIII16x", *rf.BOOT_SIG, 0, 0x00082000)

        def image_header(size, address):
            return rf.IMAGE2_SIG + struct.pack("<II16x", size, address)

        marker_bytes = rf.BOARD_ID.encode("ascii") if marker else b"other-board"
        xip_payload = marker_bytes + b"\x55" * 32
        ram_payload = b"\x66" * 64
        if not marker_in_xip:
            xip_payload = b"\x55" * len(xip_payload)
            ram_payload = marker_bytes + ram_payload
        if km4_xip_size is not None:
            xip_payload = xip_payload[:km4_xip_size]
        app = image_header(1, rf.IMAGE2_ADDRESSES["KM0 XIP"]) + b"x"
        app += image_header(1, rf.IMAGE2_ADDRESSES["KM0 RAM"]) + b"y"
        app += b"\xFF" * (rf.round_up(len(app)) - len(app))
        app += image_header(len(xip_payload), rf.IMAGE2_ADDRESSES["KM4 XIP"]) + xip_payload
        if include_km4_ram:
            app += image_header(len(ram_payload) + km4_ram_size_delta,
                                rf.IMAGE2_ADDRESSES["KM4 RAM"])
            app += ram_payload
            app += image_header(0, rf.IMAGE2_ADDRESSES["KM4 PSRAM"])
        app += b"\xFF" * (rf.round_up(len(app)) - len(app))
        return [
            ("km0_boot", 0x000000, km0),
            ("km4_boot", 0x004000, km4),
            ("image2", image2_offset, app),
            ("erase-sdk-settings", 0x0FC000, b"\xFF" * 0xB000),
        ], km0, km4

    def test_board_manifest_enforces_identity_and_physical_windows(self):
        images, km0, km4 = self.board_images()
        pin = {"km0_boot": hashlib.sha256(km0).hexdigest(),
               "km4_boot": hashlib.sha256(km4).hexdigest()}
        with mock.patch.dict(rf.PINNED_BOOT_SHA256, pin):
            rf.check_board_images("flash", images)
            moved = [(n, 0x286000 if n == "image2" else o, d) for n, o, d in images]
            with self.assertRaisesRegex(rf.PlanError, "board window"):
                rf.check_board_images("flash", moved)
            no_marker, _, _ = self.board_images(marker=False)
            with self.assertRaisesRegex(rf.PlanError, "board identity"):
                rf.check_board_images("flash", no_marker)
            marker_outside, _, _ = self.board_images(marker_in_xip=False)
            with self.assertRaisesRegex(rf.PlanError, "board identity in KM4 XIP"):
                rf.check_board_images("flash", marker_outside)
            zero_xip, _, _ = self.board_images(km4_xip_size=0)
            with self.assertRaisesRegex(rf.PlanError, "KM4 XIP payload is empty"):
                rf.check_board_images("flash", zero_xip)
            missing_ram, _, _ = self.board_images(include_km4_ram=False)
            with self.assertRaisesRegex(rf.PlanError, "KM4 RAM"):
                rf.check_board_images("flash", missing_ram)
            truncated_ram, _, _ = self.board_images(km4_ram_size_delta=1)
            with self.assertRaisesRegex(rf.PlanError, "KM4 PSRAM"):
                rf.check_board_images("flash", truncated_ram)

    def test_restore_manifest_is_limited_to_reviewed_ranges(self):
        with self.assertRaisesRegex(rf.PlanError, "restore outside"):
            rf.check_board_images("restore", [("restore", 0x7D7000, b"x" * 4096)])

    def test_restore_covers_the_runtime_ota_slots_but_writes_do_not(self):
        """Runtime LAN OTA may write OTA1 up to 0x0FC000 and OTA2 up to 0x1FC000."""
        self.assertEqual(rf.RUNTIME_OTA_END, 0x1FC000)
        self.assertLessEqual(rf.RUNTIME_OTA_END, 0x200000)
        self.assertEqual(rf.RESTORE_WINDOWS, ((0, 0x2000), (0x4000, 0x1FC000), (0x260000, 0x262000)))
        for start, end in ((0x006000, 0x0FC000), (0x106000, 0x1FC000), (0x107000, 0x1FC000),
                           (0x1FB000, 0x1FC000), (0x4000, 0x1FC000)):
            rf.check_board_images("restore", [("restore", start, b"\xFF" * (end - start))])
        for start, end in ((0x1FB000, 0x1FD000), (0x1FC000, 0x1FD000), (0x106000, 0x200000),
                           (0x200000, 0x201000), (0x25F000, 0x260000), (0x262000, 0x263000),
                           (0x282000, 0x283000), (0x286000, 0x287000), (0x002000, 0x003000)):
            with self.assertRaisesRegex(rf.PlanError, "restore outside"):
                rf.check_board_images("restore", [("restore", start, b"\xFF" * (end - start))])
        # Flash (write) windows are unchanged: nothing reaches the OTA2 tail.
        self.assertEqual(rf.FLASH_WINDOWS, {
            "km0_boot": (0x000000, 0x002000), "km4_boot": (0x004000, 0x006000),
            "image2": (0x006000, 0x0FC000), "erase-sdk-settings": (0x0FC000, 0x107000)})

    def test_runtime_ota_end_matches_the_firmware_bound(self):
        header = os.path.join(os.path.dirname(__file__), "..", "fw", "component", "common", "example",
                              "gw_prov", "gw_prov_ota.h")
        with open(header) as fh:
            text = fh.read()
        values = {}
        for line in text.splitlines():
            parts = line.split()
            if len(parts) >= 3 and parts[0] == "#define" and parts[1].startswith("GW_OTA_"):
                values[parts[1]] = parts[2]
        self.assertEqual(int(values["GW_OTA_SLOT_B_END"].rstrip("u"), 16), rf.RUNTIME_OTA_END)
        self.assertEqual(int(values["GW_OTA_SLOT_A_END"].rstrip("u"), 16), rf.FLASH_WINDOWS["image2"][1])
        self.assertEqual(int(values["GW_OTA_SLOT_B"].rstrip("u"), 16), 0x106000)

    def test_dry_run_changes_nothing(self):
        chip, original, rtl = self.fresh_chip()
        result = self.run_flash(chip, original, rtl, confirm=False)
        self.assertTrue(result["dry_run"])
        self.assertEqual(bytes(chip.flash), original)
        self.assertEqual((chip.erased, chip.writes), ([], []))

    def test_refuses_when_chip_differs_from_original(self):
        chip, original, rtl = self.fresh_chip()
        changed = bytes([original[0x6100] ^ 1])
        chip.flash = chip.flash[:0x6100] + changed + chip.flash[0x6101:]
        before = bytes(chip.flash)
        with self.assertRaisesRegex(RuntimeError, "does not hold the original"):
            self.run_flash(chip, original, rtl)
        self.assertEqual(bytes(chip.flash), before)
        self.assertEqual((chip.erased, chip.writes), ([], []))

    def test_verify_failure_is_reported(self):
        chip, original, rtl = self.fresh_chip()
        chip.corrupt_packet = 5
        with self.assertRaisesRegex(RuntimeError, "VERIFY FAILED"):
            self.run_flash(chip, original, rtl)

    def test_device_checksum_disagreement_is_reported(self):
        chip, original, rtl = self.fresh_chip()
        chip.lie_checksum = True
        with self.assertRaisesRegex(RuntimeError, "device checksum"):
            self.run_flash(chip, original, rtl)

    def test_verify_rest_checks_the_unwritten_part_of_a_chunk(self):
        chip, original, rtl = self.fresh_chip()
        changed = bytes([original[0x2000] ^ 1])
        chip.flash = chip.flash[:0x2000] + changed + chip.flash[0x2001:]
        ranges = [(0x0000, 0x2000), (0x4000, 0x6000)]
        with self.assertRaisesRegex(RuntimeError, "outside the plan"):
            rf.verify_rest(rtl, original, ranges, FLASH)

    def test_restore_preflight_refuses_unrelated_flash_changes(self):
        chip, original, rtl = self.fresh_chip()
        changed = bytes([original[0x2000] ^ 1])
        chip.flash = chip.flash[:0x2000] + changed + chip.flash[0x2001:]
        restore = [("restore", 0x0000, original[:0x1000])]
        with self.assertRaisesRegex(RuntimeError, "outside the plan"):
            rf.run("restore", rtl, restore, original, True, False, flash_size=FLASH)

    def test_missing_status_register_read_refuses_write(self):
        chip, original, rtl = self.fresh_chip()
        rtl.GetFlashStatus = lambda number: None
        with self.assertRaisesRegex(RuntimeError, "could not read flash status"):
            self.run_flash(chip, original, rtl)
        self.assertEqual((chip.erased, chip.writes), ([], []))

    def test_status_register_change_is_reported(self):
        chip, original, rtl = self.fresh_chip()
        chip.status_after_write = 0x7F
        with self.assertRaisesRegex(RuntimeError, "status registers changed"):
            self.run_flash(chip, original, rtl)

    def test_restore_returns_the_original_bytes(self):
        chip, original, rtl = self.fresh_chip()
        self.run_flash(chip, original, rtl)
        self.assertNotEqual(bytes(chip.flash), original)
        ranges = rf.check_ranges([(0x0, 0x2000), (0x6000, 0x6000 + rf.round_up(0x9000 + 77))], FLASH)
        images = [("restore", s, original[s:e]) for s, e in ranges]
        rtl2 = object.__new__(ro.rtltool.RTLXMD)
        rtl2._port, rtl2.timeout = chip, 1
        self.run_flash(chip, original, rtl2, op="restore", images=images, rest=True)
        self.assertEqual(bytes(chip.flash), original)

    def test_guard_blocks_everything_outside_the_plan(self):
        guard = rf.WriteGuard([(0x0, 0x2000)], FLASH)
        sector = lambda a: struct.pack("<BHBH", 0x17, a & 0xFFFF, a >> 16, 1)  # noqa: E731
        guard.check(sector(0x1000))
        for bad in (sector(0x2000), sector(0x800), struct.pack("<BHBH", 0x17, 0, 0, 2),
                    struct.pack("<BII", 0x29, 0x1000, 1), b"\x26\x00\x00",
                    struct.pack("<BBBI", 2, 1, 254, rf.FLASH_BASE + 0x2000) + b"\0" * 1025,
                    struct.pack("<BBBI", 2, 1, 255, rf.FLASH_BASE) + b"\0" * 1025):
            with self.assertRaises(ro.Blocked):
                guard.check(bad)
        guard.check(struct.pack("<BBBI", 2, 1, 254, rf.FLASH_BASE + 0x1C00) + b"\0" * 1025)
        with self.assertRaises(ro.Blocked):  # last packet would spill past the range
            guard.check(struct.pack("<BBBI", 2, 1, 254, rf.FLASH_BASE + 0x1C01) + b"\0" * 1025)

    def test_protected_area_cannot_be_planned(self):
        with self.assertRaises(rf.PlanError):
            rf.check_ranges([(0x7D6000, 0x7D8000)], rf.FLASH_SIZE)
        with self.assertRaises(rf.PlanError):
            rf.WriteGuard([(0x7FF000, 0x800000)], rf.FLASH_SIZE)

    def test_plan_validation(self):
        make_plan(self.tmp.name, self.images)
        path = os.path.join(self.tmp.name, "plan.json")
        with open(path) as fh:
            plan = json.load(fh)
        plan["images"][0]["sha256"] = "0" * 64
        with open(path, "w") as fh:
            json.dump(plan, fh)
        with self.assertRaisesRegex(rf.PlanError, "SHA-256"):
            rf.load_plan(path, FLASH)
        for images in ([("a.bin", 0x100, b"x" * 10)], [("a.bin", 0x0, b"x" * 5000), ("b.bin", 0x1000, b"y")],
                       [("a.bin", FLASH - 0x1000, b"x" * 0x2000)]):
            with self.assertRaises(rf.PlanError):
                rf.load_plan(make_plan(self.tmp.name, images), FLASH)

    def test_plan_must_name_this_board(self):
        path = make_plan(self.tmp.name, self.images)
        with open(path) as fh:
            plan = json.load(fh)
        plan["board"] = "other-board"
        with open(path, "w") as fh:
            json.dump(plan, fh)
        with self.assertRaisesRegex(rf.PlanError, "not marked for TYZB1"):
            rf.load_plan(path, FLASH)

    def test_snapshot_reference_allows_runtime_data_changes_only(self):
        chip, original, rtl = self.fresh_chip()
        # The stock app changed a byte in its runtime data area after the original dump.
        runtime = (0xC0000, FLASH)
        changed = bytes([original[0xC0010] ^ 1])
        chip.flash = chip.flash[:0xC0010] + changed + chip.flash[0xC0011:]
        snapshot_bytes = bytes(chip.flash)
        with self.assertRaisesRegex(RuntimeError, "outside the plan"):
            self.run_flash(chip, original, rtl, confirm=False)
        path = os.path.join(self.tmp.name, "snap.bin")
        with open(path, "wb") as fh:
            fh.write(snapshot_bytes)
        snapshot = rf.load_snapshot(path, original, runtime)
        result = rf.run("flash", rtl, self.plan(), original, True, True, flash_size=FLASH, reference=snapshot)
        self.assertFalse(result["dry_run"])
        self.assertEqual(bytes(chip.flash)[0xC0000:], snapshot_bytes[0xC0000:])

    def test_snapshot_reference_still_catches_other_changes(self):
        chip, original, rtl = self.fresh_chip()
        snapshot = bytes(chip.flash)
        changed = bytes([original[0xC0010] ^ 1])
        chip.flash = chip.flash[:0xC0010] + changed + chip.flash[0xC0011:]
        with self.assertRaisesRegex(RuntimeError, "outside the plan"):
            rf.run("flash", rtl, self.plan(), original, True, False, flash_size=FLASH, reference=snapshot)
        self.assertEqual((chip.erased, chip.writes), ([], []))

    def test_snapshot_must_match_the_original_outside_runtime_data(self):
        original = os.urandom(0x4000)
        for offset, ok in ((0x0100, False), (0x2fff, False), (0x3000, True), (0x3fff, True)):
            snap = bytearray(original)
            snap[offset] ^= 1
            path = os.path.join(self.tmp.name, "snap%x.bin" % offset)
            with open(path, "wb") as fh:
                fh.write(snap)
            if ok:
                self.assertEqual(rf.load_snapshot(path, original, (0x3000, 0x4000)), bytes(snap))
            else:
                with self.assertRaisesRegex(rf.PlanError, "0x%06x" % offset):
                    rf.load_snapshot(path, original, (0x3000, 0x4000))
        path = os.path.join(self.tmp.name, "short.bin")
        with open(path, "wb") as fh:
            fh.write(original[:-1])
        with self.assertRaisesRegex(rf.PlanError, "full read"):
            rf.load_snapshot(path, original, (0x3000, 0x4000))

    def test_tuya_runtime_area_is_above_every_write_and_restore_window(self):
        lo, hi = rf.TUYA_RUNTIME_DATA
        self.assertEqual(hi, rf.FLASH_SIZE)
        for start, end in [*rf.FLASH_WINDOWS.values(), *rf.RESTORE_WINDOWS]:
            self.assertLessEqual(end, lo)

    def test_original_dump_hash_is_enforced(self):
        path = os.path.join(self.tmp.name, "fake.bin")
        with open(path, "wb") as fh:
            original = bytes(rf.FLASH_SIZE)
            fh.write(original)
        expected = hashlib.sha256(original).hexdigest()
        self.assertEqual(rf.load_original(path, expected), original)
        with self.assertRaises(rf.PlanError):
            rf.load_original(path, "0" * 64)


BIG = 0x280000  # covers the windows, the OTA2 slot and the credential record


class OverTyzb1Tests(unittest.TestCase):
    """`flash --over-tyzb1`: re-flash over an earlier TYZB1 build without restoring first."""

    def setUp(self):
        self.chip, _, self.rtl = fresh()
        self.chip.flash = os.urandom(BIG)
        self.original = bytes(self.chip.flash)
        self.new, _, _ = FlashTests.board_images()
        old, _, _ = FlashTests.board_images()
        # The earlier build: a longer image2 with other content after the marker.
        self.old = [(n, o, d + b"\xAB" * 0x3000 if n == "image2" else d) for n, o, d in old]
        rf.run("flash", self.rtl, self.old, self.original, True, False, flash_size=BIG)
        # What that build did at run time: Wi-Fi credentials, SDK settings and fast-connect
        # sectors, a partial OTA into OTA2, and a slot switch back (OTA1 word 0 cleared).
        self.poke(0x260000, os.urandom(0x2000))
        self.poke(0x0FC000, b"\x11" * 0x100)
        self.poke(0x105000, b"\x22" * 0x80)
        self.poke(0x106000, os.urandom(0x1A000))
        self.chip.erased, self.chip.writes = [], []

    def poke(self, offset, data):
        f = self.chip.flash
        self.chip.flash = f[:offset] + data + f[offset + len(data):]

    def flip(self, offset):
        self.poke(offset, bytes([self.chip.flash[offset] ^ 1]))

    def run_over(self, confirm=True, rest=False, over=True, rtl=None):
        return rf.run("flash", rtl or self.rtl, self.new, self.original, confirm, rest, flash_size=BIG,
                      over_tyzb1=over)

    def untouched(self, before):
        """Everything but the plan ranges equals `before`, the plan ranges hold the new images."""
        after = bytes(self.chip.flash)
        keep = bytearray(before)
        for _, offset, data in self.new:
            end = offset + rf.round_up(len(data))
            self.assertEqual(after[offset:end], data + b"\xFF" * (end - offset - len(data)))
            keep[offset:end] = after[offset:end]
        self.assertEqual(bytes(keep), after)

    def test_runtime_ranges(self):
        image2_end = 0x6000 + rf.round_up(len(dict((n, d) for n, _, d in self.new)["image2"]))
        self.assertEqual(rf.tyzb1_runtime_ranges(self.new),
                         [(image2_end, 0x0FC000), (0x107000, 0x1FC000), (0x260000, 0x262000)])
        full = [(n, o, b"\0" * (0x0FC000 - 0x6000) if n == "image2" else d) for n, o, d in self.new]
        self.assertEqual(rf.tyzb1_runtime_ranges(full), [(0x107000, 0x1FC000), (0x260000, 0x262000)])
        with self.assertRaisesRegex(rf.PlanError, "exactly one image2"):
            rf.tyzb1_runtime_ranges([n for n in self.new if n[0] != "image2"])
        # Never above the runtime OTA end except the credential record, never the protected area.
        for start, end in rf.tyzb1_runtime_ranges(self.new):
            self.assertTrue(end <= rf.RUNTIME_OTA_END or (start, end) == (0x260000, 0x262000))
        self.assertEqual(rf.TYZB1_CREDENTIALS, rf.RESTORE_WINDOWS[-1])

    def test_plain_flash_refuses_an_earlier_tyzb1_flash(self):
        before = bytes(self.chip.flash)
        with self.assertRaisesRegex(RuntimeError, "outside the plan"):
            self.run_over(over=False)
        self.assertEqual((bytes(self.chip.flash), self.chip.erased, self.chip.writes), (before, [], []))

    def test_dry_run_changes_nothing(self):
        before = bytes(self.chip.flash)
        self.assertTrue(self.run_over(confirm=False)["dry_run"])
        self.assertEqual((bytes(self.chip.flash), self.chip.erased, self.chip.writes), (before, [], []))

    def test_reflash_keeps_credentials_and_writes_only_the_plan(self):
        before = bytes(self.chip.flash)
        result = self.run_over(rest=True)
        self.assertFalse(result["dry_run"])
        self.untouched(before)
        self.assertEqual(self.chip.flash[0x260000:0x262000], before[0x260000:0x262000])
        # The OTA2 header sector is erased, so the loader cannot pick the partial OTA2 image.
        self.assertEqual(self.chip.flash[0x106000:0x107000], b"\xFF" * 0x1000)
        self.assertTrue(all(0 <= a < 0x107000 for a in self.chip.erased))

    def test_cleared_ota1_signature_is_an_earlier_tyzb1_flash(self):
        self.poke(0x6000, b"\0\0\0\0")
        before = bytes(self.chip.flash)
        self.run_over()
        self.untouched(before)

    def test_reflash_twice(self):
        self.run_over()
        before = bytes(self.chip.flash)
        rtl2 = object.__new__(ro.rtltool.RTLXMD)
        rtl2._port, rtl2.timeout = self.chip, 1
        self.run_over(rtl=rtl2, rest=True)
        self.untouched(before)

    def refuses(self, pattern):
        before = bytes(self.chip.flash)
        with self.assertRaisesRegex(RuntimeError, pattern):
            self.run_over()
        self.assertEqual((bytes(self.chip.flash), self.chip.erased, self.chip.writes), (before, [], []))

    def test_changes_outside_the_runtime_areas_are_refused(self):
        image2_end = rf.tyzb1_runtime_ranges(self.new)[0][0]
        for offset in (0x2000, 0x5FFF, 0x200000,
                       0x1FC000, 0x25FFFF, 0x262000, 0x27FFFF):
            with self.subTest(offset=hex(offset)):
                self.setUp()
                self.flip(offset)
                self.refuses("outside the plan")
        for offset in (image2_end, 0x0FBFFF, 0x107000, 0x1FBFFF, 0x260000, 0x261FFF):
            with self.subTest(offset=hex(offset)):
                self.setUp()
                self.flip(offset)
                self.run_over()

    def test_plan_windows_must_hold_an_earlier_tyzb1_flash(self):
        bodies = dict((n, (o, d)) for n, o, d in self.new)
        cases = []
        for name in ("km0_boot", "km4_boot"):
            base, body = bodies[name]
            set_bytes = [i for i, c in enumerate(body) if c]
            cases += [(name, base + set_bytes[0]), (name, base + set_bytes[-1])]
        for name, offset in cases:
            with self.subTest(name=name, offset=hex(offset)):
                self.setUp()
                c = self.chip.flash[offset]
                self.poke(offset, bytes([c & (c - 1)]))  # clear one set bit: not an erase
                self.refuses("%s: the chip does not hold an earlier TYZB1 flash" % name)
        self.setUp()
        self.poke(0x6000, b"81958712")
        self.refuses("image2: the chip does not hold an earlier TYZB1 flash")
        self.setUp()
        start = 0x6000
        end = start + rf.round_up(len(dict((n, d) for n, _, d in self.new)["image2"]))
        region = bytes(self.chip.flash[start:end]).replace(rf.BOARD_ID.encode("ascii"), b"OTHER-BRD")
        self.poke(start, region)
        self.refuses("image2: the chip does not hold an earlier TYZB1 flash")
        # The original chip (never flashed) is not an earlier TYZB1 flash.
        self.chip.flash = self.original
        self.refuses("the chip does not hold an earlier TYZB1 flash")

    def test_bytes_behind_the_bootloaders_are_rewritten_not_compared(self):
        # Before f8eb12f the flasher left a stale XMODEM packet behind each bootloader body.
        body = {n: len(d) for n, _, d in self.new}
        self.poke(body["km0_boot"], os.urandom(0x400))
        self.poke(0x4000 + body["km4_boot"], os.urandom(0x400))
        before = bytes(self.chip.flash)
        self.run_over(rest=True)
        self.untouched(before)

    def test_interrupted_bootloader_write_is_accepted(self):
        body = {n: len(d) for n, _, d in self.new}
        # Fully erased km0 window, half-programmed km4 window (erased bytes only).
        self.poke(0x0, b"\xFF" * 0x1000)
        km4 = bytearray(self.chip.flash[0x4000:0x4000 + body["km4_boot"]])
        km4[body["km4_boot"] // 2:] = b"\xFF" * (len(km4) - body["km4_boot"] // 2)
        self.poke(0x4000, bytes(km4))
        # A partly erased byte: some bits back to 1, none cleared.
        self.poke(0x4003, bytes([self.chip.flash[0x4003] | 0x81]))
        before = bytes(self.chip.flash)
        self.run_over(rest=True)
        self.untouched(before)

    def test_foreign_bytes_in_a_bootloader_window_are_refused(self):
        # A cleared bit cannot come from an erase.
        km0 = dict((n, d) for n, _, d in self.new)["km0_boot"]
        i = next(i for i, c in enumerate(km0) if c)
        self.poke(i, bytes([km0[i] & (km0[i] - 1)]))
        self.refuses("km0_boot: the chip does not hold an earlier TYZB1 flash")

    def test_lost_erase_ack_is_retried(self):
        real = self.rtl.EraseSectorsFlash
        calls = []
        def flaky(offset, size):
            calls.append(offset)
            return False if len(calls) == 1 else real(offset, size)
        self.rtl.EraseSectorsFlash = flaky
        with mock.patch.object(rf.time, "sleep"):
            before = bytes(self.chip.flash)
            self.run_over(rest=True)
        self.untouched(before)
        self.assertEqual(calls[:2], [0, 0])

    def test_erase_gives_up_after_the_retries(self):
        self.rtl.EraseSectorsFlash = lambda offset, size: False
        with mock.patch.object(rf.time, "sleep"):
            with self.assertRaisesRegex(RuntimeError, "erase failed at 0x000000"):
                self.run_over()

    def test_preflight_end_skips_only_the_area_above(self):
        before = bytes(self.chip.flash)
        self.flip(0x270000)  # above the limit: ignored
        rf.run("flash", self.rtl, self.new, self.original, True, False, flash_size=BIG,
               over_tyzb1=True, preflight_end=0x262000)
        self.untouched(before[:0x270000] + bytes([before[0x270000] ^ 1]) + before[0x270001:])
        self.setUp()
        self.flip(0x200000)  # below the limit and outside the runtime areas: compared
        with self.assertRaisesRegex(RuntimeError, "outside the plan"):
            rf.run("flash", self.rtl, self.new, self.original, True, False, flash_size=BIG,
                   over_tyzb1=True, preflight_end=0x262000)
        for bad in (0x261000, 0x262001, BIG + 0x1000):
            with self.assertRaises(rf.PlanError):
                rf.run("flash", self.rtl, self.new, self.original, False, False, flash_size=BIG,
                       over_tyzb1=True, preflight_end=bad)
        with self.assertRaises(rf.PlanError):
            rf.run("flash", self.rtl, self.new, self.original, False, False, flash_size=BIG,
                   preflight_end=0x262000)

    def test_any_boot_window_rewrites_foreign_bootloader_bytes(self):
        self.poke(0x0, os.urandom(0xA8C))
        self.refuses("km0_boot: the chip does not hold an earlier TYZB1 flash")
        before = bytes(self.chip.flash)
        rf.run("flash", self.rtl, self.new, self.original, True, True, flash_size=BIG,
               over_tyzb1=True, any_boot_window=True)
        self.untouched(before)

    def test_any_boot_window_still_needs_the_tyzb1_image2_and_the_rest(self):
        self.poke(0x0, os.urandom(0x40))
        self.poke(0x6000, b"81958712")
        with self.assertRaisesRegex(RuntimeError, "image2: the chip does not hold"):
            rf.run("flash", self.rtl, self.new, self.original, True, False, flash_size=BIG,
                   over_tyzb1=True, any_boot_window=True)
        self.assertEqual((self.chip.erased, self.chip.writes), ([], []))
        self.setUp()
        self.flip(0x200000)
        with self.assertRaisesRegex(RuntimeError, "outside the plan"):
            rf.run("flash", self.rtl, self.new, self.original, True, False, flash_size=BIG,
                   over_tyzb1=True, any_boot_window=True)
        with self.assertRaises(rf.PlanError):
            rf.run("flash", self.rtl, self.new, self.original, False, False, flash_size=BIG,
                   any_boot_window=True)

    def test_settings_window_may_hold_anything(self):
        self.poke(0x0FC000, os.urandom(0xB000))
        self.run_over()

    def test_over_tyzb1_is_for_flash_only(self):
        with self.assertRaisesRegex(rf.PlanError, "flash only"):
            rf.run("restore", self.rtl, [("restore", 0x0, self.original[:0x1000])], self.original, False,
                   False, flash_size=BIG, over_tyzb1=True)

    def test_cli_option(self):
        argv = ["rtl_flash.py", "--original", "/nonexistent", "--original-sha256", "0" * 64, "flash", "--over-tyzb1", "plan.json"]
        with mock.patch.object(sys, "argv", argv), mock.patch.object(rf, "run") as run, \
                mock.patch.object(rf, "load_original", return_value=b""), \
                mock.patch.object(rf, "load_plan", return_value=self.new):
            rf.main()
        self.assertTrue(run.call_args.kwargs["over_tyzb1"])
        argv.remove("--over-tyzb1")
        with mock.patch.object(sys, "argv", argv), mock.patch.object(rf, "run") as run, \
                mock.patch.object(rf, "load_original", return_value=b""), \
                mock.patch.object(rf, "load_plan", return_value=self.new):
            rf.main()
        self.assertFalse(run.call_args.kwargs["over_tyzb1"])


if __name__ == "__main__":
    unittest.main()
