"""
RP2350-PiZero: USB keyboard connector test (onboard PIO-USB port and header
pins 15/16 = HAT). Works on both the MSX and the PB-1000 pizero firmware.

    mpremote connect <port> run mp/test/usb_port_test.py

The connectors can only be chosen before the USB host starts. If main.py has
already started the emulator, this script tests the connectors chosen by
usb_port in msx.ini / pb1000.ini (set it to "both" to test both, then restart
the board). Otherwise it uses PINS: (28,) = onboard, (22,) = HAT.
Prints a line when a port's state changes and the raw 8-byte report when a
key is pressed or released. Ctrl-C to stop.

The onboard port always looks connected (full-speed), even with nothing
plugged in: resistor R22 on the board pulls D+ (GP28) up to 3.3V. Look at the
"recognized devices" line to see whether a device is really there. It counts
both ports together, and does not go down when a device is unplugged from the
onboard port, because R22 also hides that.
"""
import time
import machine
import usb_host

PINS = (28, 22)
SECONDS = 120
NAMES = {28: "onboard", 22: "HAT"}

if usb_host.ports():
    print("USB host already running: using the usb_port setting it started with")
else:
    machine.freq(252_000_000)  # what the DVI output sets in the emulators
    usb_host.set_pins(*PINS)
    usb_host.init()
print("ports in use:", [NAMES[p[0]] for p in usb_host.ports()])

if hasattr(usb_host, "get_hid_report"):  # MSX
    def new_reports():
        global _last
        r = bytes(usb_host.get_hid_report())
        if r != _last:
            _last = r
            return [r]
        return []
    _last = bytes(8)
else:                                    # PB-1000
    def new_reports():
        global _seq
        n, log = usb_host.hid_reports(_seq)
        _seq = n
        return [r[-1] for r in log]
    _seq = 0


def port_state(dp, connected, suspended, fullspeed):
    if not connected:
        return "no device"
    if dp == 28 and fullspeed:
        return "D+ high (always, because of R22 on the board: not proof of a device)"
    return ("full-speed" if fullspeed else "low-speed") + (
        " (reset)" if suspended else " device")

HAS_DEV_INFO = hasattr(usb_host, "dev_info")
if not HAS_DEV_INFO:
    print("this firmware is too old to show recognized devices "
          "(no usb_host.dev_info): press keys to check a keyboard instead")

last_ports = None
last_dev = None
end = time.ticks_add(time.ticks_ms(), SECONDS * 1000)
while time.ticks_diff(end, time.ticks_ms()) > 0:
    usb_host.task()
    ports = usb_host.ports()
    if ports != last_ports:
        last_ports = ports
        for dp, connected, suspended, fullspeed in ports:
            print("  %-8s GP%d/%d: %s" % (
                NAMES[dp], dp, dp + 1,
                port_state(dp, connected, suspended, fullspeed)))
    # (mount count, unmount count, vid, pid)
    dev = usb_host.dev_info() if HAS_DEV_INFO else None
    if dev != last_dev:
        last_dev = dev
        n = dev[0] - dev[1]
        print("  recognized devices:", "%d (latest %04X:%04X)" % (n, dev[2], dev[3])
              if n > 0 else "none")
    for r in new_reports():
        print("  key report:", " ".join("%02X" % b for b in r))
    time.sleep_ms(1)
print("done")
