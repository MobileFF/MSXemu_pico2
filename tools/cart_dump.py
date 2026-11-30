#!/usr/bin/env python3
"""Dump an MSX ROM cartridge through cart_bridge (doc/cart_bridge.md).

Only dump cartridges you own, and do not distribute the resulting images.

Examples:
    python3 tools/cart_dump.py /dev/ttyACM0 -o mygame.rom
    python3 tools/cart_dump.py COM5 --mapper konamiscc --slot B -o game.rom
    python3 tools/cart_dump.py /dev/ttyACM0 --probe
    python3 tools/cart_dump.py /dev/ttyACM0 --peek 4000 64
    python3 tools/cart_dump.py /dev/ttyACM0 --cmd "TIMING 800"

Requires pyserial (pip install pyserial).
"""
import argparse
import struct
import sys
import time
import zlib

try:
    import serial
except ImportError:
    sys.exit("pyserial is required: pip install pyserial")

MAPPERS = ("auto", "plain", "ascii8", "ascii16", "konami", "konamiscc")


class Bridge:
    def __init__(self, port, baud=115200, timeout=10.0):
        self.s = serial.Serial(port, baud, timeout=timeout)
        time.sleep(0.2)
        self.s.reset_input_buffer()

    def send(self, line):
        self.s.write((line + "\n").encode("ascii"))

    def read_exact(self, n):
        data = self.s.read(n)
        if len(data) != n:
            raise IOError("timeout: expected %d bytes, got %d" % (n, len(data)))
        return data

    def reply(self, quiet=False):
        """Read lines until OK/ERR; '# ...' lines are progress/log output."""
        while True:
            raw = self.s.readline()
            if not raw:
                raise IOError("timeout waiting for reply")
            line = raw.decode("ascii", "replace").rstrip("\r\n")
            if line.startswith("#"):
                if not quiet:
                    print(line[1:].strip(), file=sys.stderr)
                continue
            if line.startswith("OK"):
                return line[2:].strip()
            if line.startswith("ERR"):
                raise RuntimeError(line[3:].strip())

    def command(self, line, quiet=False):
        self.send(line)
        return self.reply(quiet)

    def dump(self, mapper):
        self.send("DUMP" if mapper == "auto" else "DUMP " + mapper)
        head = self.reply().split()
        kind, size = head[0], int(head[1])
        print("mapper %s, %d bytes (%d KB)" % (kind, size, size // 1024), file=sys.stderr)
        out = bytearray()
        unstable = 0
        while True:
            tag = self.read_exact(1)
            if tag == b"E":
                total = struct.unpack("<I", self.read_exact(4))[0]
                break
            if tag not in (b"D", b"U"):
                self.s.write(b"X")
                raise IOError("protocol error: unexpected byte %r" % tag)
            n = struct.unpack("<H", self.read_exact(2))[0]
            data = self.read_exact(n)
            crc = struct.unpack("<I", self.read_exact(4))[0]
            if zlib.crc32(data) & 0xFFFFFFFF != crc:
                self.s.write(b"N")
                continue
            if tag == b"U":
                unstable += 1
            out += data
            self.s.write(b"A")
            sys.stderr.write("\r%3d%%" % (len(out) * 100 // size))
            sys.stderr.flush()
        sys.stderr.write("\n")
        if zlib.crc32(out) & 0xFFFFFFFF != total or len(out) != size:
            raise IOError("whole-image CRC/size mismatch")
        if unstable:
            print("warning: %d chunk(s) never read back identically — check contacts/timing"
                  % unstable, file=sys.stderr)
        return kind, bytes(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port", help="cart_bridge USB serial port (e.g. /dev/ttyACM0, COM5)")
    ap.add_argument("-o", "--output", help="output .rom file (default: cart_<crc32>.rom)")
    ap.add_argument("--mapper", default="auto", choices=MAPPERS)
    ap.add_argument("--slot", choices=("A", "B"), default="A")
    ap.add_argument("--timing", type=int, help="/RD low time in ns (default 500)")
    ap.add_argument("--probe", action="store_true", help="only identify mapper and size")
    ap.add_argument("--peek", nargs="+", metavar=("ADDR", "LEN"), help="hex dump CPU address range (hex addr)")
    ap.add_argument("--cmd", help="send one raw protocol command and print the reply")
    a = ap.parse_args()

    b = Bridge(a.port)
    info = b.command("INFO", quiet=True)
    if not a.cmd:
        print(info, file=sys.stderr)
    b.command("SLOT " + a.slot)
    if a.timing:
        b.command("TIMING %d" % a.timing)

    if a.cmd:
        print(b.command(a.cmd))
        return
    if a.peek:
        b.command("PEEK " + " ".join(a.peek))
        return
    if a.probe:
        print(b.command("PROBE" if a.mapper == "auto" else "PROBE " + a.mapper))
        return

    kind, data = b.dump(a.mapper)
    name = a.output or "cart_%08x.rom" % (zlib.crc32(data) & 0xFFFFFFFF)
    with open(name, "wb") as f:
        f.write(data)
    print("wrote %s (%s, %d bytes, crc32 %08x)"
          % (name, kind, len(data), zlib.crc32(data) & 0xFFFFFFFF), file=sys.stderr)


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, IOError) as e:
        sys.exit("error: %s" % e)
