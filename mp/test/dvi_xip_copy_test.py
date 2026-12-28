"""
RP2350-PiZero: which part of the Mega ROM copy disturbs the DVI output?

    mpremote connect <port> run mp/test/dvi_xip_copy_test.py

Power-cycle the board first (USB must not be running yet for steps 1-3).
Needs an SD card with a Mega ROM (over 32KB, up to about 1.5MB); the first
one found is used unless ROM is set below.

Shows colour bars, then runs each step with a pause in between. Note for
every step whether the picture stays, flickers or is lost. The scanline rate
tells whether core1 kept up; the picture can still be lost if it did.
"""
import gc
import os
import time
import machine
import board_config as bc
import msx
import usb_host
from msx_menu import load_cart_smart

ROM = ""                # e.g. "/sd/msx/GAME.ROM"; empty = search the card
PAUSE_MS = 6000         # lets the monitor find the signal again
EXPECTED = 14400        # 240 lines x 60 frames


def rate(ms):
    h, t = msx.dvi_debug()[0], time.ticks_us()
    time.sleep_ms(ms)
    return (msx.dvi_debug()[0] - h) * 1000000 // time.ticks_diff(time.ticks_us(), t)


def draw_bars():
    fb = memoryview(msx.get_framebuf_back())
    line = bytearray()
    for c in (0xFFFF, 0xFFE0, 0x07FF, 0x07E0, 0xF81F, 0xF800, 0x001F, 0x0000):
        line += bytes((c >> 8, c & 0xFF)) * 32
    for y in range(192):
        fb[y * 512:(y + 1) * 512] = line
    msx.publish_framebuf()


def mount_sd():
    try:
        os.stat("/sd/.")
        os.umount("/sd")
    except OSError:
        pass
    machine.SPI(bc.SD_SPI_ID, baudrate=bc.SD_INIT_BAUD,
                sck=machine.Pin(bc.SD_SCK_PIN),
                mosi=machine.Pin(bc.SD_MOSI_PIN),
                miso=machine.Pin(bc.SD_MISO_PIN))
    import sdcard_c
    os.mount(sdcard_c.SDCard(bc.SD_SPI_ID, bc.SD_CS_PIN,
                             baudrate=bc.SD_DATA_BAUD,
                             restore_baudrate=bc.SD_DATA_BAUD), "/sd")


def find_rom(d, depth=0):
    subdirs = []
    for e in os.ilistdir(d):
        p = d + "/" + e[0]
        if e[1] & 0x4000:
            subdirs.append(p)
        elif e[0].lower().endswith(".rom") and 65536 < e[3] <= 1536 * 1024:
            return p
    if depth < 3:
        for p in subdirs:
            r = find_rom(p, depth + 1)
            if r:
                return r
    return None


def step(name, fn):
    print("\n--- %s: starts in %d s" % (name, PAUSE_MS // 1000))
    time.sleep_ms(PAUSE_MS)
    print("--- running, watch the screen")
    h, t = msx.dvi_debug()[0], time.ticks_us()
    fn()
    us = time.ticks_diff(time.ticks_us(), t)
    beats, late = msx.dvi_debug()[:2]
    print("--- %s: %d ms, %d scanlines/s (about %d expected), late=%d, %d/s after"
          % (name, us // 1000, (beats - h) * 1000000 // us, EXPECTED, late, rate(100)))


def main():
    if rate(100):
        print("NOTE: DVI is already running. Power-cycle first for a clean result.")
    mount_sd()
    rom = ROM or find_rom("/sd")
    if not rom:
        print("FAIL: no Mega ROM found on the SD card")
        return
    print("ROM: %s (%d KB)" % (rom, os.stat(rom)[6] // 1024))
    if not rate(100):
        msx.init()
        if not msx.init_display_hardware_dvi():
            print("FAIL: DVI init failed")
            return
    draw_bars()
    print("idle: %d scanlines/s" % rate(1000))

    # The copy is skipped if the flash already holds this path. The same
    # file under a relative path counts as a different one.
    os.chdir("/sd")
    paths = [rom, rom[4:]]
    buf = bytearray(4096)

    def wait():
        time.sleep_ms(8000)

    def read_sd():
        t = time.ticks_ms()
        while time.ticks_diff(time.ticks_ms(), t) < 8000:
            with open(rom, "rb") as f:
                while f.readinto(buf):
                    pass

    def copy():
        t = time.ticks_ms()
        for _ in range(2):
            paths.reverse()
            load_cart_smart(msx, 0, paths[0])
            if time.ticks_diff(time.ticks_ms(), t) > 1500:
                return
        print("NOTE: the copy was very short; use a larger ROM")

    step("1 gc.collect() x20", lambda: [gc.collect() for _ in range(20)])
    step("2 SD read, no USB", read_sd)
    step("3 flash copy, no USB", copy)
    try:
        usb_host.set_pins(*bc.USB_HOST_PORTS["both"])
        usb_host.init()
    except Exception as e:
        print("NOTE: USB init:", e)
    step("4 USB only", wait)
    step("5 SD read + USB", read_sd)
    step("6 flash copy + USB", copy)
    os.chdir("/")
    print("\nDone. In which steps was the picture lost or disturbed?")


main()
