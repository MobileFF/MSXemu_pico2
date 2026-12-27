"""
USB keyboard diagnostic: shows why a keyboard (or a wireless keyboard's
receiver) does or does not produce keys.

For the PIO-USB firmware (RP2350-PiZero, and the default pico2 build). On
the native-USB pico2 build only the mount/report lines are available.

Usage (do not use `mpremote exec` -- run the file):
    mpremote connect <port> run mp/test/usb_kbd_diag.py

If main.py has already started the emulator, its USB host is still running
and this script uses it as it is (same connector as usb_port= in msx.ini);
otherwise it starts the host itself on the firmware's default connector.
Plug the keyboard (receiver) in after the script starts -- unplug it first
if it was already in -- wait for the device summary, then press some keys.
Every 5 seconds a status line shows the report counts (Ctrl-C ends mpremote
before the script could print anything more).

What it prints:
  - when the device mounts: VID:PID and every HID interface it exposes
    (protocol keyboard/mouse/none, boot/report mode, report descriptor
    length and bytes, and whether it uses report IDs)
  - every raw HID report, marked "-> keys" if the firmware's keyboard
    handler accepts it (a boot keyboard interface, or a keyboard report
    found in the report descriptor, possibly with a report ID) or
    "-> ignored" otherwise
  - if the device attaches but never mounts: the last setup packets, to
    show how far enumeration got
Copy the whole output when reporting a keyboard that does not work.
Some receivers do not work plugged straight into the PIO-USB port but do
work through a USB hub (see doc/hardware_guide.md); try one before
reporting.
"""
import sys
import time

import machine
import usb_host

# clk_sys on the PiZero, in kHz: what the emulator uses there.
USB_KHZ = 252000

# Print a status line this often, in seconds (0 = off): the HID reports so
# far and the failed transfers, which are not printed one by one.
STATUS_S = 5

# Seconds after attach before reporting a device that has not mounted
REPORT_AFTER_S = 5

_PROTO = {0: "none", 1: "keyboard", 2: "mouse"}
_MODE = {0: "boot", 1: "report"}
_DESC_TYPE = {1: "DEVICE", 2: "CONFIG", 3: "STRING", 6: "QUALIFIER",
              0x21: "HID", 0x22: "REPORT"}
_REQ = {0: "GET_STATUS", 5: "SET_ADDRESS", 6: "GET_DESCRIPTOR",
        9: "SET_CONFIGURATION", 0x0A: "SET_IDLE/GET_INTERFACE",
        0x0B: "SET_PROTOCOL/SET_INTERFACE"}


def _hex(b):
    return " ".join("%02X" % x for x in b)


def _report_ids(desc):
    """Report IDs declared in a HID report descriptor (item 0x85)."""
    ids = []
    i = 0
    while i < len(desc):
        prefix = desc[i]
        size = (0, 1, 2, 4)[prefix & 3]
        if prefix == 0x85 and i + 1 < len(desc):
            ids.append(desc[i + 1])
        i += 1 + size
    return ids


def _keyboard_report(desc):
    """(report ID, number of keys) of a boot-layout keyboard report in a report
    descriptor (ID 0 = reports without an ID), or None if not found. Same
    rules as the firmware's hid_find_keyboard_report() in
    src/usb_host_core.c."""
    page = size = count = usage = usage_min = bits = rid = depth = 0
    in_kbd = mods = False
    i = 0
    while i < len(desc):
        item = desc[i]
        n = (0, 1, 2, 4)[item & 3]
        if item == 0xFE or i + 1 + n > len(desc):
            return None
        v = int.from_bytes(desc[i + 1:i + 1 + n], "little")
        i += 1 + n
        tag = item & 0xFC
        if tag == 0x04:
            page = v
        elif tag == 0x74:
            size = v
        elif tag == 0x94:
            count = v
        elif tag == 0x84:
            rid = v
            bits = 0
            mods = False
        elif tag in (0xA4, 0xB4):
            return None
        elif tag == 0x08:
            usage = v
        elif tag == 0x18:
            usage_min = v
        elif tag in (0x80, 0x90, 0xA0, 0xB0, 0xC0):
            if tag == 0xA0:
                if depth == 0:
                    in_kbd = page == 1 and usage in (6, 7)
                depth += 1
            elif tag == 0xC0:
                depth -= 1
                if depth <= 0:
                    depth = 0
                    in_kbd = False
            elif tag == 0x80:
                if in_kbd and page == 7:
                    if bits == 0 and size == 1 and count == 8 and usage_min == 0xE0 and v & 3 == 2:
                        mods = True
                    elif mods and bits == 16 and size == 8 and count >= 6 and v & 3 == 0:
                        return rid, count
                bits += size * count
            usage = usage_min = 0
    return None


