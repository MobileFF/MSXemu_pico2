# msx_bt_menu.py — the runtime menu's "Bluetooth" screen (pair / forget
# Bluetooth keyboards) and the pairing screen, Pico 2 W only (the
# "pico2w" firmware). Ported 2026-11-29 from the sibling PB-1000
# emulator's mp/emulator_menu_bt.py, redrawn with this project's
# MenuCanvas instead of PB-1000's menu framework. Imported lazily (only
# when the user opens it, or at boot for bt_pair_on_boot=on), same as
# msx_display_settings.py etc. Comments instead of docstrings, as in the
# other menu modules.
#
# Key input: the menus read the merged USB + Bluetooth report (see
# usb_host_core_get_hid_report()), so either keyboard works here. While
# pairing a new keyboard the single Bluetooth connection is given up, so
# ESC then has to come from a USB keyboard (or wait for the timeout).

from msx_menu import (MenuCanvas, C_BLACK, C_YELLOW, C_GREEN, C_WHITE,
                      C_CYAN, C_GRAY, C_RED, _get_key, _wait_key_release,
                      HID_UP, HID_DOWN, HID_ENTER, HID_ESC)
import bt_keyboard


def _items(kbd):
    if kbd is None:
        status = "Bluetooth: off"
    else:
        name = kbd.connected_name
        status = ("Connected: %s" % name) if name else "Not connected"
    rows = [status, "Pair New Keyboard"]
    kbs = kbd.keyboards() if kbd is not None else bt_keyboard.saved_keyboards()
    for kname, _addr in kbs:
        rows.append("Remove " + kname)
    rows.append("Back")
    return rows, len(kbs)


def _draw(canvas, cursor, rows, msg):
    canvas.clear(C_BLACK)
    canvas.rect(0, 0, canvas.W, 12, C_YELLOW, fill=True)
    canvas.text("BLUETOOTH KEYBOARD", 2, 2, C_BLACK)
    y = 20
    for i, label in enumerate(rows):
        label = label[:31]
        if i == 0:
            canvas.text(label, 2, y + 1, C_CYAN)   # status line, not selectable
        elif i == cursor:
            canvas.rect(0, y, canvas.W, 10, C_GREEN, fill=True)
            canvas.text(label, 2, y + 1, C_BLACK)
        else:
            canvas.text(label, 2, y + 1, C_WHITE)
        y += 12
    if msg:
        canvas.text(msg[:31], 2, y + 6, C_CYAN)
    canvas.hline(0, canvas.H - 11, canvas.W, C_GRAY)
    canvas.text("ENTER:select  ESC:back", 2, canvas.H - 10, C_GRAY)
    canvas.flush()


def _confirm(canvas, usb_host_mod, title, line):
    import time
    canvas.clear(C_BLACK)
    canvas.rect(0, 0, canvas.W, 12, C_YELLOW, fill=True)
    canvas.text(title, 2, 2, C_BLACK)
    canvas.text(line[:31], 2, 24, C_WHITE)
    canvas.hline(0, canvas.H - 11, canvas.W, C_GRAY)
    canvas.text("ENTER:confirm  ESC:cancel", 2, canvas.H - 10, C_GRAY)
    canvas.flush()
    _wait_key_release(usb_host_mod)
    last_key = 0
    while True:
        time.sleep_ms(30)
        key = _get_key(usb_host_mod)
        if key == last_key:
            continue
        last_key = key
        if key == HID_ENTER:
            _wait_key_release(usb_host_mod)
            return True
        if key == HID_ESC:
            _wait_key_release(usb_host_mod)
            return False


def show(msx_module, usb_host_mod):
    # The runtime menu's "Bluetooth" item. Returns when the user picks
    # Back or presses ESC.
    import time
    import gc
    canvas = MenuCanvas(msx_module)
    cursor = 1
    msg = ""
    kbd = bt_keyboard.get()
    rows, n_saved = _items(kbd)
    _draw(canvas, cursor, rows, msg)
    _wait_key_release(usb_host_mod)
    last_key = 0
    last_status = rows[0]
    while True:
        time.sleep_ms(30)
        key = _get_key(usb_host_mod)
        # Keep the status line current (a keyboard connecting meanwhile).
        rows, n_saved = _items(kbd)
        if cursor >= len(rows):
            cursor = len(rows) - 1
        if key == last_key:
            if rows[0] != last_status:
                last_status = rows[0]
                _draw(canvas, cursor, rows, msg)
            continue
        last_key = key
        if key == 0:
            continue
        if key == HID_UP:
            cursor = cursor - 1 if cursor > 1 else len(rows) - 1
            msg = ""
        elif key == HID_DOWN:
            cursor = cursor + 1 if cursor < len(rows) - 1 else 1
            msg = ""
        elif key == HID_ESC:
            _wait_key_release(usb_host_mod)
            return
        elif key == HID_ENTER:
            _wait_key_release(usb_host_mod)
            label = rows[cursor]
            if label == "Back":
                return
            if cursor == 1:   # Pair New Keyboard
                try:
                    gc.collect()
                    kbd = bt_keyboard.start_on_demand()
                except Exception as e:
                    msg = "BT start failed: %s" % e
                    print("[BT] start failed:", repr(e))
                else:
                    msg = run_pairing_screen(msx_module, usb_host_mod, kbd)
                    canvas = MenuCanvas(msx_module)
            else:             # Remove <name>
                idx = cursor - 2
                if idx < n_saved:
                    kname = label[len("Remove "):]
                    if _confirm(canvas, usb_host_mod, "REMOVE KEYBOARD?", kname):
                        bt_keyboard.remove_saved(idx)
                        gc.collect()
                        msg = "Removed: %s" % kname
                    else:
                        msg = ""
            rows, n_saved = _items(kbd)
            if cursor >= len(rows):
                cursor = len(rows) - 1
        last_status = rows[0]
        _draw(canvas, cursor, rows, msg)


