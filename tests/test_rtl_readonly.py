"""Run the read path against a simulated ROM/flashloader and check the guard."""
import hashlib
import os
import struct
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "scripts"))
import rtl_readonly as ro  # noqa: E402


class FakeChip:
    """Just enough of the AmebaD download protocol. 1 MiB flash that wraps."""

    def __init__(self):
        self.flash = os.urandom(0x100000)
        self.rx = bytearray()
        self.ram = {}
        self.baudrate = 115200
        self.timeout = 1
        self.queue = []
        self.sent = []
        self.loaded = False  # ROM first; the loader runs after EOT

    def read(self, n=1):
        out, self.rx = bytes(self.rx[:n]), self.rx[n:]
        return out

    def _data(self, offset, size):
        return bytes(self.flash[(offset + i) % len(self.flash)] for i in range(size))

    def _next_block(self):
        if self.queue:
            seq, data = self.queue.pop(0)
            self.rx += bytes([2, seq, seq ^ 0xFF]) + data + bytes([sum(data) & 0xFF])

    def write(self, d):
        d = bytes(d)
        self.sent.append(d[0])
        if d[0] == 0x31:
            # The real ROM echoes the command and carries on sending NAK.
            self.rx += b"\x31" + (b"!\x20\x08\0" if self.loaded else b"\x15" * 4) + b"\x15"
        elif d == b"\x04":
            self.loaded = True
            self.rx += b"\x06\x15\x15"
        elif d[0] in (0x07, 0x05):
            self.rx += b"\x06"
        elif d[0] in (0x01, 0x02):
            self.ram[struct.unpack("<I", d[3:7])[0]] = d[7:-1]
            self.rx += b"\x06"
        elif d[0] == 0x21:
            self.rx += b"\x21\x00"
        elif d[0] == 0x20:
            lo, hi, sectors = struct.unpack("<HBH", d[1:])
            offset = lo | hi << 16
            self.queue = [((i + 1) & 0xFF, self._data(offset + i * 1024, 1024))
                          for i in range(sectors * 4)]
            self._next_block()
        elif d == b"\x06":
            self._next_block()
        elif d == b"\x18":
            self.queue = []
            self.rx += b"\x06"
        elif d[0] == 0x27:
            offset = int.from_bytes(d[1:4], "little")
            size = int.from_bytes(d[4:7], "little")
            self.rx += b"\x27" + struct.pack("<I", ro.word_sum(self._data(offset, size)))
        return len(d)

    def reset_input_buffer(self):
        self.rx = bytearray(b"\x15" if self.loaded and not self.queue else b"")

    def reset_output_buffer(self):
        pass

    def close(self):
        pass

    def open(self):
        pass


def make(chip):
    rtl = object.__new__(ro.rtltool.RTLXMD)
    rtl._port, rtl.timeout = chip, 1
    return ro.attach(rtl)


class ReadOnlyTests(unittest.TestCase):
    def test_dump_matches_flash_and_loader_stays_in_ram(self):
        chip = FakeChip()
        with tempfile.TemporaryDirectory() as tmp:
            out = os.path.join(tmp, "d.bin")
            meta = ro.dump(make(chip), out, 0x100000, 0x10000, 115200)
            with open(out, "rb") as fh:
                self.assertEqual(fh.read(), chip.flash)
            self.assertEqual(meta["sha256"], hashlib.sha256(chip.flash).hexdigest())
            self.assertEqual(meta["chunks_checksum_differ"], 0)
            self.assertTrue(meta["wraps_to_zero_after_size"])
            with self.assertRaises(FileExistsError):
                ro.dump(make(chip), out, 0x100000, 0x10000, 115200)
        self.assertTrue(chip.ram)
        self.assertTrue(all(ro.RAM_START <= a < ro.RAM_END for a in chip.ram))
        self.assertFalse({0x17, 0x26, 0x29} & set(chip.sent))

    def test_erase_write_and_status_write_are_blocked(self):
        chip = FakeChip()
        rtl = make(chip)
        with self.assertRaises(ro.Blocked):
            rtl.EraseSectorsFlash(0, 4096)
        with self.assertRaises(ro.Blocked):
            rtl.SetFlashStatus(0)
        with self.assertRaises(ro.Blocked):
            rtl._port.write(struct.pack("<BII", 0x29, 0x1000, 1))
        flash_packet = struct.pack("<BBBI", 2, 1, 254, 0x08000000) + b"\0" * 1025
        with self.assertRaises(ro.Blocked):
            rtl._port.write(flash_packet)
        self.assertEqual(chip.sent, [])  # nothing reached the chip

    def test_start_loader_rejects_modified_loader_before_upload(self):
        chip = FakeChip()
        rtl = make(chip)
        with tempfile.NamedTemporaryFile() as bad_loader:
            bad_loader.write(b"tampered loader")
            bad_loader.flush()
            with mock.patch.object(ro, "LOADER", bad_loader.name):
                with self.assertRaisesRegex(RuntimeError, "flashloader checksum mismatch"):
                    ro.start_loader(rtl, 115200)
        self.assertNotIn(0x07, chip.sent)
        self.assertNotIn(0x01, chip.sent)
        self.assertNotIn(0x02, chip.sent)


if __name__ == "__main__":
    unittest.main()