def _formats(itfs):
    """{instance: (interface protocol, _keyboard_report() result)}"""
    return {i[0]: (i[2], _keyboard_report(i[6]) if i[2] == 0 else None) for i in itfs}


_waiting = set()  # instances whose keyboard report is still missing its end


def _verdict(inst, fmt, ln, data):
    """What the firmware does with this report: "keys", "ignored", or "keys,
    part 1" for the first packet of a report sent as two (a report with an ID
    is 9 bytes; many receivers send 8 at most)."""
    proto, kbd = fmt
    if proto == 1:
        return "keys" if ln >= 8 else "ignored"
    if kbd is None:
        return "ignored"
    rid, keys = kbd
    if rid == 0:
        return "keys" if ln >= 8 else "ignored"
    waiting = inst in _waiting
    _waiting.discard(inst)
    if waiting and ln == min(keys - 5, 8):
        return "keys"
    if ln < 8 or data[0] != rid:
        return "ignored"
    if ln > 8:
        return "keys"
    _waiting.add(inst)
    return "keys, part 1"


def _print_setup_log():
    log = usb_host.setup_log()
    if not log:
        print("  (setup log not available on this build)")
        return
    print("  last setup packets (oldest first):")
    for e in log:
        addr, rt, req = e[0], e[1], e[2]
        wval = e[3] | (e[4] << 8)
        widx = e[5] | (e[6] << 8)
        wlen = e[7] | (e[8] << 8)
        name = _REQ.get(req, "req%d" % req) if (rt & 0x60) == 0 else "class req%d" % req
        extra = ""
        if req == 6 and (rt & 0x60) == 0:
            extra = " %s" % _DESC_TYPE.get(wval >> 8, "type0x%02X" % (wval >> 8))
        print("    addr=%d %-24s%s wValue=0x%04X wIndex=%d wLength=%d"
              % (addr, name, extra, wval, widx, wlen))


def _print_ep0_history():
    """Speed and the result of each recent control-endpoint (EP0) stage
    (PIO-USB only; see usb_host.debug3()/debug4() in src/modusb_host.c)."""
    d3 = usb_host.debug3()
    print("  speed: %s, port resets: %d" % ("full (12M)" if d3[4] else "low (1.5M)", d3[2]))
    print("  debug: %s" % (usb_host.debug(),))
    n, events = usb_host.debug4()
    print("  EP0 results (oldest first, %d total):" % n)
    for ev in events:
        result = (ev >> 28) & 0xF
        data_id = (ev >> 8) & 0xFF
        stage = {0x2D: "SETUP", 1: "DATA1", 0: "DATA0"}.get(data_id, "pid0x%02X" % data_id)
        print("    addr=%d %-5s %s" % (ev & 0xFF, stage,
                                       {1: "OK", 2: "STALL", 3: "ERROR"}.get(result, str(result))))


def _print_device():
    mount, umount, vid, pid = usb_host.dev_info()
    print()
    print("=== device mounted: VID:PID = %04X:%04X (mount #%d)" % (vid, pid, mount))
    itfs = usb_host.hid_info()
    if not itfs:
        print("  no HID interface was opened")
    kbd = False
    for inst, addr, proto, mode, dlen, cnt, desc in itfs:
        ids = _report_ids(desc)
        print("  HID instance %d: protocol=%s mode=%s report_desc=%d bytes%s"
              % (inst, _PROTO.get(proto, str(proto)), _MODE.get(mode, str(mode)),
                 dlen, "" if not ids else " report_ids=%s" % ids))
        print("    desc: %s%s" % (_hex(desc), " ..." if dlen > len(desc) else ""))
        found = _keyboard_report(desc) if proto == 0 else None
        if proto == 1:
            kbd = True
            print("    -> boot keyboard interface")
        elif found is not None:
            kbd = True
            rid = found[0]
            print("    -> keyboard reports, %s" % ("report ID %d" % rid if rid else "no report ID"))
        elif proto == 0 and dlen > len(desc):
            print("    -> no keyboard found in the part of the descriptor shown here")
    if kbd:
        print("  -> has a keyboard; press keys to see its reports")
    else:
        print("  -> NO usable keyboard found: the firmware ignores this device's keys")
    print()
    return _formats(itfs)


