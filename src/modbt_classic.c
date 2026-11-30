/*
 * bt_classic -- Bluetooth Classic (BR/EDR) HID keyboard host for
 * mp/bt_keyboard.py (ported 2026-11-29 from the sibling PB-1000 emulator;
 * key reports go to usb_host_core_inject_report() instead of PB-1000's
 * keymap), on top of the BTstack instance MicroPython's
 * bluetooth module starts (MicroPython's own API is BLE only).
 *
 * Pairing: an inquiry looks for devices whose Class of Device says
 * "keyboard"; the first one found is connected with hid_host_connect().
 * Report protocol is requested (falling back to boot protocol), so the
 * keyboard's HID descriptor is read over SDP and every input report is
 * decoded with it into the 8-byte boot layout: some keyboards ignore
 * SET_PROTOCOL(boot) and keep sending report-protocol data with a report
 * ID, which read as boot reports would look like a held Ctrl key. Secure Simple Pairing shows a passkey (we are
 * DisplayOnly), legacy pairing gets a random 4-digit PIN; either is
 * typed on the keyboard. Reconnect: a paired keyboard connects to us
 * (page scan is on while set_connectable(True)); only keyboards with a
 * stored link key are accepted.
 *
 * Link keys live in a small DB here (4 entries, like the BLE side);
 * Python saves/restores them with keys()/key_add()/key_remove().
 *
 * Python API (all no-ops / empty on firmware without BTstack Classic):
 *   bt_classic.available() -> bool
 *   bt_classic.init()                 after BLE().active(True)
 *   bt_classic.pair(on)               search for and pair a new keyboard
 *   bt_classic.set_connectable(on)    accept reconnects from paired ones
 *   bt_classic.disconnect()
 *   bt_classic.state() -> int         0 idle, 1 searching, 2 connecting,
 *                                     3 connected
 *   bt_classic.peer() -> (addr bytes, name str or None) or None
 *   bt_classic.passkey() -> int       SSP passkey to type, or -1
 *   bt_classic.pin() -> str or None   legacy PIN to type
 *   bt_classic.status() -> (pairing_status, last_connect_status,
 *                           disconnects, reports)
 *   bt_classic.keys() -> [(addr bytes, key bytes(16), type)]
 *   bt_classic.key_add(addr, key, type)
 *   bt_classic.key_remove(addr) -> bool
 *   bt_classic.handle() -> int        HCI handle of the connection, or -1
 *   bt_classic.last_report() -> (raw report bytes (up to 16), descriptor length)
 *
 * Built on every board; without BTstack Classic support it is a stub.
 */
#include <string.h>

#include "py/runtime.h"
#include "py/mphal.h"

#if MICROPY_BLUETOOTH_BTSTACK && defined(ENABLE_CLASSIC)
#include "lib/btstack/src/btstack.h"
#define BT_CLASSIC_AVAILABLE 1
#else
#define BT_CLASSIC_AVAILABLE 0
#endif

enum {
  BTC_IDLE = 0,
  BTC_SEARCHING = 1,
  BTC_CONNECTING = 2,
  BTC_CONNECTED = 3,
};

#if BT_CLASSIC_AVAILABLE

/* From usb_host_core.c: 8-byte boot keyboard report, merged with the USB
 * keyboard's into what usb_host.get_hid_report() returns. */
#include "usb_host_core.h"

#define BTC_MAX_KEYS 4
#define BTC_NAME_LEN 32
#define BTC_INQUIRY_UNITS 4          /* x 1.28 s per inquiry round */

/* Class of Device: major class Peripheral (0x05), keyboard bit 0x40. */
#define BTC_COD_MAJOR(cod) (((cod) >> 8) & 0x1f)
#define BTC_COD_IS_KEYBOARD(cod) (BTC_COD_MAJOR(cod) == 0x05 && ((cod) & 0x40))

typedef struct {
  bool used;
  bd_addr_t addr;
  link_key_t key;
  link_key_type_t type;
} btc_key_t;

