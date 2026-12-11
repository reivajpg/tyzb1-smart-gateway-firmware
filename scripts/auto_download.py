#!/usr/bin/env python3
"""Hands-free entry into UART download mode, then a read-only flash dump.

Wiring: LOG_TX -> GPIO15 (pin 10), LOG_RX -> GPIO14 (pin 8), 470 ohm between pin 10 and
GPIO18 (pin 12). The operator only unplugs and replugs the gateway.

The strap holds GPIO18 and also GPIO15 low (the board's own resistance on LOG_TX limits
the current: 470 ohm alone already drags the driven line low), released for 2 ms at a
time to see whether the gateway drives LOG_TX. Both are only driven low or left floating.
GPIO14 is an input while waiting for power-off; on every other cycle it is then driven
high (UART idle) before power returns, otherwise it stays an input.
"""
import argparse
import os
import subprocess
import sys
import time

import gpiod
from gpiod.line import Bias, Direction, Value

HERE = os.path.dirname(os.path.abspath(__file__))
RX, TX, STRAP = 15, 14, 18
LISTEN = gpiod.LineSettings(direction=Direction.INPUT, bias=Bias.PULL_DOWN)
FLOAT = gpiod.LineSettings(direction=Direction.INPUT, bias=Bias.DISABLED)
LOW = gpiod.LineSettings(direction=Direction.OUTPUT, output_value=Value.INACTIVE)


def say(text):
    print("%s %s" % (time.strftime("%H:%M:%S"), text), flush=True)


def pins_for_uart():
    for args in (["14", "a0", "pn"], ["15", "a0", "pu"], ["18", "ip", "pn"]):
        subprocess.run(["sudo", "pinctrl", "set"] + args, check=True)


def wait_for_power_cycle(deadline, tx_high):
    """Return True once the gateway has gone off and come back while strapped."""
    idle = gpiod.LineSettings(direction=Direction.OUTPUT, output_value=Value.ACTIVE)
    with gpiod.request_lines("/dev/gpiochip0", consumer="auto_download",
                             config={RX: LOW, TX: LISTEN, STRAP: LOW}) as lines:
        tx = LISTEN

        def driven():
            lines.reconfigure_lines({RX: LISTEN, TX: tx, STRAP: FLOAT})
            time.sleep(0.002)
            value = lines.get_value(RX) == Value.ACTIVE
            lines.reconfigure_lines({RX: LOW, TX: tx, STRAP: LOW})
            return value

        off_count, was_off = 0, False
        while time.monotonic() < deadline:
            if driven():
                if was_off:
                    say("gateway is ON again; waiting 2 s")
                    time.sleep(2)
                    return True
                off_count = 0
            else:
                off_count += 1
                if off_count == 5 and not was_off:
                    was_off = True
                    tx = idle if tx_high else LISTEN
                    say("gateway is OFF (pin 8 will be %s); plug it back in"
                        % ("high" if tx_high else "floating"))
            time.sleep(0.2)
    return False


def wait_for_power_up(deadline):
    """Hold GPIO14 (pin 8, the chip's LOG_RX pad) low and wait for the gateway to power up.

    Power-up is seen as the first high level on GPIO15 (the chip's LOG_TX) after at least
    1.5 s of quiet. GPIO14 is only ever driven low, and released by the caller afterwards.
    """
    with gpiod.request_lines("/dev/gpiochip0", consumer="auto_download",
                             config={TX: LOW, RX: LISTEN, STRAP: FLOAT}) as lines:
        last_high = time.monotonic()
        while time.monotonic() < deadline:
            if lines.get_value(RX) == Value.ACTIVE:
                if time.monotonic() - last_high >= 1.5:
                    say("gateway power-up seen; holding the strap 2 s more")
                    time.sleep(2.0)
                    return True
                last_high = time.monotonic()
            time.sleep(0.002)
    return False


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--seconds", type=float, default=1500)
    ap.add_argument("--out", default="dumps/original-1.bin")
    ap.add_argument("--strap", choices=("tx-pad", "rx-pad"), default="rx-pad",
                    help="rx-pad: hold the Pi TX line (pin 8) low; tx-pad: hold pin 10 low")
    args = ap.parse_args()
    sys.path.insert(0, HERE)
    import rtl_readonly

    deadline = time.monotonic() + args.seconds
    tx_high = True
    try:
        while time.monotonic() < deadline:
            say("strap held low (%s); unplug the gateway, wait 10 s, plug it back in" % args.strap)
            if args.strap == "rx-pad":
                if not wait_for_power_up(deadline):
                    break
            else:
                if not wait_for_power_cycle(deadline, tx_high):
                    break
                tx_high = not tx_high
            pins_for_uart()
            if not rtl_readonly.probe("/dev/serial0", 5):
                say("normal boot, not download mode; try the power cycle again")
                continue
            for attempt in range(1, 6):
                say("starting the dump (attempt %d)" % attempt)
                result = subprocess.run([sys.executable, os.path.join(HERE, "rtl_readonly.py"),
                                         "dump", args.out]).returncode
                if result == 0:
                    return 0
                if os.path.exists(args.out + ".part"):
                    say("dump stopped part way")
                    return 2
                time.sleep(3)
            say("download mode reached, but the chip does not answer the Pi")
            return 3
        say("time is up")
        return 1
    finally:
        pins_for_uart()


if __name__ == "__main__":
    sys.exit(main())
