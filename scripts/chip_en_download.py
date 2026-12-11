#!/usr/bin/env python3
"""Reset the gateway's Wi-Fi chip through CHIP_EN with a download strap held, then dump.

Wiring: Pi pin 16 (GPIO23) -> P4 CHIP_EN. Pi pin 8 (GPIO14, TXD) -> LOG_RX,
Pi pin 10 (GPIO15, RXD) <- LOG_TX, pin 6 -> GND. The gateway stays powered by its own USB.

Every Pi line used here is only ever driven low or left as an input, never driven high:
GPIO23 (CHIP_EN) low = chip held in reset, floating = chip runs. The strap is held low on
one of the two serial pads while the chip leaves reset, then released.

  test   power the gateway, check that CHIP_EN is connected and really resets the chip.
  try    several reset+strap attempts; on download mode run the read-only dump.
"""
import argparse
import os
import subprocess
import sys
import time

import gpiod
from gpiod.line import Bias, Direction, Value

HERE = os.path.dirname(os.path.abspath(__file__))
TXD, RXD, EN, STRAP = 14, 15, 23, 18
FLOAT = gpiod.LineSettings(direction=Direction.INPUT, bias=Bias.DISABLED)
DOWN = gpiod.LineSettings(direction=Direction.INPUT, bias=Bias.PULL_DOWN)
UP = gpiod.LineSettings(direction=Direction.INPUT, bias=Bias.PULL_UP)
LOW = gpiod.LineSettings(direction=Direction.OUTPUT, output_value=Value.INACTIVE)
CHIP = "/dev/gpiochip0"


def say(text):
    print("%s %s" % (time.strftime("%H:%M:%S"), text), flush=True)


def pins_for_uart():
    for args in (["14", "a0", "pn"], ["15", "a0", "pu"], ["23", "ip", "pn"], ["18", "ip", "pn"]):
        subprocess.run(["sudo", "pinctrl", "set"] + args, check=True)


def level(lines, pin):
    return lines.get_value(pin) == Value.ACTIVE


def test():
    """EN connected? Check that it reads high when the chip runs, and that pulling it low
    makes the chip's LOG_TX output change (it goes quiet or shows the boot burst)."""
    with gpiod.request_lines(CHIP, consumer="chip_en", config={TXD: DOWN, RXD: DOWN, EN: DOWN}) as lines:
        time.sleep(0.2)
        say("CHIP_EN with Pi pull-down: %s (high = connected to a running chip)"
            % ("high" if level(lines, EN) else "low"))
        lines.reconfigure_lines({TXD: DOWN, RXD: DOWN, EN: UP})
        time.sleep(0.2)
        say("CHIP_EN with Pi pull-up: %s" % ("high" if level(lines, EN) else "low"))
        lines.reconfigure_lines({TXD: DOWN, RXD: DOWN, EN: DOWN})
        for n in range(3):
            lines.reconfigure_lines({TXD: DOWN, RXD: DOWN, EN: LOW})
            time.sleep(0.3)
            held = level(lines, EN)
            lines.reconfigure_lines({TXD: DOWN, RXD: DOWN, EN: FLOAT})
            highs, end = 0, time.monotonic() + 2.0
            while time.monotonic() < end:
                highs += level(lines, RXD)
                time.sleep(0.002)
            say("reset %d: EN held low=%s; LOG_TX high in %d of ~2 s of samples after release"
                % (n + 1, not held, highs))
            time.sleep(1.0)
    pins_for_uart()


def one_attempt(strap, hold_ms):
    """Hold EN low, set the strap low, release EN, keep the strap, then restore the UART."""
    pad = TXD if strap == "rx-pad" else RXD     # rx-pad: Pi TXD low = chip LOG_RX low
    other = RXD if pad == TXD else TXD
    with gpiod.request_lines(CHIP, consumer="chip_en",
                             config={pad: LOW, other: FLOAT, EN: LOW}) as lines:
        time.sleep(0.3)
        lines.reconfigure_lines({pad: LOW, other: FLOAT, EN: FLOAT})
        time.sleep(hold_ms / 1000.0)
    pins_for_uart()


def attempt_with_resistor(hold_ms, probe):
    """Documented method: resistor between pin 10 and pin 12 (GPIO18). GPIO18 is held low
    (strap on LOG_TX through the resistor) while CHIP_EN is released, and stays low while
    probe() listens for the download-mode NAK stream; the UART pins are never touched."""
    with gpiod.request_lines(CHIP, consumer="chip_en", config={STRAP: LOW, EN: LOW}) as lines:
        time.sleep(0.3)
        lines.reconfigure_lines({STRAP: LOW, EN: FLOAT})
        time.sleep(hold_ms / 1000.0)
        return probe()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("action", choices=("test", "try"))
    ap.add_argument("--attempts", type=int, default=4, help="per strap choice")
    ap.add_argument("--hold-ms", type=float, default=300)
    ap.add_argument("--out", default="dumps/original-1.bin")
    ap.add_argument("--strap", choices=("pads", "resistor"), default="pads",
                    help="pads: hard-low a serial pad; resistor: resistor from pin 10 to pin 12")
    args = ap.parse_args()
    if args.action == "test":
        test()
        return 0
    sys.path.insert(0, HERE)
    import rtl_readonly
    try:
        if args.strap == "resistor":
            pins_for_uart()
            for n in range(args.attempts):
                say("attempt %d: reset with the resistor strap" % (n + 1))
                if attempt_with_resistor(args.hold_ms, lambda: rtl_readonly.probe("/dev/serial0", 4)):
                    pins_for_uart()
                    say("download mode reached with the resistor strap")
                    return subprocess.run([sys.executable, os.path.join(HERE, "rtl_readonly.py"),
                                           "dump", args.out]).returncode
            say("no download mode after %d attempts" % args.attempts)
            return 1
        for n in range(args.attempts):
            for strap in ("rx-pad", "tx-pad"):
                say("attempt %d: reset with strap on %s" % (n + 1, strap))
                one_attempt(strap, args.hold_ms)
                if rtl_readonly.probe("/dev/serial0", 4):
                    say("download mode reached with strap on %s" % strap)
                    return subprocess.run([sys.executable, os.path.join(HERE, "rtl_readonly.py"),
                                           "dump", args.out]).returncode
        say("no download mode after %d attempts per strap" % args.attempts)
        return 1
    finally:
        pins_for_uart()


if __name__ == "__main__":
    sys.exit(main())
