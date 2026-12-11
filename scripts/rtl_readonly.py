#!/usr/bin/env python3
"""Read-only RTL8721D (AmebaD) flash dumper.

Uses pvvx's rtltool.py for the ROM protocol, but every byte sent to the chip first
passes through GuardedPort, which refuses anything that could change flash, eFuse or
registers. The only upload allowed is Realtek's flashloader into SRAM.

  probe   listen only; in UART download mode the ROM sends 0x15 repeatedly
  dump    load the flashloader into SRAM and read flash to a file
"""
import argparse
import datetime
import hashlib
import io
import json
import os
import struct
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
VENDOR = os.environ.get("RTL_VENDOR_DIR", os.path.join(HERE, "..", "tools", "vendor"))
sys.path.insert(0, VENDOR)
import rtltool  # noqa: E402

LOADER = os.path.join(VENDOR, "imgtool_flashloader_amebad.bin")
LOADER_SHA256 = "9307121385cb390dfd2da64da2c6c515f17b5a9556b3d04021487c9b9f220b55"
RAM_START = 0x00082000
RAM_END = 0x00092000
NAK = 0x15


class Blocked(RuntimeError):
    """A transmission that is not on the read-only list."""


def check_tx(data):
    """Raise Blocked unless data is a known non-modifying command."""
    data = bytes(data)
    if not data:
        raise Blocked("empty write")
    cmd, size = data[0], len(data)
    if size == 1 and cmd in (0x04, 0x06, 0x07, 0x18):  # EOT, ACK, XMODEM start, CAN
        return
    if cmd == 0x05 and size == 2:  # set UART baud
        return
    if cmd == 0x31 and size == 5:  # read one dword
        return
    if cmd == 0x20 and size == 6:  # read flash blocks
        return
    if cmd == 0x21 and size == 3 and data[1] in (0x05, 0x35, 0x15) and data[2] == 1:
        return  # read a flash status register
    if cmd == 0x27 and size == 7:  # checksum a flash range
        return
    if cmd in (0x01, 0x02) and size == (136 if cmd == 0x01 else 1032):  # XMODEM packet
        address = struct.unpack("<I", data[3:7])[0]
        if RAM_START <= address and address + size - 8 <= RAM_END:
            return
        raise Blocked("XMODEM packet outside SRAM: 0x%08x" % address)
    raise Blocked("command 0x%02x (%d bytes) is not on the read-only list" % (cmd, size))


class GuardedPort:
    def __init__(self, port):
        object.__setattr__(self, "_inner", port)

    def write(self, data):
        check_tx(data)
        return self._inner.write(data)

    def __getattr__(self, name):
        if name in ("write_timeout", "writelines", "send_break", "break_condition"):
            raise Blocked(name + " is not available")
        return getattr(self._inner, name)

    def __setattr__(self, name, value):
        setattr(self._inner, name, value)


def attach(rtl):
    """Guard an rtltool.RTLXMD instance and satisfy its module globals."""
    rtl._port = GuardedPort(rtl._port)
    rtltool.rtl = rtl  # RTLXMD.Floader refers to a module global
    rtltool.RTLZ_FLOADER = LOADER
    return rtl


def log(message):
    print("%s %s" % (datetime.datetime.now().strftime("%H:%M:%S"), message), flush=True)


def probe(port_name, seconds, capture=None):
    """Listen until a run of NAKs shows download mode, or until the time is up."""
    import serial
    data = b""
    ready = False
    with serial.Serial(port_name, 115200, timeout=0.2, exclusive=True) as port:
        end = time.monotonic() + seconds
        while not ready and time.monotonic() < end:
            data += port.read(256)
            ready = data.endswith(bytes([NAK]) * 5)
    if capture:
        with open(capture, "wb") as fh:
            fh.write(data)
    log("received %d bytes, %d of them NAK: %s" % (
        len(data), data.count(NAK), "UART DOWNLOAD MODE" if ready else "not in download mode"))
    if data:
        log("last bytes: %s" % data[-48:].hex(" "))
    return ready


