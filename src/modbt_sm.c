/*
 * bt_sm -- BLE pairing (BTstack Security Manager) helper for bt_keyboard.py.
 *
 * MicroPython's BTstack binding does not answer the Security Manager's
 * user-response events, so a pairing that needs one never completes:
 *   - SM_EVENT_JUST_WORKS_REQUEST is confirmed here automatically.
 *   - SM_EVENT_NUMERIC_COMPARISON_REQUEST is confirmed here automatically.
 *   - SM_EVENT_PASSKEY_DISPLAY_NUMBER is kept so Python can show the
 *     passkey for the user to type on the keyboard.
 * It also records the last pairing result and disconnect reason.
 *
 * Python API:
 *   bt_sm.init() -> bool   register handlers; call after BLE().active(True).
 *                          False if this firmware has no BTstack pairing.
 *   bt_sm.passkey() -> int passkey to show, or -1.
 *   bt_sm.status() -> (confirms, pairing_status, pairing_reason,
 *                      disconnect_reason, encryption_status)
 *                          -1 where nothing has been recorded yet.
 *                          encryption_status 0x06 (PIN or key missing)
 *                          means the peer no longer has our bond.
 *   bt_sm.bonds() -> list of bonds in BTstack's LE device DB, each
 *       (addr_type, addr, irk, ediv, rand, ltk, key_size,
 *        authenticated, authorized, secure_connection)
 *       addr/irk/rand/ltk are bytes (addr in BTstack order).
 *   bt_sm.bond_add(bond) -> index (-1 if the DB is full); bond as above.
 *       Call after BLE().active(True), which clears the DB.
 *   bt_sm.bond_remove(addr_type, addr) -> bool
 *   bt_sm.log() -> list of (ms, event, detail)  recent HCI/SM events,
 *                          oldest first (advertising reports and
 *                          completed-packet counts are left out).
 *   bt_sm.log_clear()
 *
 * Built on every board; without BTstack pairing support it is a stub.
 */
#include <string.h>

#include "py/runtime.h"
#include "py/mphal.h"

#if MICROPY_BLUETOOTH_BTSTACK && MICROPY_PY_BLUETOOTH_ENABLE_PAIRING_BONDING
#include "lib/btstack/src/btstack.h"
#define BT_SM_AVAILABLE 1
#else
#define BT_SM_AVAILABLE 0
#endif

static volatile int32_t bt_sm_passkey_value = -1;
static volatile int32_t bt_sm_confirms = 0;
static volatile int32_t bt_sm_pairing_status = -1;
static volatile int32_t bt_sm_pairing_reason = -1;
static volatile int32_t bt_sm_disconnect_reason = -1;
static volatile int32_t bt_sm_encryption_status = -1;

/* Event log: (ms, event type, detail). detail is the opcode for command
 * complete/status, the subevent for LE meta, the status/reason otherwise. */
/* MSX (2026-11-29): only 1 entry on stub builds (plain pico2 etc.), so
 * the log buffer doesn't take 512 bytes of RAM from the GC heap there. */
#if BT_SM_AVAILABLE
#define BT_SM_LOG_LEN 64
#else
#define BT_SM_LOG_LEN 1
#endif
typedef struct {
  uint32_t ms;
  uint8_t event;
  uint8_t pad;
  uint16_t detail;
} bt_sm_log_entry_t;
static bt_sm_log_entry_t bt_sm_log_buf[BT_SM_LOG_LEN];
static uint32_t bt_sm_log_count;

#if BT_SM_AVAILABLE
static void bt_sm_log_add(uint8_t event, uint16_t detail) {
  bt_sm_log_entry_t *e = &bt_sm_log_buf[bt_sm_log_count % BT_SM_LOG_LEN];
  e->ms = mp_hal_ticks_ms();
  e->event = event;
  e->detail = detail;
  bt_sm_log_count++;
}

static btstack_packet_callback_registration_t bt_sm_sm_cb;
static btstack_packet_callback_registration_t bt_sm_hci_cb;