def _status_line(kbd):
    name = kbd.peer_name or "keyboard"
    if kbd.classic_state == 2:          # Classic keyboard: connecting/pairing
        if kbd.pin is not None or kbd.passkey is not None:
            return "Type the code on %s" % name
        return "Connecting to %s..." % name
    st = kbd.state
    if st == bt_keyboard.SCANNING:
        return "Searching..."
    if st == bt_keyboard.CONNECTING:
        return "Connecting to %s..." % name
    if st == bt_keyboard.PAIRING:
        if kbd.passkey is not None:
            return "Type the passkey on %s" % name
        return "Pairing with %s..." % name
    if st in (bt_keyboard.DISCOVERING, bt_keyboard.SUBSCRIBING):
        return "Setting up %s..." % name
    return "Waiting..."


def run_pairing_screen(msx_module, usb_host_mod, kbd,
                       timeout_ms=bt_keyboard.PAIRING_TIMEOUT_MS,
                       accept_known=False):
    # Full-screen pairing UI. Returns a one-line result message. ESC
    # cancels. accept_known=True (boot, bt_pair_on_boot=on): a remembered
    # keyboard reconnecting also closes the screen.
    import time
    canvas = MenuCanvas(msx_module)

    def frame(view):
        canvas.clear(C_BLACK)
        canvas.rect(0, 0, canvas.W, 12, C_YELLOW, fill=True)
        canvas.text("BLUETOOTH PAIRING", 2, 2, C_BLACK)
        canvas.text("1. Put the keyboard in", 2, 20, C_WHITE)
        canvas.text("   pairing mode (usually hold", 2, 30, C_WHITE)
        canvas.text("   its connect key ~3 s).", 2, 40, C_WHITE)
        canvas.text("2. If a code appears, type it", 2, 54, C_WHITE)
        canvas.text("   on the keyboard + Enter.", 2, 64, C_WHITE)
        if accept_known:
            canvas.text("Paired keyboard: press a key.", 2, 78, C_WHITE)
        if view is not None:
            status, pk, pin, left = view
            canvas.text(status[:31], 2, 96, C_CYAN)
            if pk is not None:
                canvas.text("Passkey: " + " ".join("%06d" % pk), 2, 114, C_GREEN)
            elif pin is not None:
                canvas.text("PIN: " + " ".join(pin), 2, 114, C_GREEN)
            canvas.text("Time left: %d s" % left, 2, 132, C_GRAY)
        canvas.hline(0, canvas.H - 11, canvas.W, C_GRAY)
        canvas.text("ESC:cancel", 2, canvas.H - 10, C_GRAY)
        canvas.flush()

    frame(None)
    _wait_key_release(usb_host_mod)
    kbd.start_pairing(timeout_ms, accept_known)
    t0 = time.ticks_ms()
    shown = None
    last_key = 0
    while kbd.pairing:
        left = max(0, (timeout_ms - time.ticks_diff(time.ticks_ms(), t0)) // 1000)
        view = (_status_line(kbd), kbd.passkey, kbd.pin, left)
        if view != shown:
            shown = view
            frame(view)
        key = _get_key(usb_host_mod)
        if key != last_key:
            last_key = key
            if key == HID_ESC:
                kbd.cancel_pairing()
                _wait_key_release(usb_host_mod)
                return "Pairing cancelled"
        time.sleep_ms(50)

    if kbd.last_paired:
        msg, color = "Paired: %s" % kbd.last_paired, C_GREEN
    elif kbd.message.startswith("Connected"):
        msg, color = kbd.message, C_GREEN   # a remembered keyboard came back
    else:
        msg, color = (kbd.message or "No keyboard was paired"), C_RED
    canvas.rect(0, 92, canvas.W, 50, C_BLACK, fill=True)
    canvas.text(msg[:31], 2, 96, color)
    canvas.flush()
    time.sleep_ms(2000)
    # Keys typed on the new keyboard (the passkey + Enter) must not leak
    # into whatever screen comes next.
    _wait_key_release(usb_host_mod)
    return msg