static btc_key_t btc_keys[BTC_MAX_KEYS];

static bool btc_ready;
static bool btc_pairing;
static int btc_state = BTC_IDLE;
static uint16_t btc_hid_cid;
static hci_con_handle_t btc_handle = HCI_CON_HANDLE_INVALID;
static bd_addr_t btc_peer;
static bool btc_has_peer;
static char btc_peer_name[BTC_NAME_LEN + 1];
static int32_t btc_passkey = -1;
static char btc_pin[5];
static int32_t btc_pairing_status = -1;
static int32_t btc_connect_status = -1;
static uint32_t btc_disconnects;
static uint32_t btc_reports;
static uint8_t btc_hid_descriptor_storage[512];
static uint8_t btc_last_report[16];
static uint8_t btc_last_report_len;
static btstack_packet_callback_registration_t btc_hci_cb;

/* ---- link key DB (btstack_link_key_db_t) ---- */

static btc_key_t *btc_find(const bd_addr_t addr) {
  for (int i = 0; i < BTC_MAX_KEYS; i++) {
    if (btc_keys[i].used && bd_addr_cmp(btc_keys[i].addr, addr) == 0) {
      return &btc_keys[i];
    }
  }
  return NULL;
}

static void btc_db_open(void) {}
static void btc_db_set_local_bd_addr(bd_addr_t addr) { (void)addr; }
static void btc_db_close(void) {}

static int btc_db_get(bd_addr_t addr, link_key_t key, link_key_type_t *type) {
  btc_key_t *k = btc_find(addr);
  if (k == NULL) {
    return 0;
  }
  memcpy(key, k->key, sizeof(link_key_t));
  *type = k->type;
  return 1;
}

static void btc_db_put(bd_addr_t addr, link_key_t key, link_key_type_t type) {
  btc_key_t *k = btc_find(addr);
  if (k == NULL) {
    for (int i = 0; i < BTC_MAX_KEYS; i++) {
      if (!btc_keys[i].used) {
        k = &btc_keys[i];
        break;
      }
    }
  }
  if (k == NULL) {
    k = &btc_keys[0];   /* full: Python keeps the list trimmed anyway */
  }
  k->used = true;
  bd_addr_copy(k->addr, addr);
  memcpy(k->key, key, sizeof(link_key_t));
  k->type = type;
}

static void btc_db_delete(bd_addr_t addr) {
  btc_key_t *k = btc_find(addr);
  if (k != NULL) {
    k->used = false;
  }
}

static int btc_db_iter_init(btstack_link_key_iterator_t *it) {
  it->context = (void *)0;
  return 1;
}

static int btc_db_iter_next(btstack_link_key_iterator_t *it, bd_addr_t addr,
                            link_key_t key, link_key_type_t *type) {
  uintptr_t i = (uintptr_t)it->context;
  while (i < BTC_MAX_KEYS && !btc_keys[i].used) {
    i++;
  }
  if (i >= BTC_MAX_KEYS) {
    return 0;
  }
  bd_addr_copy(addr, btc_keys[i].addr);
  memcpy(key, btc_keys[i].key, sizeof(link_key_t));
  *type = btc_keys[i].type;
  it->context = (void *)(i + 1);
  return 1;
}

static void btc_db_iter_done(btstack_link_key_iterator_t *it) { (void)it; }

static const btstack_link_key_db_t btc_link_key_db = {
  btc_db_open,
  btc_db_set_local_bd_addr,
  btc_db_close,
  btc_db_get,
  btc_db_put,
  btc_db_delete,
  btc_db_iter_init,
  btc_db_iter_next,
  btc_db_iter_done,
};

/* ---- connection handling ---- */

static void btc_start_inquiry(void) {
  if (btc_pairing && btc_state == BTC_IDLE) {
    if (gap_inquiry_start(BTC_INQUIRY_UNITS) == 0) {
      btc_state = BTC_SEARCHING;
    }
  }
}