static void bt_sm_packet_handler(uint8_t packet_type, uint16_t channel,
                                 uint8_t *packet, uint16_t size) {
  (void)channel;
  (void)size;
  if (packet_type != HCI_EVENT_PACKET) {
    return;
  }
  uint8_t ev = hci_event_packet_get_type(packet);
  switch (ev) {
    case HCI_EVENT_COMMAND_COMPLETE:
      bt_sm_log_add(ev, hci_event_command_complete_get_command_opcode(packet));
      break;
    case HCI_EVENT_COMMAND_STATUS:
      bt_sm_log_add(ev, hci_event_command_status_get_command_opcode(packet));
      break;
    case HCI_EVENT_LE_META:
      if (hci_event_le_meta_get_subevent_code(packet) != HCI_SUBEVENT_LE_ADVERTISING_REPORT &&
          hci_event_le_meta_get_subevent_code(packet) != HCI_SUBEVENT_LE_EXTENDED_ADVERTISING_REPORT) {
        bt_sm_log_add(ev, hci_event_le_meta_get_subevent_code(packet));
      }
      break;
    case HCI_EVENT_NUMBER_OF_COMPLETED_PACKETS:
    case BTSTACK_EVENT_NR_CONNECTIONS_CHANGED:
      break;
    case HCI_EVENT_DISCONNECTION_COMPLETE:
      bt_sm_log_add(ev, hci_event_disconnection_complete_get_reason(packet));
      break;
    case HCI_EVENT_ENCRYPTION_CHANGE:
      bt_sm_log_add(ev, hci_event_encryption_change_get_status(packet));
      break;
    case SM_EVENT_PAIRING_COMPLETE:
      bt_sm_log_add(ev, sm_event_pairing_complete_get_status(packet));
      break;
    default:
      bt_sm_log_add(ev, 0);
      break;
  }
  switch (ev) {
    case SM_EVENT_JUST_WORKS_REQUEST:
      bt_sm_confirms++;
      sm_just_works_confirm(sm_event_just_works_request_get_handle(packet));
      break;
    case SM_EVENT_NUMERIC_COMPARISON_REQUEST:
      bt_sm_confirms++;
      sm_numeric_comparison_confirm(sm_event_numeric_comparison_request_get_handle(packet));
      break;
    case SM_EVENT_PASSKEY_DISPLAY_NUMBER:
      bt_sm_passkey_value = (int32_t)sm_event_passkey_display_number_get_passkey(packet);
      break;
    case SM_EVENT_PASSKEY_DISPLAY_CANCEL:
      bt_sm_passkey_value = -1;
      break;
    case SM_EVENT_PAIRING_STARTED:
      bt_sm_pairing_status = -1;
      bt_sm_pairing_reason = -1;
      break;
    case SM_EVENT_PAIRING_COMPLETE:
      bt_sm_pairing_status = sm_event_pairing_complete_get_status(packet);
      bt_sm_pairing_reason = sm_event_pairing_complete_get_reason(packet);
      bt_sm_passkey_value = -1;
      break;
    case HCI_EVENT_DISCONNECTION_COMPLETE:
      bt_sm_disconnect_reason = hci_event_disconnection_complete_get_reason(packet);
      bt_sm_passkey_value = -1;
      break;
    case HCI_EVENT_ENCRYPTION_CHANGE:
      bt_sm_encryption_status = hci_event_encryption_change_get_status(packet);
      break;
    default:
      break;
  }
}
#endif

static mp_obj_t bt_sm_init(void) {
#if BT_SM_AVAILABLE
  // BLE().active(True) re-initialises BTstack, so register again each
  // time (removing first avoids a double entry in the handler lists).
  sm_remove_event_handler(&bt_sm_sm_cb);
  hci_remove_event_handler(&bt_sm_hci_cb);
  bt_sm_sm_cb.callback = &bt_sm_packet_handler;
  bt_sm_hci_cb.callback = &bt_sm_packet_handler;
  sm_add_event_handler(&bt_sm_sm_cb);
  hci_add_event_handler(&bt_sm_hci_cb);
  bt_sm_passkey_value = -1;
  bt_sm_encryption_status = -1;
  return mp_const_true;
#else
  return mp_const_false;
#endif
}
static MP_DEFINE_CONST_FUN_OBJ_0(bt_sm_init_obj, bt_sm_init);

