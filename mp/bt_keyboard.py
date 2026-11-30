"""
BLE keyboard (HID over GATT) input for the MSX emulator. Pico 2 W only
(bldfrm_msx.sh's "pico2w" firmware). Ported 2026-11-29 from the sibling
PB-1000 emulator's mp/bt_keyboard.py; the only differences are where key
reports go and how boot_start() reads its settings (msx.ini).

Pairs with BLE keyboards (passkey or Just Works), remembers up to 4 of
them in /bt_keyboards.json on the Pico's flash, and reconnects to a
remembered keyboard automatically. Key reports go to
usb_host.inject_report(), which merges them with the USB keyboard's, so the
game, the menus and the GUI+key hotkeys all see them like a USB keyboard.

One keyboard is connected at a time. Outside pairing mode only remembered
keyboards are connected, never a nearby unknown one. In pairing mode only
keyboards advertising as discoverable (i.e. in their own pairing mode) are
connected, remembered or not; a remembered keyboard that is only trying
to reconnect cannot take the single connection while the user is pairing
(unless pairing was started with accept_known=True, as at boot).

Some keyboards (e.g. Logitech Pebble Keys 2 K380s) use a new address and
new keys every time they are paired again, so the old entry cannot be
recognised as the same keyboard. A newly paired keyboard therefore
replaces remembered entries with the same name.

Bluetooth Classic (BR/EDR) keyboards are handled the same way when the
firmware has src/modbt_classic.c built in (bt_classic.available()): they
are searched for in pairing mode alongside BLE ones, remembered in the
same file and list, and reconnect by themselves (they connect to us).

Use from msx_app.py:
    kbd = bt_keyboard.boot_start(cfg)   # None if not started
and from the emulator menu (msx_bt_menu.py): get(), start_on_demand(),
start_pairing(), cancel_pairing(), keyboards(), remove().

Requires firmware built with Bluetooth and pairing enabled
(MSX_ENABLE_BT=ON and MICROPY_PY_BLUETOOTH_ENABLE_PAIRING_BONDING=1),
which also provides the bt_sm helper module (src/modbt_sm.c). On other
firmware, importing this module raises ImportError.
"""
import bluetooth
import machine
import time
import json
import bt_sm
import bt_classic
from micropython import const

import usb_host

BOND_FILE = "/bt_keyboards.json"
MAX_KEYBOARDS = const(4)
PAIRING_TIMEOUT_MS = const(180000)

_IRQ_SCAN_RESULT = const(5)
_IRQ_SCAN_DONE = const(6)
_IRQ_PERIPHERAL_CONNECT = const(7)
_IRQ_PERIPHERAL_DISCONNECT = const(8)
_IRQ_GATTC_SERVICE_RESULT = const(9)
_IRQ_GATTC_SERVICE_DONE = const(10)
_IRQ_GATTC_CHARACTERISTIC_RESULT = const(11)
_IRQ_GATTC_CHARACTERISTIC_DONE = const(12)
_IRQ_GATTC_DESCRIPTOR_RESULT = const(13)
_IRQ_GATTC_DESCRIPTOR_DONE = const(14)
_IRQ_GATTC_WRITE_DONE = const(17)
_IRQ_GATTC_NOTIFY = const(18)
_IRQ_ENCRYPTION_UPDATE = const(28)

_ADV_IND = const(0)
_ADV_DIRECT_IND = const(1)

_IO_DISPLAY_ONLY = const(0)

_UUID_HID_SERVICE = bluetooth.UUID(0x1812)
_UUID_PROTOCOL_MODE = bluetooth.UUID(0x2A4E)
_UUID_BOOT_KBD_INPUT = bluetooth.UUID(0x2A22)
_UUID_REPORT = bluetooth.UUID(0x2A4D)
_UUID_CCCD = bluetooth.UUID(0x2902)

_FLAG_NOTIFY = const(0x10)