static void btc_release_keys(void) {
  static const uint8_t zero[8] = {0};
  usb_host_core_inject_report(zero);
}

static void btc_set_idle(void) {
  btc_state = BTC_IDLE;
  btc_hid_cid = 0;
  btc_handle = HCI_CON_HANDLE_INVALID;
  btc_passkey = -1;
  btc_pin[0] = 0;
  btc_start_inquiry();
}

/* Decode an input report with the keyboard's HID descriptor into the
 * boot layout (modifier, 0, up to 6 keys). Returns false if the report
 * has no keyboard fields (e.g. a consumer-control report). */
static bool btc_decode_report(const uint8_t *report, uint16_t len, uint8_t out[8]) {
  const uint8_t *desc = hid_descriptor_storage_get_descriptor_data(btc_hid_cid);
  uint16_t desc_len = hid_descriptor_storage_get_descriptor_len(btc_hid_cid);
  if (desc == NULL || desc_len == 0) {
    return false;
  }
  btstack_hid_parser_t parser;
  btstack_hid_parser_init(&parser, desc, desc_len, HID_REPORT_TYPE_INPUT, report, len);
  bool keyboard = false;
  int n = 2;
  memset(out, 0, 8);
  while (btstack_hid_parser_has_more(&parser)) {
    uint16_t usage_page, usage;
    int32_t value;
    btstack_hid_parser_get_field(&parser, &usage_page, &usage, &value);
    if (usage_page != 0x07) {
      continue;
    }
    keyboard = true;
    if (value == 0) {
      continue;
    }
    if (usage >= 0xE0 && usage <= 0xE7) {
      out[0] |= 1 << (usage - 0xE0);
    } else if (usage >= 0x04 && usage < 0xE0 && n < 8) {
      out[n++] = (uint8_t)usage;
    }
  }
  return keyboard;
}

static void btc_handle_report(const uint8_t *report, uint16_t len) {
  /* Interrupt-channel input report: 0xA1, then the report */
  if (len < 1 || report[0] != 0xA1) {
    return;
  }
  report++;
  len--;
  btc_last_report_len = len < sizeof(btc_last_report) ? len : sizeof(btc_last_report);
  memcpy(btc_last_report, report, btc_last_report_len);
  uint8_t boot[8];
  if (btc_decode_report(report, len, boot)) {
    btc_reports++;
    usb_host_core_inject_report(boot);
  } else if (hid_descriptor_storage_get_descriptor_len(btc_hid_cid) == 0 && len == 8) {
    /* No descriptor (boot protocol fallback): plain boot report. */
    btc_reports++;
    usb_host_core_inject_report(report);
  }
}

static void btc_hid_event(const uint8_t *packet) {
  bd_addr_t addr;
  uint8_t status;
  switch (hci_event_hid_meta_get_subevent_code(packet)) {
    case HID_SUBEVENT_INCOMING_CONNECTION:
      hid_subevent_incoming_connection_get_address(packet, addr);
      if (btc_state == BTC_IDLE || btc_state == BTC_SEARCHING) {
        if (btc_find(addr) != NULL) {
          if (btc_state == BTC_SEARCHING) {
            gap_inquiry_stop();
          }
          btc_state = BTC_CONNECTING;
          bd_addr_copy(btc_peer, addr);
          btc_has_peer = true;
          btc_peer_name[0] = 0;
          hid_host_accept_connection(hid_subevent_incoming_connection_get_hid_cid(packet),
                                     HID_PROTOCOL_MODE_REPORT_WITH_FALLBACK_TO_BOOT);
          break;
        }
      }
      hid_host_decline_connection(hid_subevent_incoming_connection_get_hid_cid(packet));
      break;
    case HID_SUBEVENT_CONNECTION_OPENED:
      status = hid_subevent_connection_opened_get_status(packet);
      btc_connect_status = status;
      if (status != ERROR_CODE_SUCCESS) {
        btc_set_idle();
        break;
      }
      btc_hid_cid = hid_subevent_connection_opened_get_hid_cid(packet);
      btc_handle = hid_subevent_connection_opened_get_con_handle(packet);
      btc_state = BTC_CONNECTED;
      if (btc_peer_name[0] == 0) {
        /* No name from the inquiry (or a reconnect): ask the keyboard. */
        gap_remote_name_request(btc_peer, 0x01, 0);
      }
      btc_passkey = -1;
      btc_pin[0] = 0;
      btc_pairing = false;
      break;
    case HID_SUBEVENT_CONNECTION_CLOSED:
      btc_disconnects++;
      btc_release_keys();
      btc_set_idle();
      break;
    case HID_SUBEVENT_REPORT:
      btc_handle_report(hid_subevent_report_get_report(packet),
                        hid_subevent_report_get_report_len(packet));
      break;
    default:
      break;
  }
}