static mp_obj_t bt_sm_passkey(void) {
  return mp_obj_new_int(bt_sm_passkey_value);
}
static MP_DEFINE_CONST_FUN_OBJ_0(bt_sm_passkey_obj, bt_sm_passkey);

static mp_obj_t bt_sm_status(void) {
  mp_obj_t items[5] = {
    mp_obj_new_int(bt_sm_confirms),
    mp_obj_new_int(bt_sm_pairing_status),
    mp_obj_new_int(bt_sm_pairing_reason),
    mp_obj_new_int(bt_sm_disconnect_reason),
    mp_obj_new_int(bt_sm_encryption_status),
  };
  return mp_obj_new_tuple(5, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(bt_sm_status_obj, bt_sm_status);

#if BT_SM_AVAILABLE
static void bt_sm_get_bytes(mp_obj_t obj, uint8_t *dst, size_t len) {
  mp_buffer_info_t bi;
  mp_get_buffer_raise(obj, &bi, MP_BUFFER_READ);
  if (bi.len != len) {
    mp_raise_ValueError(MP_ERROR_TEXT("bad key length"));
  }
  memcpy(dst, bi.buf, len);
}
#endif

static mp_obj_t bt_sm_bonds(void) {
  mp_obj_t list = mp_obj_new_list(0, NULL);
#if BT_SM_AVAILABLE
  for (int i = 0; i < le_device_db_max_count(); i++) {
    int addr_type;
    bd_addr_t addr;
    sm_key_t irk;
    le_device_db_info(i, &addr_type, addr, irk);
    if (addr_type == BD_ADDR_TYPE_UNKNOWN) {
      continue;
    }
    uint16_t ediv;
    uint8_t rand[8];
    sm_key_t ltk;
    int key_size, authenticated, authorized, secure_connection;
    le_device_db_encryption_get(i, &ediv, rand, ltk, &key_size,
                                &authenticated, &authorized, &secure_connection);
    mp_obj_t t[10] = {
      MP_OBJ_NEW_SMALL_INT(addr_type),
      mp_obj_new_bytes(addr, 6),
      mp_obj_new_bytes(irk, 16),
      MP_OBJ_NEW_SMALL_INT(ediv),
      mp_obj_new_bytes(rand, 8),
      mp_obj_new_bytes(ltk, 16),
      MP_OBJ_NEW_SMALL_INT(key_size),
      MP_OBJ_NEW_SMALL_INT(authenticated),
      MP_OBJ_NEW_SMALL_INT(authorized),
      MP_OBJ_NEW_SMALL_INT(secure_connection),
    };
    mp_obj_list_append(list, mp_obj_new_tuple(10, t));
  }
#endif
  return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(bt_sm_bonds_obj, bt_sm_bonds);

static mp_obj_t bt_sm_bond_add(mp_obj_t bond_obj) {
#if BT_SM_AVAILABLE
  size_t n;
  mp_obj_t *f;
  mp_obj_get_array(bond_obj, &n, &f);
  if (n != 10) {
    mp_raise_ValueError(MP_ERROR_TEXT("bond must have 10 fields"));
  }
  bd_addr_t addr;
  sm_key_t irk, ltk;
  uint8_t rand[8];
  bt_sm_get_bytes(f[1], addr, 6);
  bt_sm_get_bytes(f[2], irk, 16);
  bt_sm_get_bytes(f[4], rand, 8);
  bt_sm_get_bytes(f[5], ltk, 16);
  int index = le_device_db_add(mp_obj_get_int(f[0]), addr, irk);
  if (index >= 0) {
    le_device_db_encryption_set(index, (uint16_t)mp_obj_get_int(f[3]), rand, ltk,
                                mp_obj_get_int(f[6]), mp_obj_get_int(f[7]),
                                mp_obj_get_int(f[8]), mp_obj_get_int(f[9]));
  }
  return MP_OBJ_NEW_SMALL_INT(index);
#else
  (void)bond_obj;
  return MP_OBJ_NEW_SMALL_INT(-1);
#endif
}
static MP_DEFINE_CONST_FUN_OBJ_1(bt_sm_bond_add_obj, bt_sm_bond_add);

static mp_obj_t bt_sm_bond_remove(mp_obj_t addr_type_obj, mp_obj_t addr_obj) {
#if BT_SM_AVAILABLE
  int want_type = mp_obj_get_int(addr_type_obj);
  bd_addr_t want;
  bt_sm_get_bytes(addr_obj, want, 6);
  for (int i = 0; i < le_device_db_max_count(); i++) {
    int addr_type;
    bd_addr_t addr;
    le_device_db_info(i, &addr_type, addr, NULL);
    if (addr_type == want_type && memcmp(addr, want, 6) == 0) {
      le_device_db_remove(i);
      return mp_const_true;
    }
  }
#else
  (void)addr_type_obj;
  (void)addr_obj;
#endif
  return mp_const_false;
}
static MP_DEFINE_CONST_FUN_OBJ_2(bt_sm_bond_remove_obj, bt_sm_bond_remove);

static mp_obj_t bt_sm_log(void) {
  uint32_t count = bt_sm_log_count;
  uint32_t n = count < BT_SM_LOG_LEN ? count : BT_SM_LOG_LEN;
  mp_obj_t list = mp_obj_new_list(0, NULL);
  for (uint32_t i = count - n; i < count; i++) {
    bt_sm_log_entry_t *e = &bt_sm_log_buf[i % BT_SM_LOG_LEN];
    mp_obj_t t[3] = {
      mp_obj_new_int_from_uint(e->ms),
      MP_OBJ_NEW_SMALL_INT(e->event),
      MP_OBJ_NEW_SMALL_INT(e->detail),
    };
    mp_obj_list_append(list, mp_obj_new_tuple(3, t));
  }
  return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(bt_sm_log_obj, bt_sm_log);

static mp_obj_t bt_sm_log_clear(void) {
  bt_sm_log_count = 0;
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(bt_sm_log_clear_obj, bt_sm_log_clear);

static const mp_rom_map_elem_t bt_sm_module_globals_table[] = {
  { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_bt_sm) },
  { MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&bt_sm_init_obj) },
  { MP_ROM_QSTR(MP_QSTR_passkey), MP_ROM_PTR(&bt_sm_passkey_obj) },
  { MP_ROM_QSTR(MP_QSTR_status), MP_ROM_PTR(&bt_sm_status_obj) },
  { MP_ROM_QSTR(MP_QSTR_log), MP_ROM_PTR(&bt_sm_log_obj) },
  { MP_ROM_QSTR(MP_QSTR_log_clear), MP_ROM_PTR(&bt_sm_log_clear_obj) },
  { MP_ROM_QSTR(MP_QSTR_bonds), MP_ROM_PTR(&bt_sm_bonds_obj) },
  { MP_ROM_QSTR(MP_QSTR_bond_add), MP_ROM_PTR(&bt_sm_bond_add_obj) },
  { MP_ROM_QSTR(MP_QSTR_bond_remove), MP_ROM_PTR(&bt_sm_bond_remove_obj) },
};
static MP_DEFINE_CONST_DICT(bt_sm_module_globals, bt_sm_module_globals_table);

const mp_obj_module_t mp_module_bt_sm = {
  .base = { &mp_type_module },
  .globals = (mp_obj_dict_t *)&bt_sm_module_globals,
};
MP_REGISTER_MODULE(MP_QSTR_bt_sm, mp_module_bt_sm);
