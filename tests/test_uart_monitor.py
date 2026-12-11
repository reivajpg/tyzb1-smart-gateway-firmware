"""The monitor records exactly what arrives on a pseudo-terminal and sends nothing."""
import glob
import os
import pty
import subprocess
import sys
import tempfile
import time
import unittest

SCRIPT = os.path.join(os.path.dirname(__file__), "..", "scripts", "uart_monitor.py")


class MonitorTests(unittest.TestCase):
    def test_capture_is_exact_and_receive_only(self):
        master, slave = pty.openpty()
        payload = b"ROM:[V1.0]\r\nbinary \x00\xff end\r\npartial"
        with tempfile.TemporaryDirectory() as tmp:
            proc = subprocess.Popen(
                [sys.executable, SCRIPT, "--port", os.ttyname(slave), "--seconds", "4",
                 "--outdir", tmp], stdout=subprocess.PIPE, text=True)
            time.sleep(2)
            os.write(master, payload)
            proc.communicate(timeout=60)
            with open(glob.glob(tmp + "/*.bin")[0], "rb") as fh:
                self.assertEqual(fh.read(), payload)
            with open(glob.glob(tmp + "/*.log")[0]) as fh:
                self.assertIn("binary \\x00\\xff end", fh.read())
        os.set_blocking(master, False)
        with self.assertRaises(BlockingIOError):
            os.read(master, 16)


if __name__ == "__main__":
    unittest.main()