_APPEARANCE_HID = const(0x03C0)
_APPEARANCE_KEYBOARD = const(0x03C1)

_ERR_KEY_MISSING = const(0x06)   # HCI "PIN or Key Missing"

# Connection states
IDLE = const(0)
SCANNING = const(1)
CONNECTING = const(2)
PAIRING = const(3)
DISCOVERING = const(4)
SUBSCRIBING = const(5)
READY = const(6)

STATE_NAMES = ("idle", "searching", "connecting", "pairing", "setting up",
               "setting up", "connected")

# bt_classic.state()
_C_IDLE = const(0)
_C_SEARCHING = const(1)
_C_CONNECTING = const(2)
_C_CONNECTED = const(3)

_STEP_TIMEOUT_MS = const(20000)
# Pairing may wait for the user to type a passkey (the keyboard gives up
# after 30 s anyway).
_PAIR_STEP_TIMEOUT_MS = const(40000)
_RETRY_DELAY_MS = const(2000)


def _adv_fields(data):
    i = 0
    n = len(data)
    while i + 1 < n:
        ln = data[i]
        if ln == 0 or i + 1 + ln > n:
            return
        yield data[i + 1], data[i + 2:i + 1 + ln]
        i += 1 + ln


def _adv_info(data):
    """Return (is_hid, discoverable, name) for raw advertising data."""
    is_hid = False
    discoverable = False
    name = None
    for t, p in _adv_fields(data):
        if t == 0x01 and len(p) >= 1:  # flags: LE limited/general discoverable
            discoverable = bool(p[0] & 0x03)
        elif t in (0x02, 0x03):  # 16-bit service UUID lists
            for k in range(0, len(p) - 1, 2):
                if p[k] | (p[k + 1] << 8) == 0x1812:
                    is_hid = True
        elif t == 0x19 and len(p) >= 2:  # appearance
            if (p[0] | (p[1] << 8)) in (_APPEARANCE_HID, _APPEARANCE_KEYBOARD):
                is_hid = True
        elif t in (0x08, 0x09):  # local name
            try:
                name = bytes(p).decode()
            except Exception:
                pass
    return is_hid, discoverable, name


def fmt_addr(addr):
    return ":".join("%02X" % b for b in addr)


# ---- remembered keyboards (bond file) ---------------------------------

def _load_saved():
    """Return the remembered keyboards, most recently paired first:
    BLE      {"name", "bond": [10 fields, see _bond_to_json()]}
    Classic  {"name", "classic": [addr_hex, link_key_hex, key_type]}"""
    try:
        with open(BOND_FILE) as f:
            data = json.load(f)
        return [e for e in data if isinstance(e, dict) and (
            len(e.get("bond", ())) == 10 or len(e.get("classic", ())) == 3)]
    except (OSError, ValueError):
        return []


def _entry_addr(e):
    return bytes.fromhex(e["bond"][1] if "bond" in e else e["classic"][0])


def _drop_entry_keys(e):
    """Remove an entry's keys from BTstack (BLE device DB or Classic link keys)."""
    if "bond" in e:
        b = _bond_from_json(e["bond"])
        bt_sm.bond_remove(b[0], b[1])
    else:
        bt_classic.key_remove(_entry_addr(e))


def _write_saved(entries):
    import os
    tmp = BOND_FILE + ".tmp"
    try:
        with open(tmp, "w") as f:
            json.dump(entries, f)
        try:
            os.remove(BOND_FILE)
        except OSError:
            pass
        os.rename(tmp, BOND_FILE)
    except OSError as e:
        print("[BT] could not save keyboards:", e)


def _bond_to_json(b):
    # (addr_type, addr, irk, ediv, rand, ltk, key_size, auth, authz, sc)
    return [b[0], bytes(b[1]).hex(), bytes(b[2]).hex(), b[3], bytes(b[4]).hex(),
            bytes(b[5]).hex(), b[6], b[7], b[8], b[9]]


