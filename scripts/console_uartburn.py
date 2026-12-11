#!/usr/bin/env python3
"""Ask a running AmebaD firmware to reboot into UART download mode.

Sends only an empty line and the SDK monitor command "reboot uartburn" (sets a backup
register flag and resets via the watchdog; no flash writes - see ameba-rtos-d
component/soc/realtek/amebad/app/monitor/ram/monitor_hp.c and monitor_lp.c).
Does nothing useful if the firmware has its log console disabled.
"""
import sys
import time

import serial


def listen(port, seconds):
    data, end = b"", time.monotonic() + seconds
    while time.monotonic() < end:
        data += port.read(256)
    return data


def main():
    with serial.Serial("/dev/serial0", 115200, timeout=0.05, exclusive=True) as port:
        for text, wait in ((b"\r\n", 1.5), (b"reboot uartburn\r\n", 3.0)):
            port.reset_input_buffer()
            port.write(text)
            port.flush()
            reply = listen(port, wait)
            print("sent %r -> %d bytes: %r" % (text, len(reply), reply[:200]), flush=True)
            if reply.count(0x15) >= 5:
                print("UART DOWNLOAD MODE")
                return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