static void btc_packet_handler(uint8_t packet_type, uint16_t channel,
                               uint8_t *packet, uint16_t size) {
  (void)channel;
  (void)size;
  if (packet_type != HCI_EVENT_PACKET) {
    return;
  }
  bd_addr_t addr;
  switch (hci_event_packet_get_type(packet)) {
    case GAP_EVENT_INQUIRY_RESULT: {
      if (btc_state != BTC_SEARCHING || !btc_pairing) {
        break;
      }
      uint32_t cod = gap_event_inquiry_result_get_class_of_device(packet);
      if (!BTC_COD_IS_KEYBOARD(cod)) {
        break;
      }
      gap_event_inquiry_result_get_bd_addr(packet, addr);
      bd_addr_copy(btc_peer, addr);
      btc_has_peer = true;
      btc_peer_name[0] = 0;
      if (gap_event_inquiry_result_get_name_available(packet)) {
        int n = gap_event_inquiry_result_get_name_len(packet);
        if (n > BTC_NAME_LEN) {
          n = BTC_NAME_LEN;
        }
        memcpy(btc_peer_name, gap_event_inquiry_result_get_name(packet), n);
        btc_peer_name[n] = 0;
      }
      /* Forget any old key for it, so it pairs afresh. */
      gap_drop_link_key_for_bd_addr(addr);
      gap_inquiry_stop();
      btc_state = BTC_CONNECTING;
      if (hid_host_connect(addr, HID_PROTOCOL_MODE_REPORT_WITH_FALLBACK_TO_BOOT,
                           &btc_hid_cid) != ERROR_CODE_SUCCESS) {
        btc_set_idle();
      }
      break;
    }
    case GAP_EVENT_INQUIRY_COMPLETE:
      if (btc_state == BTC_SEARCHING) {
        btc_state = BTC_IDLE;
        btc_start_inquiry();   /* keep searching while in pairing mode */
      }
      break;
    case HCI_EVENT_USER_PASSKEY_NOTIFICATION:
      btc_passkey = (int32_t)hci_event_user_passkey_notification_get_numeric_value(packet);
      break;
    case HCI_EVENT_PIN_CODE_REQUEST: {
      hci_event_pin_code_request_get_bd_addr(packet, addr);
      uint32_t v = 1000 + (mp_hal_ticks_us() % 9000);
      for (int i = 3; i >= 0; i--) {
        btc_pin[i] = '0' + (v % 10);
        v /= 10;
      }
      btc_pin[4] = 0;
      gap_pin_code_response(addr, btc_pin);
      break;
    }
    case HCI_EVENT_REMOTE_NAME_REQUEST_COMPLETE:
      hci_event_remote_name_request_complete_get_bd_addr(packet, addr);
      if (hci_event_remote_name_request_complete_get_status(packet) == ERROR_CODE_SUCCESS &&
          btc_has_peer && bd_addr_cmp(addr, btc_peer) == 0) {
        const char *name = hci_event_remote_name_request_complete_get_remote_name(packet);
        size_t n = strlen(name);
        if (n > BTC_NAME_LEN) {
          n = BTC_NAME_LEN;
        }
        memcpy(btc_peer_name, name, n);
        btc_peer_name[n] = 0;
      }
      break;
    case GAP_EVENT_PAIRING_COMPLETE:
      btc_pairing_status = gap_event_pairing_complete_get_status(packet);
      btc_passkey = -1;
      break;
    case HCI_EVENT_HID_META:
      btc_hid_event(packet);
      break;
    default:
      break;
  }
}

