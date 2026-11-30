# msx_cartlink.py — read a real cartridge through cart_bridge (plan 2).
#
# A second Pico 2 running cart_bridge (cart_bridge/, doc/cart_bridge.md)
# sits on a KZ80-MSXCTRG slot board and answers the same line protocol on
# its UART1 (GP20 TX / GP21 RX) as on USB. This module talks to it over
# this board's UART0 on GP0 (TX) / GP1 (RX), at 2,000,000 bps 8N1:
#
#   emulator GP0 (TX) -> cart_bridge J6-3 (RX, GP21)
#   emulator GP1 (RX) <- cart_bridge J6-2 (TX, GP20)
#   GND               -- J6-1
#
# GP0/1 are free on the default pico2 (PIO-USB) build, whose REPL is on
# native USB CDC. The pico2_nativeusb build uses UART0 on GP0/1 for its
# REPL instead, so this link does not work there.
#
# dump_to_sd() sends DUMP, receives the image in 4KB chunks (each with its
# own CRC32, ACKed one by one — the same framing tools/cart_dump.py uses),
# writes it to /sd/msx/cart/cart_<crc32>.rom and returns that path; the
# caller then boots it with the normal load_cart_smart() path, so plain
# and Mega ROMs are handled exactly like files on the card.
#
# Only dump cartridges you own; never distribute the images.

import time
import struct
import binascii
import machine
import uos

UART_ID = 0
TX_PIN = 0
RX_PIN = 1
BAUD = 2_000_000
CART_DIR = "/sd/msx/cart"

# The bridge may still be booting when the emulator asks (e.g. both
# powered from the same 5V): retry the first INFO for this long.
_CONNECT_MS = 4000
# PROBE/DUMP planning (bank CRCs for a 512KB Mega ROM) prints '#' progress
# lines; give up only if nothing at all arrives for this long.
_REPLY_MS = 20000
_CHUNK_MS = 3000


class BridgeError(Exception):
    pass


class _Link:
    def __init__(self):
        self.u = machine.UART(UART_ID, baudrate=BAUD,
                              tx=machine.Pin(TX_PIN), rx=machine.Pin(RX_PIN),
                              rxbuf=8192, txbuf=64, timeout=20, timeout_char=5)
        self.drain()

    def close(self):
        try:
            self.u.deinit()
        except Exception:
            pass

    def drain(self):
        while self.u.any():
            self.u.read()

    def send(self, line):
        self.u.write(line + "\n")

    def read_line(self, timeout_ms):
        buf = bytearray()
        deadline = time.ticks_add(time.ticks_ms(), timeout_ms)
        while time.ticks_diff(deadline, time.ticks_ms()) > 0:
            b = self.u.read(1)
            if not b:
                continue
            if b == b"\n":
                return buf.decode().rstrip("\r")
            if len(buf) < 200:
                buf.extend(b)
        return None

    def reply(self, timeout_ms, progress=None):
        # Lines until OK/ERR; '#' lines are progress. The timeout restarts
        # on every line received, so a long PROBE stays alive.
        while True:
            line = self.read_line(timeout_ms)
            if line is None:
                raise BridgeError("no reply from cart_bridge")
            if line.startswith("#"):
                if progress:
                    progress(line[1:].strip())
                continue
            if line.startswith("OK"):
                return line[2:].strip()
            if line.startswith("ERR"):
                raise BridgeError(line[3:].strip())

    def read_exact(self, mv, n, timeout_ms):
        got = 0
        deadline = time.ticks_add(time.ticks_ms(), timeout_ms)
        while got < n:
            r = self.u.readinto(mv[got:n])
            if r:
                got += r
            elif time.ticks_diff(deadline, time.ticks_ms()) <= 0:
                raise BridgeError("timeout during transfer")


def _connect(link):
    deadline = time.ticks_add(time.ticks_ms(), _CONNECT_MS)
    while True:
        link.drain()
        link.send("INFO")
        try:
            info = link.reply(600)
            if info.startswith("cart_bridge"):
                return info
        except BridgeError:
            pass
        if time.ticks_diff(deadline, time.ticks_ms()) <= 0:
            raise BridgeError("cart_bridge not found (GP0/GP1)")


def _mkdirs(path):
    cur = ""
    for part in path.strip("/").split("/"):
        cur += "/" + part
        try:
            uos.mkdir(cur)
        except OSError:
            pass


def _exists(path):
    try:
        uos.stat(path)
        return True
    except OSError:
        return False


def dump_to_sd(scratch=None, status=None, mapper="auto"):
    """Dump the cartridge in SLOT-A to the SD card.

    scratch: optional 4KB+ writable buffer (e.g. msx.get_scratch_view())
             so the transfer doesn't need a GC-heap allocation.
    status:  optional callable(str) for on-screen progress.
    Returns (path, mapper_name, size). Raises BridgeError / OSError.
    """
    def say(msg):
        print("CARTLINK:", msg)
        if status:
            try:
                status(msg)
            except Exception:
                pass

    if scratch is None or len(scratch) < 4096:
        scratch = bytearray(4096)
    mv = memoryview(scratch)
    hdr = bytearray(4)
    hmv = memoryview(hdr)

    link = _Link()
    tmp = CART_DIR + "/_dump.tmp"
    f = None
    try:
        say("Connecting...")
        say(_connect(link))
        link.send("SLOT A")
        link.reply(2000)
        say("Detecting mapper...")
        link.send("DUMP" if mapper == "auto" else "DUMP " + mapper)
        head = link.reply(_REPLY_MS, progress=say).split()
        kind, size = head[0], int(head[1])
        say("%s %dKB" % (kind, size // 1024))

        _mkdirs(CART_DIR)
        f = open(tmp, "wb")
        total = 0
        crc_all = 0
        unstable = 0
        last_pct = -1
        while True:
            link.read_exact(hmv, 1, _CHUNK_MS)
            tag = hdr[0]
            if tag == 0x45:                      # 'E'
                link.read_exact(hmv, 4, _CHUNK_MS)
                end_crc = struct.unpack("<I", hdr)[0]
                break
            if tag not in (0x44, 0x55):          # 'D', 'U'
                link.u.write(b"X")
                raise BridgeError("protocol error 0x%02x" % tag)
            link.read_exact(hmv, 2, _CHUNK_MS)
            n = hdr[0] | (hdr[1] << 8)
            if n > len(scratch):
                link.u.write(b"X")
                raise BridgeError("chunk too large")
            link.read_exact(mv, n, _CHUNK_MS)
            link.read_exact(hmv, 4, _CHUNK_MS)
            want = struct.unpack("<I", hdr)[0]
            if binascii.crc32(mv[:n]) != want:
                link.u.write(b"N")
                continue
            f.write(mv[:n])
            crc_all = binascii.crc32(mv[:n], crc_all)
            total += n
            if tag == 0x55:
                unstable += 1
            link.u.write(b"A")
            pct = total * 100 // size if size else 100
            if pct // 10 != last_pct // 10:
                last_pct = pct
                say("Reading %d%%" % pct)
        f.close()
        f = None
        if total != size or crc_all != end_crc:
            raise BridgeError("image CRC/size mismatch")
        if unstable:
            say("warning: %d unstable chunk(s)" % unstable)

        path = CART_DIR + "/cart_%08x.rom" % crc_all
        if _exists(path):
            uos.remove(tmp)          # same image already on the card
        else:
            uos.rename(tmp, path)
        say("Saved %s" % path.rsplit("/", 1)[-1])
        return path, kind, size
    finally:
        if f:
            f.close()
            try:
                uos.remove(tmp)
            except OSError:
                pass
        link.close()
