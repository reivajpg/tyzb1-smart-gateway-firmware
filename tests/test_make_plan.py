"""Offline tests for fw/tools/make-plan.py (no hardware, no serial port)."""
import importlib.util
import json
import os
import shutil
import struct
import tempfile
import unittest

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
SPEC = importlib.util.spec_from_file_location("make_plan", os.path.join(ROOT, "fw", "tools", "make-plan.py"))
mp = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(mp)
RF = mp.import_rtl_flash()


def boot_image(dest, size1=0x6E0, size2=0x910):
    head = struct.pack("<IIII16x", mp.BOOT_SIG[0], mp.BOOT_SIG[1], size1, dest)
    tail = struct.pack("<IIII16x", mp.BOOT_SIG[0], mp.BOOT_SIG[1], size2, 0x00082000)
    return head + b"\x11" * size1 + tail + b"\x22" * size2


def image2(total=0xA5000, km0_xip=0x16470, km0_ram=0x2150, km4_dest=0x0E000020,
           km4_ram_dest=0x10005000, km4_xip_size=0x100, include_km4_ram=True,
           km4_ram_size_delta=0, marker_in_xip=True):
    def hdr(size, dest):
        return mp.IMAGE2_SIG + struct.pack("<II16x", size, dest)

    data = hdr(km0_xip, 0x0C000020) + b"\x33" * km0_xip + hdr(km0_ram, 0x00084000) + b"\x44" * km0_ram
    data += b"\xFF" * (mp.round_up(len(data)) - len(data))
    marker = mp.BOARD.encode("ascii") if marker_in_xip else b"other-board"
    xip_payload = (marker + b"\x55" * max(0, km4_xip_size - len(marker)))[:km4_xip_size]
    data += hdr(len(xip_payload), km4_dest) + xip_payload
    if include_km4_ram:
        target = mp.round_up(total)
        ram_size = target - (len(data) + 32 + 32 + 0x100)
        data += hdr(ram_size + km4_ram_size_delta, km4_ram_dest)
        data += b"\x66" * ram_size
        data += hdr(0, 0x02000020)  # Empty PSRAM segment is present in the SDK output.
    return data + b"\xFF" * (mp.round_up(len(data)) - len(data))


class MakePlanTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.images = os.path.join(self.tmp, "images")
        self.out = os.path.join(self.tmp, "flash-plan")
        os.mkdir(self.images)
        self.write_inputs(boot_image(0x08000020), boot_image(0x08004020, 0, 0x1030), image2())

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def write_inputs(self, km0, km4, img2, pin=True):
        for name, data in (("km0_boot_all.bin", km0), ("km4_boot_all.bin", km4), ("km0_km4_image2.bin", img2)):
            with open(os.path.join(self.images, name), "wb") as fh:
                fh.write(data)
        self.lock = os.path.join(self.tmp, "base.lock")
        with open(self.lock, "w") as fh:
            fh.write("BASELINE_KM0_BOOT_SHA256 %s\n" % mp.sha256(km0 if pin else b"x"))
            fh.write("BASELINE_KM4_BOOT_SHA256 %s\n" % mp.sha256(km4))

    def make(self, **kw):
        return mp.make_plan(self.images, self.out, lock_path=self.lock, rtl_flash=RF, **kw)

    def test_plan_layout_and_loader(self):
        plan_path, items = self.make()
        loaded = RF.load_plan(plan_path, flash_size=0x800000)
        self.assertEqual([(n, o) for n, o, _ in loaded], [
            ("km0_boot", 0x0), ("km4_boot", 0x4000), ("image2", 0x6000), ("erase-sdk-settings", 0xFC000)])
        erase = loaded[3][2]
        self.assertEqual(erase, b"\xFF" * 0xB000)
        with open(plan_path) as fh:
            doc = json.load(fh)
        self.assertEqual(doc["restore_ranges"], ["0x0-0x2000", "0x4000-0x6000", "0x6000-0xfc000",
                                                 "0xfc000-0x107000", "0x107000-0x1fc000", "0x260000-0x262000"])
        # Every restore range is accepted by the writer's reviewed windows.
        restore = [tuple(int(x, 16) for x in r.split("-")) for r in doc["restore_ranges"]]
        RF.check_ranges(restore, 0x800000)
        for start, end in restore:
            self.assertTrue(any(a <= start < end <= b for a, b in RF.RESTORE_WINDOWS), (start, end))
        self.assertEqual(max(end for _, end in restore if end < 0x260000), RF.RUNTIME_OTA_END)
        self.assertEqual(doc["board"], "TYZB1")
        with open(os.path.join(self.images, "km0_km4_image2.bin"), "rb") as fh:
            self.assertEqual(loaded[2][2], fh.read())
        for name, _, _, data in items:
            entry = next(i for i in doc["images"] if i["name"] == name)
            self.assertEqual(entry["sha256"], mp.sha256(data))
        self.assertEqual(sorted(os.listdir(self.tmp)), ["base.lock", "flash-plan", "images"])

    def test_image2_upper_bound(self):
        self.write_inputs(boot_image(0x08000020), boot_image(0x08004020, 0, 0x1030), image2(0xFC000 - 0x6000))
        self.make()
        self.write_inputs(boot_image(0x08000020), boot_image(0x08004020, 0, 0x1030), image2(0xFC000 - 0x6000 + 1))
        with self.assertRaisesRegex(mp.PlanError, "outside its allowed window"):
            self.make()

    def test_boot_window_overflow_refused(self):
        self.write_inputs(boot_image(0x08000020, 0x1000, 0x1000), boot_image(0x08004020, 0, 0x1030), image2())
        with self.assertRaisesRegex(mp.PlanError, "km0_boot range 0x0-0x3000 is outside"):
            self.make()
        self.write_inputs(boot_image(0x08000020), boot_image(0x08004020, 0, 0x2000), image2())
        with self.assertRaisesRegex(mp.PlanError, "km4_boot range"):
            self.make()

    def test_header_checks(self):
        cases = [
            (b"\0" * 64 + boot_image(0x08000020), boot_image(0x08004020, 0, 0x1030), image2(), "boot signature"),
            (boot_image(0x08004020), boot_image(0x08004020, 0, 0x1030), image2(), "linked for"),
            (boot_image(0x08000020), boot_image(0x08000020, 0, 0x1030), image2(), "linked for"),
            (boot_image(0x08000020), boot_image(0x08004020, 0, 0x1030), b"X" + image2()[1:], "KM0 XIP"),
            (boot_image(0x08000020), boot_image(0x08004020, 0, 0x1030), image2(km4_dest=0x10005000), "KM4 XIP"),
        ]
        for km0, km4, img2, message in cases:
            with self.subTest(message=message):
                self.write_inputs(km0, km4, img2)
                with self.assertRaisesRegex(mp.PlanError, message):
                    self.make()
        self.assertFalse(os.path.exists(self.out))

    def test_truncated_km4_payload_refused(self):
        data = bytearray(image2())
        km4 = mp.round_up(32 + 0x16470 + 32 + 0x2150)
        struct.pack_into("<I", data, km4 + 8, len(data))
        self.write_inputs(boot_image(0x08000020), boot_image(0x08004020, 0, 0x1030), bytes(data))
        with self.assertRaisesRegex(mp.PlanError, "KM4 XIP payload is truncated"):
            self.make()
        self.assertFalse(os.path.exists(self.out))

    def test_km4_ram_and_board_marker_are_required(self):
        cases = [
            (image2(include_km4_ram=False), "KM4 RAM"),
            (image2(km4_xip_size=0), "KM4 XIP payload is empty"),
            (image2(km4_ram_dest=0x10005004), "KM4 RAM address is invalid"),
            (image2(marker_in_xip=False), "board identity in KM4 XIP"),
            (image2(km4_ram_size_delta=1), "KM4 PSRAM"),
        ]
        for data, message in cases:
            with self.subTest(message=message):
                self.write_inputs(boot_image(0x08000020), boot_image(0x08004020, 0, 0x1030), data)
                with self.assertRaisesRegex(mp.PlanError, message):
                    self.make()
        self.assertFalse(os.path.exists(self.out))

    def test_unpinned_boot_refused_unless_allowed(self):
        self.write_inputs(boot_image(0x08000020), boot_image(0x08004020, 0, 0x1030), image2(), pin=False)
        with self.assertRaisesRegex(mp.PlanError, "pinned AmebaD bootloader"):
            self.make()
        self.make(allow_unpinned_boot=True)

    def test_check_layout_rejects(self):
        good = mp.build_items(boot_image(0x08000020), boot_image(0x08004020, 0, 0x1030), image2())
        mp.check_layout(good)
        bad_cases = {
            "moved image2": [i if i[0] != "image2" else (i[0], i[1], 0x7000, i[3]) for i in good],
            "erase not FF": [i if i[0] != "erase-sdk-settings" else (i[0], i[1], i[2], b"\0" + i[3][1:])
                             for i in good],
            "erase too long": [i if i[0] != "erase-sdk-settings" else (i[0], i[1], i[2], i[3] + b"\xFF" * 4096)
                               for i in good],
            "missing entry": good[:3],
            "duplicate entry": good + good[:1],
            "unknown entry": good + [("tuya-slot-b", "x.bin", 0x286000, b"\xFF")],
            "empty image": [i if i[0] != "km4_boot" else (i[0], i[1], i[2], b"") for i in good],
        }
        for label, items in bad_cases.items():
            with self.subTest(label):
                with self.assertRaises(mp.PlanError):
                    mp.check_layout(items)

    def test_failed_verification_keeps_previous_plan(self):
        plan_path, _ = self.make()
        with open(plan_path) as fh:
            before = fh.read()

        class BrokenLoader:
            FLASH_SIZE = 0x800000

            @staticmethod
            def load_plan(path, flash_size):
                raise RF.PlanError("simulated")

        with self.assertRaises(RF.PlanError):
            mp.make_plan(self.images, self.out, lock_path=self.lock, rtl_flash=BrokenLoader)
        with open(plan_path) as fh:
            self.assertEqual(fh.read(), before)
        self.assertEqual(sorted(os.listdir(self.tmp)), ["base.lock", "flash-plan", "images"])

    def test_loader_rejects_tampered_plan(self):
        plan_path, _ = self.make()
        with open(os.path.join(self.out, "km0_km4_image2.bin"), "r+b") as fh:
            fh.write(b"Z")
        with self.assertRaises(RF.PlanError):
            RF.load_plan(plan_path, flash_size=0x800000)

    def test_cli_reports_hashes_and_restore(self):
        import contextlib
        import io
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            self.assertEqual(mp.main([self.images, "--out", self.out, "--lock", self.lock]), 0)
        text = buf.getvalue()
        self.assertIn('restore: python3 scripts/rtl_flash.py --port "$serial_port" --original "$original" '
                      '--original-sha256 "$original_sha256" restore --range 0x0-0x2000 --range 0x4000-0x6000 '
                      "--range 0x6000-0xfc000 --range 0xfc000-0x107000 --range 0x107000-0x1fc000 "
                      "--range 0x260000-0x262000", text)
        self.assertEqual(text.count(" sha256 "), 4)


if __name__ == "__main__":
    unittest.main()