#endif /* BT_CLASSIC_AVAILABLE */

/* ---- Python API ---- */

static mp_obj_t btc_available(void) {
  return mp_obj_new_bool(BT_CLASSIC_AVAILABLE);
}
static MP_DEFINE_CONST_FUN_OBJ_0(btc_available_obj, btc_available);

static mp_obj_t btc_init(void) {
#if BT_CLASSIC_AVAILABLE
  /* BLE().active(True) re-initialises BTstack, so set everything up
   * again each time. */
  hci_set_link_key_db(&btc_link_key_db);
  gap_set_local_name("MSX-Pico");
  gap_set_class_of_device(0x000104);   /* Computer / Desktop */
  gap_ssp_set_io_capability(SSP_IO_CAPABILITY_DISPLAY_ONLY);
  gap_ssp_set_authentication_requirement(SSP_IO_AUTHREQ_MITM_PROTECTION_NOT_REQUIRED_GENERAL_BONDING);
  gap_ssp_set_auto_accept(1);
  gap_set_default_link_policy_settings(LM_LINK_POLICY_ENABLE_SNIFF_MODE |
                                       LM_LINK_POLICY_ENABLE_ROLE_SWITCH);
  hci_set_master_slave_policy(HCI_ROLE_MASTER);
  gap_discoverable_control(0);
  gap_connectable_control(0);
  hid_host_init(btc_hid_descriptor_storage, sizeof(btc_hid_descriptor_storage));
  hid_host_register_packet_handler(&btc_packet_handler);
  hci_remove_event_handler(&btc_hci_cb);
  btc_hci_cb.callback = &btc_packet_handler;
  hci_add_event_handler(&btc_hci_cb);
  btc_pairing = false;
  btc_has_peer = false;
  btc_state = BTC_IDLE;
  btc_passkey = -1;
  btc_pin[0] = 0;
  btc_ready = true;
  return mp_const_true;
#else
  return mp_const_false;
#endif
}
static MP_DEFINE_CONST_FUN_OBJ_0(btc_init_obj, btc_init);

