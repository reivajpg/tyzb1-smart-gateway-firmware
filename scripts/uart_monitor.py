#!/usr/bin/env python3
"""Passive UART capture. This program never transmits a byte to the target.

Writes three files per run in --outdir:
  <stamp>-<baud><parity>.bin   raw bytes
  <stamp>-<baud><parity>.log   timestamped, human readable
  <stamp>-<baud><parity>.json  settings and statistics
"""
import argparse
import datetime
import hashlib
import json
import os
import signal
import subprocess
import sys
import threading
import time

import serial

NAK = 0x15
STOP = threading.Event()


def stamp():
    return datetime.datetime.now().isoformat(timespec="milliseconds")


def readable(line):
    return "".join(chr(b) if 32 <= b < 127 or b == 9 else "\\x%02x" % b for b in line)


def watch(host, note):
    """Log reachability changes of another device (e.g. a production gateway)."""
    last = None
    while not STOP.is_set():
        up = subprocess.run(["ping", "-c", "1", "-W", "2", host],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
        if up != last:
            note("watch-host %s is %s" % (host, "reachable" if up else "NOT reachable"))
            last = up
        STOP.wait(2)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--port", default="/dev/serial0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--bytesize", type=int, choices=(7, 8), default=8)
    ap.add_argument("--parity", choices=("N", "E", "O"), default="N")
    ap.add_argument("--stopbits", type=float, choices=(1, 1.5, 2), default=1)
    ap.add_argument("--seconds", type=float, default=600)
    ap.add_argument("--outdir", default="logs")
    ap.add_argument("--watch-host", help="ping this host and log up/down changes")
    args = ap.parse_args()

    os.umask(0o077)
    os.makedirs(args.outdir, exist_ok=True)
    base = os.path.join(args.outdir, "%s-%d%s" % (
        datetime.datetime.now().strftime("%Y%m%d-%H%M%S"), args.baud, args.parity))
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda *_: STOP.set())

    try:
        port = serial.Serial(args.port, args.baud, bytesize=args.bytesize, parity=args.parity,
                             stopbits=args.stopbits, timeout=0.2, xonxoff=False,
                             rtscts=False, dsrdtr=False, exclusive=True)
    except (serial.SerialException, OSError) as exc:
        sys.exit("cannot open %s: %s" % (args.port, exc))

    digest = hashlib.sha256()
    total = printable = naks = 0
    pending = b""
    lock = threading.Lock()
    with port, open(base + ".bin", "wb") as raw, open(base + ".log", "w") as log:
        def note(text):
            with lock:
                log.write("%s # %s\n" % (stamp(), text))
                log.flush()

        note("listening on %s %d %d%s%g, receive only" % (
            args.port, args.baud, args.bytesize, args.parity, args.stopbits))
        if args.watch_host:
            threading.Thread(target=watch, args=(args.watch_host, note), daemon=True).start()
        port.reset_input_buffer()
        end = time.monotonic() + args.seconds
        last_data = time.monotonic()
        while not STOP.is_set() and time.monotonic() < end:
            chunk = port.read(4096)
            if chunk:
                last_data = time.monotonic()
                raw.write(chunk)
                raw.flush()
                digest.update(chunk)
                total += len(chunk)
                naks += chunk.count(NAK)
                printable += sum(1 for b in chunk if 32 <= b < 127 or b in (9, 10, 13))
                pending += chunk
            lines = pending.split(b"\n")
            pending = lines.pop()
            if pending and (len(pending) > 200 or time.monotonic() - last_data > 0.5):
                lines.append(pending)
                pending = b""
            with lock:
                for line in lines:
                    log.write("%s %s\n" % (stamp(), readable(line.rstrip(b"\r"))))
                log.flush()
        STOP.set()
        if pending:
            log.write("%s %s\n" % (stamp(), readable(pending)))

    summary = {"port": args.port, "baud": args.baud, "bytesize": args.bytesize,
               "parity": args.parity, "stopbits": args.stopbits, "bytes": total,
               "printable_ratio": round(printable / total, 3) if total else None,
               "nak_bytes": naks, "sha256": digest.hexdigest()}
    with open(base + ".json", "w") as fh:
        json.dump(summary, fh, indent=2)
    print(json.dumps(summary))


if __name__ == "__main__":
    main()
