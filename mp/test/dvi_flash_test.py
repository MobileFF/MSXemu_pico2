"""
RP2350-PiZero: does the DVI output survive writes to the onboard flash?

    mpremote connect <port> run mp/test/dvi_flash_test.py

Shows colour bars, then writes a temporary file to the onboard flash
ROUNDS times while watching the DVI scanline counter (msx.dvi_debug()) that
core1 advances about 14400 times a second. If core1 stops, the counter
freezes and the picture is lost.

Start from a power cycle if the test has stopped with FAIL before: a dead
core1 is not revived by the soft reset `mpremote run` does.
"""
import gc
import os
import time
import msx

ROUNDS = 20
SECTORS = 16            # 4KB each, per round
TMP = "/dvi_flash_test.tmp"
EXPECTED = 14400        # 240 lines x 60 frames


def beat():
    return msx.dvi_debug()[0]


def rate(ms):
    h, t = beat(), time.ticks_us()
    time.sleep_ms(ms)
    return (beat() - h) * 1000000 // time.ticks_diff(time.ticks_us(), t)


def draw_bars():
    fb = memoryview(msx.get_framebuf_back())
    colours = (0xFFFF, 0xFFE0, 0x07FF, 0x07E0, 0xF81F, 0xF800, 0x001F, 0x0000)
    line = bytearray()
    for c in colours:
        line += bytes((c >> 8, c & 0xFF)) * 32
    for y in range(192):
        fb[y * 512:(y + 1) * 512] = line
    msx.publish_framebuf()


def main():
    if rate(100) == 0:
        if beat():
            print("FAIL: core1 has already stopped. Power-cycle the board.")
            return
        msx.init()
        if not msx.init_display_hardware_dvi():
            print("FAIL: DVI init failed")
            return
        time.sleep_ms(500)
    draw_bars()
    idle = rate(1000)
    print("idle: %d scanlines/s (about %d expected)" % (idle, EXPECTED))
    if idle < EXPECTED * 9 // 10:
        print("FAIL: DVI is not running normally")
        return

    buf = bytearray(4096)
    lowest = idle
    try:
        for n in range(1, ROUNDS + 1):
            for i in range(len(buf)):
                buf[i] = (i + n) & 0xFF
            h, t = beat(), time.ticks_us()
            with open(TMP, "wb") as f:
                for _ in range(SECTORS):
                    f.write(buf)
            us = time.ticks_diff(time.ticks_us(), t)
            r = (beat() - h) * 1000000 // us
            lowest = min(lowest, r)
            after = rate(50)
            print("round %2d/%d: %4d ms, %5d scanlines/s while writing, %5d after, late=%d"
                  % (n, ROUNDS, us // 1000, r, after, msx.dvi_debug()[1]))
            if after == 0:
                print("FAIL: core1 stopped (no more DVI output)")
                return
            with open(TMP, "rb") as f:
                for _ in range(SECTORS):
                    if f.read(4096) != buf:
                        print("FAIL: the data read back is wrong")
                        return
            gc.collect()
    finally:
        try:
            os.remove(TMP)
        except OSError:
            pass
    if lowest < EXPECTED * 9 // 10:
        print("PARTIAL: core1 survived, but slowed down to %d scanlines/s" % lowest)
    else:
        print("PASS: DVI kept running through %d KB of flash writes"
              % (ROUNDS * SECTORS * 4))
    print("Did the colour bars stay stable on the screen the whole time?")


main()