print("USB keyboard diagnostic (board: %s)" % sys.implementation._machine)
pio = usb_host.is_pio_usb()
already_running = pio and usb_host.debug()[0] > 0
if already_running:
    # The host survives the soft reset `mpremote run` does; init() would do
    # nothing.
    print("USB host already running (started by main.py or an earlier run)")
else:
    if "PiZero" in sys.implementation._machine:
        # The emulator gets 252MHz from the DVI output; PIO-USB does not
        # work at the power-on 150MHz.
        machine.freq(USB_KHZ * 1000)
    usb_host.init()
    print("usb_host.init() done, clk_sys = %d MHz" % (machine.freq() // 1_000_000))
_mounted = usb_host.dev_info()[0] > usb_host.dev_info()[1]
if _mounted:
    # Report a device that is already mounted right away.
    print("a device was mounted before this run:")
    _print_device()
print("plug in the keyboard / receiver, then press keys (Ctrl-C to stop)")

protos = _formats(usb_host.hid_info())
seq = usb_host.hid_reports(0)[0]
last_mount = usb_host.dev_info()[0]
last_dbg = None
if already_running:  # attaches before this run are not new ones
    _d = usb_host.debug()
    last_dbg = (_d[1], _d[4], _d[5])
attach_ms = None
setup_shown = False
counts = {}
status_ms = time.ticks_ms()
try:
    while True:
        if STATUS_S and time.ticks_diff(time.ticks_ms(), status_ms) >= STATUS_S * 1000:
            status_ms = time.ticks_ms()
            errs = sum(n for (i, ln, ok), n in counts.items() if ln == 0)
            keys = sum(n for (i, ln, ok), n in counts.items() if ok)
            print("[status] reports=%d (keys %d) failed transfers=%d"
                  % (sum(counts.values()) - errs, keys, errs))
        usb_host.task()
        mount = usb_host.dev_info()[0]
        if mount != last_mount:
            last_mount = mount
            attach_ms = None
            protos = _print_device()

        seq, reps = usb_host.hid_reports(seq)
        for s, inst, ln, data in reps:
            if ln == 0:
                _waiting.discard(inst)
                # TinyUSB reports a failed interrupt transfer as length 0
                counts[(inst, 0, False)] = counts.get((inst, 0, False), 0) + 1
                continue
            verdict = _verdict(inst, protos.get(inst, (None, None)), ln, data)
            ok = verdict == "keys"
            counts[(inst, ln, ok)] = counts.get((inst, ln, ok), 0) + 1
            print("report #%d inst=%d len=%d: %s%s  -> %s"
                  % (s, inst, ln, _hex(data), " ..." if ln > len(data) else "",
                     verdict))

        if not pio:
            continue
        # PIO-USB connection state
        dbg = usb_host.debug()
        state = (dbg[1], dbg[4], dbg[5])  # connected, attach, detach
        if state != last_dbg:
            attached = dbg[4] > (last_dbg[1] if last_dbg else 0)
            last_dbg = state
            print("[pio-usb] connected=%d attach=%d detach=%d ep_error=%d"
                  % (dbg[1], dbg[4], dbg[5], dbg[8]))
            if attached:
                attach_ms = time.ticks_ms()
                setup_shown = False
        if (attach_ms is not None and not setup_shown
                and time.ticks_diff(time.ticks_ms(), attach_ms) > REPORT_AFTER_S * 1000
                and usb_host.dev_info()[0] == last_mount):
            setup_shown = True
            print("attached %ds ago but not mounted" % REPORT_AFTER_S)
            print("  (normal on the RP2350-PiZero's onboard connector with nothing plugged in:")
            print("  R22 on the board makes it look connected; see doc/hardware_guide.md)")
            _print_setup_log()
            _print_ep0_history()
except KeyboardInterrupt:
    print()
    print("=== summary")
    print("dev_info (mount, umount, vid, pid):", usb_host.dev_info())
    if pio:
        print("debug:", usb_host.debug())
    for (inst, ln, ok), n in sorted(counts.items()):
        kind = "transfer errors" if ln == 0 else ("keys" if ok else "ignored")
        print("  inst=%d len=%d %s: %d reports" % (inst, ln, kind, n))
    if not counts:
        print("  no HID reports received")