def _bond_from_json(j):
    return (j[0], bytes.fromhex(j[1]), bytes.fromhex(j[2]), j[3],
            bytes.fromhex(j[4]), bytes.fromhex(j[5]), j[6], j[7], j[8], j[9])


def has_saved_keyboards():
    return bool(_load_saved())


def _entry_label(e):
    return e.get("name") or ("Keyboard" if "bond" in e else "Classic keyboard")


def saved_keyboards():
    """Remembered keyboards without starting Bluetooth: [(name, addr_str)]."""
    return [(_entry_label(e), fmt_addr(_entry_addr(e))) for e in _load_saved()]


def remove_saved(index):
    """Forget a remembered keyboard (works whether or not BT is running)."""
    if _instance is not None:
        _instance.remove(index)
        return
    entries = _load_saved()
    if 0 <= index < len(entries):
        entries.pop(index)
        _write_saved(entries)


class BtKeyboard:
    def __init__(self, verbose=False, on_event=None):
        """on_event(text): called with short user-facing notices
        (connected / disconnected / paired), e.g. to show a toast."""
        self._ble = bluetooth.BLE()
        self._verbose = verbose
        self.on_event = on_event
        self._running = False
        self._timer = None
        self._retry_at = None
        self._restart_pending = False
        self._state = IDLE
        self._state_ms = time.ticks_ms()
        self._pairing_until = None    # ticks deadline while in pairing mode
        self._accept_known = False     # pairing mode also takes remembered ones
        self._saved = []               # see _load_saved()
        self._classic = False          # firmware has Classic support
        self._cstate = _C_IDLE         # last seen bt_classic.state()
        self._cpeer = None             # (addr, name) of the Classic connection
        self.pair_on_boot = False
        self.message = ""              # last user-facing status text
        self.last_paired = None        # name of the last newly paired keyboard
        self.reports = 0
        self._reset_conn()

    # ---- public -----------------------------------------------------

    def start(self):
        ble = self._ble
        ble.active(True)
        if not bt_sm.init():
            ble.active(False)
            raise RuntimeError("firmware has no BLE pairing support")
        # DisplayOnly: keyboards that want passkey entry get a passkey
        # for the user to type; others pair with Just Works.
        ble.config(bond=True, mitm=False, le_secure=True, io=_IO_DISPLAY_ONLY)
        ble.irq(self._irq)
        self._classic = bt_classic.available() and bt_classic.init()
        self._saved = _load_saved()
        for e in self._saved:
            try:
                if "bond" in e:
                    if bt_sm.bond_add(_bond_from_json(e["bond"])) < 0:
                        print("[BT] keyboard DB full")
                elif self._classic:
                    c = e["classic"]
                    bt_classic.key_add(bytes.fromhex(c[0]), bytes.fromhex(c[1]), c[2])
            except Exception as ex:
                print("[BT] bad saved keyboard entry:", ex)
        self._update_connectable()
        self._running = True
        self._timer = machine.Timer(-1)
        self._timer.init(period=500, mode=machine.Timer.PERIODIC, callback=self._tick)
        self._scan()

    def stop(self):
        self._running = False
        if self._timer is not None:
            self._timer.deinit()
            self._timer = None
        self._release_keys()
        if self._classic:
            bt_classic.pair(False)
            bt_classic.set_connectable(False)
            bt_classic.disconnect()
        try:
            if self._state == SCANNING:
                self._ble.gap_scan(None)
            elif self._state == CONNECTING:
                self._ble.gap_connect(None)
            elif self._conn is not None:
                self._ble.gap_disconnect(self._conn)
        except OSError:
            pass
        self._ble.irq(None)
        self._ble.active(False)
        self._set_state(IDLE)

    @property
    def state(self):
        return self._state

    @property
    def pairing(self):
        """True while in pairing mode (accepting new keyboards)."""
        return self._pairing_until is not None

    @property
    def classic_state(self):
        """bt_classic.state(): 0 idle, 1 searching, 2 connecting, 3 connected."""
        return bt_classic.state() if self._classic else _C_IDLE

    @property
    def passkey(self):
        """Passkey to type on the keyboard, or None."""
        if self.classic_state == _C_CONNECTING:
            pk = bt_classic.passkey()
            if pk >= 0:
                return pk
        if self._state != PAIRING:
            return None
        pk = bt_sm.passkey()
        return pk if pk >= 0 else None

    @property
    def pin(self):
        """PIN to type on a (pre-2.1) Classic keyboard, or None."""
        return bt_classic.pin() if self.classic_state == _C_CONNECTING else None

    @property
    def peer_name(self):
        """Name of the keyboard being connected or connected, or None."""
        if self.classic_state in (_C_CONNECTING, _C_CONNECTED):
            return self._classic_peer_name()
        return self._peer_name()

    @property
    def connected_name(self):
        if self.classic_state == _C_CONNECTED:
            return self._classic_peer_name()
        return self._peer_name() if self._state == READY else None

    def keyboards(self):
        """Remembered keyboards: list of (name, addr_str), most recent first."""
        return [(_entry_label(e), fmt_addr(_entry_addr(e))) for e in self._saved]

    def start_pairing(self, timeout_ms=PAIRING_TIMEOUT_MS, accept_known=False):
        """Accept a new keyboard for timeout_ms. The single connection is
        needed for that, so a connected keyboard is disconnected; it
        reconnects by itself after pairing mode ends.
        accept_known=True: a remembered keyboard reconnecting also ends
        pairing mode (used at boot, where any working keyboard will do)."""
        self.last_paired = None
        self._accept_known = accept_known
        self._pairing_until = time.ticks_add(time.ticks_ms(), timeout_ms)
        self.message = "Put the keyboard in pairing mode"
        if self._classic:
            if self.classic_state == _C_CONNECTED:
                bt_classic.disconnect()
            bt_classic.pair(True)
        if self._state == IDLE:
            self._retry_at = None
            self._scan()
        elif self._state == SCANNING:
            self._restart_scan()
        else:
            self._retry("pairing a new keyboard")

    def cancel_pairing(self):
        if self._pairing_until is None:
            return
        self._pairing_until = None
        self.message = ""
        if self._classic:
            bt_classic.pair(False)
        if self._state in (CONNECTING, PAIRING) and not self._peer_saved():
            self._retry("pairing cancelled")
        elif self._state == SCANNING:
            self._restart_scan()

    def remove(self, index):
        """Forget remembered keyboard number index (see keyboards())."""
        if not (0 <= index < len(self._saved)):
            return
        e = self._saved.pop(index)
        addr = _entry_addr(e)
        _write_saved(self._saved)
        _drop_entry_keys(e)
        self._update_connectable()
        if "bond" in e:
            if self._peer is not None and self._peer[1] == addr:
                self._retry("keyboard removed")
        elif self._cpeer is not None and self._cpeer[0] == addr:
            bt_classic.disconnect()

    # ---- internals --------------------------------------------------

    def _log(self, *args):
        if self._verbose:
            print("[BT]", *args)

    def _notify(self, text):
        print("[BT]", text)
        self.message = text
        if self.on_event is not None:
            try:
                self.on_event(text)
            except Exception:
                pass

    def _set_state(self, st):
        self._state = st
        self._state_ms = time.ticks_ms()
        self._log("state:", STATE_NAMES[st])

    def _reset_conn(self):
        self._conn = None
        self._peer = None             # (addr_type, addr bytes)
        self._adv_name = None
        self._svc_range = None
        self._chars = []
        self._cccds = []
        self._input_handles = set()
        self._subscribe_queue = []
        self._protocol_handle = None

    def _release_keys(self):
        usb_host.inject_report(bytes(8))

    def _saved_index(self, addr):
        for i, e in enumerate(self._saved):
            if _entry_addr(e) == addr:
                return i
        return -1

    def _update_connectable(self):
        """Classic keyboards reconnect by connecting to us: accept
        connections (page scan) while one is remembered."""
        if self._classic:
            bt_classic.set_connectable(any("classic" in e for e in self._saved))

    def _classic_busy(self):
        return self._classic and bt_classic.state() in (_C_CONNECTING, _C_CONNECTED)

    def _classic_peer_name(self):
        p = bt_classic.peer()
        if p is None:
            p = self._cpeer
        if p is None:
            return None
        addr, name = bytes(p[0]), p[1]
        i = self._saved_index(addr)
        if not name and i >= 0:
            name = self._saved[i].get("name")
        return name or fmt_addr(addr)

    def _remember(self, addr, name, entry, key_field):
        """Put entry (new keys for addr) first in the list and save.
        Returns True if anything changed."""
        i = self._saved_index(addr)
        if i >= 0 and self._saved[i].get(key_field) == entry[key_field]:
            if name and not self._saved[i].get("name"):
                self._saved[i]["name"] = name   # name learned only now
                _write_saved(self._saved)
            return False
        if not name and i >= 0:
            name = self._saved[i].get("name")
        entry["name"] = name
        if i >= 0:
            self._saved.pop(i)
        elif name:
            # Same name, other address: most likely this keyboard, paired
            # again (see the module docstring).
            for e in [e for e in self._saved if e.get("name") == name]:
                self._saved.remove(e)
                _drop_entry_keys(e)
        self._saved.insert(0, entry)
        while len(self._saved) > MAX_KEYBOARDS:
            _drop_entry_keys(self._saved.pop())
        _write_saved(self._saved)
        self._update_connectable()
        return True

    def _end_pairing_with(self, name, changed):
        self._pairing_until = None
        if self._classic:
            bt_classic.pair(False)
        if changed:
            self.last_paired = name
            self._notify("Paired: %s" % name)
        else:
            # A remembered keyboard came back (accept_known pairing).
            self.message = "Connected: %s" % name

    def _poll_classic(self):
        """Follow the Classic connection (driven from _tick)."""
        st = bt_classic.state()
        prev = self._cstate
        self._cstate = st
        if st == _C_CONNECTED and prev != _C_CONNECTED:
            p = bt_classic.peer()
            if p is None:
                return
            addr, name = bytes(p[0]), p[1]
            self._cpeer = (addr, name)
            key = None
            for k in bt_classic.keys():
                if bytes(k[0]) == addr:
                    key = k
                    break
            changed = False
            if key is not None:
                changed = self._remember(addr, name, {"classic": [
                    addr.hex(), bytes(key[1]).hex(), key[2]]}, "classic")
            label = self._classic_peer_name()
            if self._pairing_until is not None and (changed or self._accept_known):
                self._end_pairing_with(label, changed)
            # The single connection is taken: stop looking for BLE ones.
            if self._state == SCANNING:
                self._ble.gap_scan(None)
                self._set_state(IDLE)
            self._notify("Connected: %s" % label)
        elif st == _C_CONNECTED and self._cpeer is not None and not self._cpeer[1]:
            # The name arrives after the connection (remote name request).
            p = bt_classic.peer()
            if p is not None and p[1]:
                self._cpeer = (self._cpeer[0], p[1])
                i = self._saved_index(self._cpeer[0])
                if i >= 0 and not self._saved[i].get("name"):
                    self._saved[i]["name"] = p[1]
                    _write_saved(self._saved)
        elif prev == _C_CONNECTED and st != _C_CONNECTED:
            name = self._classic_peer_name()
            self._cpeer = None
            self._notify("Disconnected: %s" % name)
            if self._state == IDLE and self._retry_at is None:
                self._retry_at = time.ticks_add(time.ticks_ms(), _RETRY_DELAY_MS)

    def _peer_saved(self):
        return self._peer is not None and self._saved_index(self._peer[1]) >= 0

    def _peer_name(self):
        if self._peer is None:
            return None
        i = self._saved_index(self._peer[1])
        if i >= 0 and self._saved[i].get("name"):
            return self._saved[i]["name"]
        return self._adv_name or fmt_addr(self._peer[1])

    def _scan(self):
        if not self._running:
            return
        self._reset_conn()
        if self._classic_busy():
            # A Classic keyboard has (or is getting) the single connection.
            self._set_state(IDLE)
            self._retry_at = time.ticks_add(time.ticks_ms(), _RETRY_DELAY_MS)
            return
        if not self._saved and self._pairing_until is None:
            self._set_state(IDLE)    # nothing to look for
            return
        self._set_state(SCANNING)
        if self._pairing_until is not None:
            # Active scan, full duty: find new keyboards and their names.
            self._ble.gap_scan(0, 30000, 30000, True)
        else:
            # Remembered keyboards only: passive, half duty.
            self._ble.gap_scan(0, 60000, 30000, False)

    def _restart_scan(self):
        # Scan parameters depend on pairing mode; rescan on SCAN_DONE.
        self._restart_pending = True
        self._ble.gap_scan(None)

    def _retry(self, why):
        self._log("retry:", why)
        self._release_keys()
        if self._conn is not None:
            try:
                self._ble.gap_disconnect(self._conn)
                return  # _IRQ_PERIPHERAL_DISCONNECT schedules the rescan
            except OSError:
                pass
        if self._state == CONNECTING:
            try:
                self._ble.gap_connect(None)
            except OSError:
                pass
        self._reset_conn()
        self._set_state(IDLE)
        self._retry_at = time.ticks_add(time.ticks_ms(), _RETRY_DELAY_MS)

    def _tick(self, _t):
        if not self._running:
            return
        if self._classic:
            self._poll_classic()
        now = time.ticks_ms()
        if self._pairing_until is not None and time.ticks_diff(now, self._pairing_until) >= 0:
            self._pairing_until = None
            self.message = "No keyboard was paired"
            if self._classic:
                bt_classic.pair(False)
            if self._state in (CONNECTING, PAIRING) and not self._peer_saved():
                self._retry("pairing time over")
            elif self._state == SCANNING:
                self._restart_scan()
        if self._retry_at is not None and time.ticks_diff(now, self._retry_at) >= 0:
            self._retry_at = None
            self._scan()
            return
        if self._state in (IDLE, SCANNING, READY):
            return
        limit = _PAIR_STEP_TIMEOUT_MS if self._state == PAIRING else _STEP_TIMEOUT_MS
        if time.ticks_diff(now, self._state_ms) > limit:
            self._retry("timeout in " + STATE_NAMES[self._state])

    def _forget_peer_bond(self):
        """The keyboard no longer has our keys: forget it on our side too."""
        name = self._peer_name()
        i = self._saved_index(self._peer[1])
        if i >= 0:
            self._saved.pop(i)
            _write_saved(self._saved)
        bt_sm.bond_remove(self._peer[0], self._peer[1])
        self._notify("%s needs pairing again" % name)

    def _save_bond(self):
        """Store the bond BTstack holds for the connected keyboard, if it
        is new or changed (a reconnect with the same keys writes nothing)."""
        if self._peer is None:
            return
        addr = self._peer[1]
        bond = None
        for b in bt_sm.bonds():
            if bytes(b[1]) == addr:
                bond = _bond_to_json(b)
                break
        if bond is None:
            return
        changed = self._remember(addr, self._adv_name, {"bond": bond}, "bond")
        if self._pairing_until is not None:
            self._end_pairing_with(self._peer_name(), changed)

    def _irq(self, event, data):
        if event == _IRQ_GATTC_NOTIFY:
            conn, handle, payload = data
            if handle in self._input_handles and len(payload) >= 8:
                self.reports += 1
                usb_host.inject_report(payload)
            return

        if event == _IRQ_SCAN_RESULT:
            if self._state != SCANNING or self._classic_busy():
                return
            addr_type, addr, adv_type, rssi, adv_data = data
            if adv_type not in (_ADV_IND, _ADV_DIRECT_IND):
                return
            addr = bytes(addr)
            known = self._saved_index(addr) >= 0
            if self._pairing_until is not None and not (known and self._accept_known):
                if adv_type != _ADV_IND:
                    return
                is_hid, discoverable, name = _adv_info(adv_data)
                if not (is_hid and discoverable):
                    return
                if name:
                    self._adv_name = name
            elif not known:
                return
            self._log("found", fmt_addr(addr), "rssi", rssi)
            self._peer = (addr_type, addr)
            self._set_state(CONNECTING)
            self._ble.gap_scan(None)  # connect after _IRQ_SCAN_DONE
            return

        if event == _IRQ_SCAN_DONE:
            if self._state == CONNECTING and self._peer is not None:
                self._ble.gap_connect(self._peer[0], self._peer[1])
            elif self._restart_pending:
                self._restart_pending = False
                if self._state == SCANNING:
                    self._scan()
            return

        if event == _IRQ_PERIPHERAL_CONNECT:
            conn, addr_type, addr = data
            if self._state != CONNECTING:
                return   # not ours (e.g. a Classic connection)
            self._conn = conn
            self._set_state(PAIRING)
            # Remembered keyboard: BTstack re-encrypts with the stored key.
            # New keyboard: pairing (passkey shown via self.passkey).
            self._ble.gap_pair(conn)
            return

        if event == _IRQ_PERIPHERAL_DISCONNECT:
            conn, addr_type, addr = data
            if self._conn is None or conn != self._conn:
                return   # not ours (e.g. a Classic connection)
            was_ready = self._state == READY
            name = self._peer_name()
            if (self._state == PAIRING and self._peer_saved()
                    and bt_sm.status()[4] == _ERR_KEY_MISSING):
                self._forget_peer_bond()
            self._release_keys()
            self._reset_conn()
            self._set_state(IDLE)
            if was_ready:
                self._notify("Disconnected: %s" % name)
            if self._running:
                self._retry_at = time.ticks_add(time.ticks_ms(), _RETRY_DELAY_MS)
            return

        if event == _IRQ_ENCRYPTION_UPDATE:
            conn, encrypted, authenticated, bonded, key_size = data
            self._log("encryption", encrypted, "bonded", bonded)
            if encrypted and bonded:
                self._save_bond()
            if self._state != PAIRING:
                return
            if encrypted:
                self._set_state(DISCOVERING)
                self._ble.gattc_discover_services(conn, _UUID_HID_SERVICE)
            else:
                if self._peer_saved() and bt_sm.status()[4] == _ERR_KEY_MISSING:
                    self._forget_peer_bond()
                self._retry("encryption failed")
            return

        if event == _IRQ_GATTC_SERVICE_RESULT:
            conn, start, end, uuid = data
            if uuid == _UUID_HID_SERVICE and self._svc_range is None:
                self._svc_range = (start, end)
            return

        if event == _IRQ_GATTC_SERVICE_DONE:
            if self._state != DISCOVERING:
                return
            if self._svc_range is None:
                self._retry("no HID service")
                return
            self._ble.gattc_discover_characteristics(self._conn, *self._svc_range)
            return

        if event == _IRQ_GATTC_CHARACTERISTIC_RESULT:
            conn, def_handle, value_handle, properties, uuid = data
            self._chars.append((value_handle, properties, bluetooth.UUID(uuid)))
            return

        if event == _IRQ_GATTC_CHARACTERISTIC_DONE:
            if self._state != DISCOVERING:
                return
            self._ble.gattc_discover_descriptors(self._conn, *self._svc_range)
            return

        if event == _IRQ_GATTC_DESCRIPTOR_RESULT:
            conn, dsc_handle, uuid = data
            if bluetooth.UUID(uuid) == _UUID_CCCD:
                self._cccds.append(dsc_handle)
            return

        if event == _IRQ_GATTC_DESCRIPTOR_DONE:
            if self._state == DISCOVERING:
                self._plan_subscriptions()
            return

        if event == _IRQ_GATTC_WRITE_DONE:
            if self._state != SUBSCRIBING:
                return
            conn, handle, status = data
            if status != 0:
                self._log("CCCD write failed", handle, status)
            self._next_subscription()
            return

    def _cccd_for(self, value_handle):
        """CCCD of a characteristic: the first 0x2902 after its value
        handle and before the next characteristic's value handle."""
        later = [h for h, _, _ in self._chars if h > value_handle]
        limit = min(later) if later else self._svc_range[1] + 1
        for d in self._cccds:
            if value_handle < d < limit:
                return d
        return None

    def _plan_subscriptions(self):
        boot_input = None
        reports = []
        for h, props, uuid in self._chars:
            if uuid == _UUID_PROTOCOL_MODE:
                self._protocol_handle = h
            elif uuid == _UUID_BOOT_KBD_INPUT:
                boot_input = h
            elif uuid == _UUID_REPORT and props & _FLAG_NOTIFY:
                reports.append(h)

        if boot_input is not None and self._protocol_handle is not None:
            # Boot protocol: plain 8-byte reports. 0 = boot (write without
            # response, no completion event).
            self._ble.gattc_write(self._conn, self._protocol_handle, b"\x00", 0)
            inputs = [boot_input]
        else:
            inputs = reports   # report protocol: 8-byte reports only

        # Subscribe to every input the keyboard offers, not only the ones
        # used for keys: some keyboards (seen on a Logitech Pebble Keys 2
        # K380s) stop sending key reports after a special key unless their
        # other input reports are subscribed too. Only `inputs` are fed to
        # the emulator.
        self._subscribe_queue = []
        for h in ([boot_input] if boot_input is not None else []) + reports:
            c = self._cccd_for(h)
            if c is None:
                continue
            if h in inputs:
                self._input_handles.add(h)
            self._subscribe_queue.append(c)
        if not self._input_handles:
            self._retry("no keyboard input characteristic")
            return
        self._set_state(SUBSCRIBING)
        self._next_subscription()

    def _next_subscription(self):
        if not self._subscribe_queue:
            self._set_state(READY)
            self._save_bond()   # no-op unless a bond is still unsaved
            self._notify("Connected: %s" % self._peer_name())
            return
        c = self._subscribe_queue.pop(0)
        # 0x0001 = enable notifications; write with response
        self._ble.gattc_write(self._conn, c, b"\x01\x00", 1)