static mp_obj_t btc_pair(mp_obj_t on_obj) {
#if BT_CLASSIC_AVAILABLE
  if (!btc_ready) {
    return mp_const_none;
  }
  bool on = mp_obj_is_true(on_obj);
  btc_pairing = on;
  if (on) {
    btc_pairing_status = -1;
    btc_start_inquiry();
  } else if (btc_state == BTC_SEARCHING) {
    gap_inquiry_stop();
    btc_state = BTC_IDLE;
  } else if (btc_state == BTC_CONNECTING && btc_find(btc_peer) == NULL) {
    /* Abandon a half-done pairing with a new keyboard. */
    if (btc_hid_cid) {
      hid_host_disconnect(btc_hid_cid);
    }
  }
#else
  (void)on_obj;
#endif
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(btc_pair_obj, btc_pair);

static mp_obj_t btc_set_connectable(mp_obj_t on_obj) {
#if BT_CLASSIC_AVAILABLE
  if (btc_ready) {
    gap_connectable_control(mp_obj_is_true(on_obj) ? 1 : 0);
  }
#else
  (void)on_obj;
#endif
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(btc_set_connectable_obj, btc_set_connectable);

static mp_obj_t btc_disconnect(void) {
#if BT_CLASSIC_AVAILABLE
  if (btc_ready && btc_hid_cid) {
    hid_host_disconnect(btc_hid_cid);
  }
#endif
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(btc_disconnect_obj, btc_disconnect);

static mp_obj_t btc_state_fn(void) {
#if BT_CLASSIC_AVAILABLE
  return MP_OBJ_NEW_SMALL_INT(btc_state);
#else
  return MP_OBJ_NEW_SMALL_INT(BTC_IDLE);
#endif
}
static MP_DEFINE_CONST_FUN_OBJ_0(btc_state_obj, btc_state_fn);

static mp_obj_t btc_peer_fn(void) {
#if BT_CLASSIC_AVAILABLE
  if (btc_has_peer && btc_state != BTC_IDLE && btc_state != BTC_SEARCHING) {
    mp_obj_t t[2] = {
      mp_obj_new_bytes(btc_peer, 6),
      btc_peer_name[0] ? mp_obj_new_str(btc_peer_name, strlen(btc_peer_name)) : mp_const_none,
    };
    return mp_obj_new_tuple(2, t);
  }
#endif
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(btc_peer_obj, btc_peer_fn);

static mp_obj_t btc_passkey_fn(void) {
#if BT_CLASSIC_AVAILABLE
  return mp_obj_new_int(btc_passkey);
#else
  return MP_OBJ_NEW_SMALL_INT(-1);
#endif
}
static MP_DEFINE_CONST_FUN_OBJ_0(btc_passkey_obj, btc_passkey_fn);

static mp_obj_t btc_pin_fn(void) {
#if BT_CLASSIC_AVAILABLE
  if (btc_pin[0]) {
    return mp_obj_new_str(btc_pin, strlen(btc_pin));
  }
#endif
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(btc_pin_obj, btc_pin_fn);

static mp_obj_t btc_status(void) {
#if BT_CLASSIC_AVAILABLE
  mp_obj_t t[4] = {
    mp_obj_new_int(btc_pairing_status),
    mp_obj_new_int(btc_connect_status),
    mp_obj_new_int_from_uint(btc_disconnects),
    mp_obj_new_int_from_uint(btc_reports),
  };
  return mp_obj_new_tuple(4, t);
#else
  return mp_const_none;
#endif
}
static MP_DEFINE_CONST_FUN_OBJ_0(btc_status_obj, btc_status);

static mp_obj_t btc_handle_fn(void) {
#if BT_CLASSIC_AVAILABLE
  if (btc_state == BTC_CONNECTED || btc_state == BTC_CONNECTING) {
    return MP_OBJ_NEW_SMALL_INT(btc_handle == HCI_CON_HANDLE_INVALID ? -1 : btc_handle);
  }
#endif
  return MP_OBJ_NEW_SMALL_INT(-1);
}
static MP_DEFINE_CONST_FUN_OBJ_0(btc_handle_obj, btc_handle_fn);

static mp_obj_t btc_keys_fn(void) {
  mp_obj_t list = mp_obj_new_list(0, NULL);
#if BT_CLASSIC_AVAILABLE
  for (int i = 0; i < BTC_MAX_KEYS; i++) {
    if (btc_keys[i].used) {
      mp_obj_t t[3] = {
        mp_obj_new_bytes(btc_keys[i].addr, 6),
        mp_obj_new_bytes(btc_keys[i].key, 16),
        MP_OBJ_NEW_SMALL_INT(btc_keys[i].type),
      };
      mp_obj_list_append(list, mp_obj_new_tuple(3, t));
    }
  }
#endif
  return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(btc_keys_obj, btc_keys_fn);

static mp_obj_t btc_key_add(mp_obj_t addr_obj, mp_obj_t key_obj, mp_obj_t type_obj) {
#if BT_CLASSIC_AVAILABLE
  mp_buffer_info_t a, k;
  mp_get_buffer_raise(addr_obj, &a, MP_BUFFER_READ);
  mp_get_buffer_raise(key_obj, &k, MP_BUFFER_READ);
  if (a.len != 6 || k.len != 16) {
    mp_raise_ValueError(MP_ERROR_TEXT("bad address or key length"));
  }
  bd_addr_t addr;
  link_key_t key;
  memcpy(addr, a.buf, 6);
  memcpy(key, k.buf, 16);
  btc_db_put(addr, key, (link_key_type_t)mp_obj_get_int(type_obj));
#else
  (void)addr_obj;
  (void)key_obj;
  (void)type_obj;
#endif
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(btc_key_add_obj, btc_key_add);

static mp_obj_t btc_key_remove(mp_obj_t addr_obj) {
#if BT_CLASSIC_AVAILABLE
  mp_buffer_info_t a;
  mp_get_buffer_raise(addr_obj, &a, MP_BUFFER_READ);
  if (a.len == 6) {
    btc_key_t *k = btc_find((const uint8_t *)a.buf);
    if (k != NULL) {
      k->used = false;
      return mp_const_true;
    }
  }
#else
  (void)addr_obj;
#endif
  return mp_const_false;
}
static MP_DEFINE_CONST_FUN_OBJ_1(btc_key_remove_obj, btc_key_remove);

static mp_obj_t btc_last_report_fn(void) {
#if BT_CLASSIC_AVAILABLE
  mp_obj_t t[2] = {
    mp_obj_new_bytes(btc_last_report, btc_last_report_len),
    MP_OBJ_NEW_SMALL_INT(btc_hid_cid ? hid_descriptor_storage_get_descriptor_len(btc_hid_cid) : 0),
  };
  return mp_obj_new_tuple(2, t);
#else
  return mp_const_none;
#endif
}
static MP_DEFINE_CONST_FUN_OBJ_0(btc_last_report_obj, btc_last_report_fn);

static const mp_rom_map_elem_t btc_module_globals_table[] = {
  { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_bt_classic) },
  { MP_ROM_QSTR(MP_QSTR_available), MP_ROM_PTR(&btc_available_obj) },
  { MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&btc_init_obj) },
  { MP_ROM_QSTR(MP_QSTR_pair), MP_ROM_PTR(&btc_pair_obj) },
  { MP_ROM_QSTR(MP_QSTR_set_connectable), MP_ROM_PTR(&btc_set_connectable_obj) },
  { MP_ROM_QSTR(MP_QSTR_disconnect), MP_ROM_PTR(&btc_disconnect_obj) },
  { MP_ROM_QSTR(MP_QSTR_state), MP_ROM_PTR(&btc_state_obj) },
  { MP_ROM_QSTR(MP_QSTR_peer), MP_ROM_PTR(&btc_peer_obj) },
  { MP_ROM_QSTR(MP_QSTR_passkey), MP_ROM_PTR(&btc_passkey_obj) },
  { MP_ROM_QSTR(MP_QSTR_pin), MP_ROM_PTR(&btc_pin_obj) },
  { MP_ROM_QSTR(MP_QSTR_status), MP_ROM_PTR(&btc_status_obj) },
  { MP_ROM_QSTR(MP_QSTR_handle), MP_ROM_PTR(&btc_handle_obj) },
  { MP_ROM_QSTR(MP_QSTR_keys), MP_ROM_PTR(&btc_keys_obj) },
  { MP_ROM_QSTR(MP_QSTR_key_add), MP_ROM_PTR(&btc_key_add_obj) },
  { MP_ROM_QSTR(MP_QSTR_key_remove), MP_ROM_PTR(&btc_key_remove_obj) },
  { MP_ROM_QSTR(MP_QSTR_last_report), MP_ROM_PTR(&btc_last_report_obj) },
};
static MP_DEFINE_CONST_DICT(btc_module_globals, btc_module_globals_table);

const mp_obj_module_t mp_module_bt_classic = {
  .base = { &mp_type_module },
  .globals = (mp_obj_dict_t *)&btc_module_globals,
};
MP_REGISTER_MODULE(MP_QSTR_bt_classic, mp_module_bt_classic);
