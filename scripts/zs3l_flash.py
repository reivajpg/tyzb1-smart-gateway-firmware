#!/usr/bin/env python3
"""ZS3L (EFR32MG21) NCP firmware upgrade over the TYZB1 gateway's network bridge.

Needs gateway firmware tyzb1-v1.0 or later (POST /zigbee/reset?boot=B&flow=F on :8080).
The UART bridge is TCP :80. The Gecko bootloader is entered by holding the ZS3L boot pin
(RTL PB4) at --boot while PA28 pulses the reset, with UART flow control off; the NCP
application runs with PB4 high and RTS/CTS on.

Commands:
  menu    enter the bootloader and print its banner/menu, then leave it running there
  upload  enter the bootloader and send a .gbl by XMODEM-CRC (menu 1), then run it (menu 2)
  run     normal start: PB4 high, reset, RTS/CTS on

Only the NCP application area is written, by the chip's own bootloader; this script never
talks to anything else on the EFR32. XMODEM sender after dzerik/zs3l-ncp-flash-over-network
(MIT, see NOTICE.md).
"""
import argparse
import hashlib
import json
import socket
import struct
import sys
import time
import urllib.request

BRIDGE_PORT = 80
CTRL_PORT = 8080
# Silicon Labs GBL tag IDs (Gecko bootloader file format, UG266/UG489).
GBL_TAGS = {0x03A617EB: "HEADER", 0xF40A0AF4: "APPLICATION", 0xFE0101FE: "PROG",
            0xFD0303FD: "ERASEPROG", 0xFD0505FD: "PROG_LZ4", 0xFD0707FD: "PROG_LZMA",
            0xFC0404FC: "END", 0xF60808F6: "METADATA", 0xF50909F5: "BOOTLOADER",
            0x5EA617EB: "SE_UPGRADE", 0xF70A0AF7: "SIGNATURE", 0xF30B0BF3: "CERTIFICATE",
            0xFA0606FA: "ENCRYPTION_INIT", 0xF90707F9: "ENCRYPTION_DATA",
            0x76A617EB: "VERSION_DEPENDENCY"}
# Only an NCP application may be sent: never BOOTLOADER or SE_UPGRADE.
ALLOWED_TAGS = {"HEADER", "APPLICATION", "PROG", "ERASEPROG", "PROG_LZ4", "PROG_LZMA",
                "METADATA", "END"}
PROG_TAGS = {"PROG", "ERASEPROG", "PROG_LZ4", "PROG_LZMA"}
APP_START = 0x4000  # MG21 Gecko bootloader occupies 0x0000-0x3FFF


def reset(host, boot, flow):
    req = urllib.request.Request(f"http://{host}:{CTRL_PORT}/zigbee/reset?boot={boot}&flow={flow}",
                                 data=b"", method="POST")
    with urllib.request.urlopen(req, timeout=10) as r:
        return r.read().decode(errors="replace").strip()


def read_for(s, seconds):
    buf, end = b"", time.time() + seconds
    while time.time() < end:
        s.settimeout(max(0.05, end - time.time()))
        try:
            d = s.recv(512)
        except (socket.timeout, TimeoutError):
            break
        if not d:
            break
        buf += d
    return buf


def printable(b):
    return "".join(chr(c) if 32 <= c < 127 or c in (10, 13) else "." for c in b)


def enter_bootloader(host, boot, tries):
    for k in range(1, tries + 1):
        s = socket.create_connection((host, BRIDGE_PORT), timeout=6)
        read_for(s, 0.3)  # drop anything queued
        print(f"attempt {k}: {reset(host, boot, 0)}")
        banner = read_for(s, 2.5)
        if b"Gecko" not in banner:
            s.sendall(b"\r\n")  # the menu is reprinted on a newline
            banner += read_for(s, 1.5)
        if b"Gecko" in banner or b"upload" in banner.lower():
            return s, banner
        print(f"  no bootloader banner ({len(banner)} bytes: {printable(banner[:80])!r})")
        s.close()
    return None, b""


