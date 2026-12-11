#!/usr/bin/env python3
"""Live wiring indicator; run on the Pi and adjust wires while watching. Ctrl-C stops.

GATEWAY SIGNAL  pin 10 receives the download-mode NAKs
GATEWAY DATA    pin 10 receives other bytes (boot log, or a bad contact)
LOOPBACK OK     a jumper from pin 8 to pin 10 returns what the Pi sends
NOTHING         pin 10 receives nothing
The probe bytes (0x55) are sent only while nothing is being received.
"""
import sys
import time

import serial

PROBE = b"UUUU"


def classify(port):
    port.reset_input_buffer()
    data = port.read(4096)  # returns after the 0.5 s timeout
    if data.count(0x15) >= 5 and data.count(0x15) >= 0.9 * len(data):
        return "GATEWAY SIGNAL  (pin 10 good, %d NAK)" % data.count(0x15)
    if data:
        return "GATEWAY DATA    (%d bytes: %s)" % (len(data), data[:12].hex(" "))
    port.write(PROBE)
    port.flush()
    if port.read(len(PROBE)) == PROBE:
        return "LOOPBACK OK     (pin 8 and pin 10 connected)"
    return "NOTHING         (no signal on pin 10)"


def main():
    with serial.Serial("/dev/serial0", 115200, timeout=0.5, exclusive=True) as port:
        try:
            while True:
                print(time.strftime("%H:%M:%S"), classify(port), flush=True)
                time.sleep(0.3)
        except KeyboardInterrupt:
            sys.exit(0)


if __name__ == "__main__":
    main()