def word_sum(data):
    return sum(struct.unpack("<%dI" % (len(data) // 4), data)) & 0xFFFFFFFF


def read_range(rtl, offset, size, retries=3, split=True):
    for attempt in range(1, retries + 1):
        buf = io.BytesIO()
        if rtl.ReadBlockFlash(buf, offset, size) and len(buf.getvalue()) == size:
            return buf.getvalue()
        log("read failed at 0x%06x (attempt %d of %d)" % (offset, attempt, retries))
        rtl._port.write(b"\x18")
        time.sleep(1.0)
        rtl._port.reset_input_buffer()
    if split and size > 4096:
        log("reading 0x%06x in 4 KiB pieces" % offset)
        return b"".join(read_range(rtl, offset + part, min(4096, size - part), retries, split=False)
                        for part in range(0, size, 4096))
    raise RuntimeError("could not read flash at 0x%06x" % offset)


def start_loader(rtl, baud):
    """Same order as Realtek's uploader: 0x07, loader into SRAM, EOT, then talk to it.

    The ROM of some chips only echoes a 0x31 read, so rtltool.Floader (which insists on
    reading first) cannot be used.
    """
    rtl._port.reset_input_buffer()
    if rtl.ReadRegs(RAM_START, 4) == [0x21, 0x20, 0x08, 0x00]:
        log("flashloader is already running")
    else:
        time.sleep(0.2)
        rtl._port.reset_input_buffer()
        log("uploading the flashloader to SRAM")
        with open(LOADER, "rb") as fh:
            loader = fh.read()
            if hashlib.sha256(loader).hexdigest() != LOADER_SHA256:
                raise RuntimeError("flashloader checksum mismatch")
            if not rtl.WriteBlockMem(io.BytesIO(loader), RAM_START, len(loader)):
                raise RuntimeError("flashloader upload not acknowledged (download mode?)")
        time.sleep(0.5)
        rtl._port.reset_input_buffer()
        if not rtl.WaitResp(bytes([NAK])):
            raise RuntimeError("flashloader did not start")
        log("flashloader is running")
    if baud != 115200 and not rtl.SetBaud(baud):
        raise RuntimeError("could not change baud rate")


def dump(rtl, out, size, chunk, baud, resume=False):
    if size % 4096 or chunk % 4096 or size <= 0 or size > 0x1000000:
        raise ValueError("size and chunk must be multiples of 4096, size at most 16 MiB")
    if os.path.exists(out):
        raise FileExistsError(out + " exists; dumps are never overwritten")
    with open(LOADER, "rb") as fh:
        if hashlib.sha256(fh.read()).hexdigest() != LOADER_SHA256:
            raise RuntimeError("flashloader checksum mismatch")
    start_loader(rtl, baud)
    status = []
    for number in range(3):
        value = rtl.GetFlashStatus(number)
        status.append(value.hex() if value else None)
    log("flash status registers: %s" % status)

    digest = hashlib.sha256()
    agree = differ = 0
    started = time.monotonic()
    done = 0
    if resume and os.path.exists(out + ".part"):
        with open(out + ".part", "rb") as old:
            existing = old.read()
        done = len(existing) // chunk * chunk
        digest.update(existing[:done])
        log("resuming at 0x%06x with %d bytes already read" % (done, done))
    with open(out + ".part", "r+b" if done else "wb") as fh:
        fh.seek(done)
        fh.truncate()
        for offset in range(done, size, chunk):
            length = min(chunk, size - offset)
            data = read_range(rtl, offset, length)
            remote = rtl.FlashWrChkSum(offset, length)
            if remote is not None and remote[0] == word_sum(data):
                agree += 1
            else:
                differ += 1
            fh.write(data)
            digest.update(data)
            log("0x%06x/0x%06x  device-checksum agree=%d differ=%d" % (
                offset + length, size, agree, differ))
    # Past the end, an N MiB part normally wraps to address 0.
    wrap = None
    if size < 0x1000000:
        wrap = read_range(rtl, size, 4096) == read_range(rtl, 0, 4096)
    rtl.RestoreBaud()
    os.rename(out + ".part", out)
    meta = {"file": os.path.basename(out), "size": size, "sha256": digest.hexdigest(),
            "baud": baud, "flash_status": status, "chunks_checksum_agree": agree,
            "chunks_checksum_differ": differ, "wraps_to_zero_after_size": wrap,
            "seconds": round(time.monotonic() - started),
            "finished": datetime.datetime.now().isoformat(timespec="seconds")}
    with open(out + ".json", "w") as fh:
        json.dump(meta, fh, indent=2)
    log("DONE " + json.dumps(meta))
    return meta


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--port", default="/dev/serial0")
    sub = ap.add_subparsers(dest="op", required=True)
    p = sub.add_parser("probe")
    p.add_argument("--seconds", type=float, default=5)
    p.add_argument("--capture", help="save the received bytes to this file")
    d = sub.add_parser("dump")
    d.add_argument("out")
    d.add_argument("--size", type=lambda x: int(x, 0), default=0x800000)
    d.add_argument("--chunk", type=lambda x: int(x, 0), default=0x10000)
    d.add_argument("--baud", type=int, default=115200)
    d.add_argument("--resume", action="store_true", help="continue an existing .part file")
    args = ap.parse_args()
    os.umask(0o077)
    if args.op == "probe":
        sys.exit(0 if probe(args.port, args.seconds, args.capture) else 1)
    rtl = attach(rtltool.RTLXMD(args.port, timeout=3))
    try:
        dump(rtl, args.out, args.size, args.chunk, args.baud, args.resume)
    except (Blocked, RuntimeError, ValueError, OSError) as exc:
        log("FAILED: %s" % exc)
        sys.exit(2)
    finally:
        rtl._port.close()


if __name__ == "__main__":
    main()