def check_gbl(path):
    data = open(path, "rb").read()
    i, meta, tags = 0, {}, []
    while i + 8 <= len(data):
        tag, length = struct.unpack_from("<II", data, i)
        name = GBL_TAGS.get(tag, hex(tag))
        tags.append(name)
        if name not in ALLOWED_TAGS:
            raise SystemExit(f"{path}: refused, contains tag {name}")
        if name in PROG_TAGS and struct.unpack_from("<I", data, i + 8)[0] < APP_START:
            raise SystemExit(f"{path}: refused, {name} below 0x{APP_START:x} (bootloader area)")
        if name == "METADATA":
            meta = json.loads(data[i + 8:i + 8 + length])
        i += 8 + length
        if name == "END":
            break
    if not any(t in PROG_TAGS for t in tags):
        raise SystemExit(f"{path}: no program data")
    if not tags or tags[0] != "HEADER" or tags[-1] != "END" or data[i:].strip(b"\xff"):
        raise SystemExit(f"{path}: not a well-formed GBL file (tags {tags})")
    if meta.get("fw_type") != "zigbee_ncp":
        raise SystemExit(f"{path}: metadata fw_type is {meta.get('fw_type')!r}, not zigbee_ncp")
    print(f"gbl {path}: {len(data)} bytes sha256 {hashlib.sha256(data).hexdigest()[:16]} tags {tags}")
    print(f"  metadata {meta}")
    return data


def crc16_xmodem(data):
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) if crc & 0x8000 else crc << 1
            crc &= 0xFFFF
    return crc


def xmodem_send(s, data):
    s.sendall(b"1")  # menu: 1 = upload gbl
    got = read_until(s, b"C", 15)
    if b"C" not in got:
        raise SystemExit(f"bootloader did not start XMODEM-CRC: {printable(got[-120:])!r}")
    blocks = [data[i:i + 128] for i in range(0, len(data), 128)]
    blocks[-1] = blocks[-1].ljust(128, b"\xff")  # as in the proven community upload
    print(f"uploading {len(blocks)} blocks")
    t0 = time.time()
    for i, blk in enumerate(blocks, 1):
        n = i & 0xFF
        crc = crc16_xmodem(blk)
        pkt = bytes([0x01, n, 0xFF - n]) + blk + bytes([crc >> 8, crc & 0xFF])
        for attempt in range(10):
            s.sendall(pkt)
            r = read_until(s, None, 6, one=True)
            if r == b"\x06":
                break
            if r == b"\x18":
                raise SystemExit(f"bootloader cancelled at block {i}")
        else:
            raise SystemExit(f"block {i} not acknowledged (last {r!r})")
        if i % 200 == 0 or i == len(blocks):
            print(f"  {i}/{len(blocks)}  {i * 128 / (time.time() - t0) / 1024:.1f} KiB/s")
    s.sendall(b"\x04")  # EOT
    fin = read_until(s, None, 3, one=True)
    tail = read_for(s, 3)
    print(f"EOT reply {fin!r}; bootloader says: {printable(tail).strip()!r}")
    if fin != b"\x06" or b"complete" not in tail.lower():
        raise SystemExit("upload not confirmed by the bootloader")


def read_until(s, marker, seconds, one=False):
    buf, end = b"", time.time() + seconds
    while time.time() < end:
        s.settimeout(max(0.05, end - time.time()))
        try:
            d = s.recv(1 if one else 256)
        except (socket.timeout, TimeoutError):
            break
        if not d:
            break
        buf += d
        if one and buf in (b"\x06", b"\x15", b"\x18"):
            return buf
        if one:
            buf = b""  # ignore stray bytes between packets
        if marker and marker in buf:
            break
    return buf


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", required=True)
    sub = ap.add_subparsers(dest="cmd", required=True)
    m = sub.add_parser("menu")
    m.add_argument("--boot", type=int, choices=(0, 1), required=True)
    m.add_argument("--tries", type=int, default=3)
    u = sub.add_parser("upload")
    u.add_argument("--boot", type=int, choices=(0, 1), required=True)
    u.add_argument("--gbl", required=True)
    u.add_argument("--tries", type=int, default=3)
    sub.add_parser("run")
    a = ap.parse_args()

    if a.cmd == "run":
        print(reset(a.host, 1, 1))
        return 0
    data = check_gbl(a.gbl) if a.cmd == "upload" else None
    s, banner = enter_bootloader(a.host, a.boot, a.tries)
    if not s:
        print("bootloader not reached")
        return 2
    print("bootloader:\n" + printable(banner).strip())
    if a.cmd == "menu":
        s.close()
        return 0
    xmodem_send(s, data)
    s.sendall(b"2")  # menu: 2 = run
    print("sent run; now restart normally: " + reset(a.host, 1, 1))
    s.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