# ---- module-level instance ---------------------------------------------

_instance = None


def get():
    """The running BtKeyboard, or None."""
    return _instance


def start_on_demand(on_event=None):
    """Start Bluetooth now (e.g. from the menu) if it is not running."""
    global _instance
    if _instance is None:
        kbd = BtKeyboard(on_event=on_event)
        kbd.start()
        _instance = kbd
    elif on_event is not None:
        _instance.on_event = on_event
    return _instance


def _cfg_on(cfg, key, default):
    return cfg.get(key, default).strip().lower() in ("on", "1", "true", "yes")


def boot_start(cfg):
    """Called once at boot with msx.ini's settings (a flat dict). Starts
    Bluetooth when bluetooth= is on (default) and either a keyboard is
    remembered or bt_pair_on_boot= is on. Returns the BtKeyboard (with
    .pair_on_boot set) or None. msx_app.py opens the pairing screen before
    the ROM selector when pair_on_boot is set and no remembered keyboard
    has connected by then."""
    if not _cfg_on(cfg, "bluetooth", "on"):
        return None
    saved = has_saved_keyboards()
    pair = _cfg_on(cfg, "bt_pair_on_boot", "off")
    if not saved and not pair:
        return None
    kbd = start_on_demand()
    kbd.pair_on_boot = pair
    return kbd
