#include "py/mphal.h"
#include "py/runtime.h"
#include "usb_host_core.h"

// low‑level print helper (no buffering)
#define TRACE(str) mp_hal_stdout_tx_str(str "\n")

// Python API: usb_host.init()
static mp_obj_t mod_usb_host_init(size_t n_args, const mp_obj_t *args) {
  (void)n_args;
  (void)args;
//  TRACE("[USB Host] wrapper: before core_init");
//  mp_printf(&mp_plat_print, "[USB Host] wrapper: before core_init\n");
#ifdef DEBUG_SKIP_CORE_INIT
  TRACE("[USB Host] skipping core_init\n");
  mp_printf(&mp_plat_print, "[USB Host] skipping core_init\n");
#else
  usb_host_core_init();
#endif
  //  TRACE("[USB Host] wrapper: after core_init");
  //  mp_printf(&mp_plat_print, "[USB Host] wrapper: after core_init\n");
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(mod_usb_host_init_obj, 0, 1,
                                           mod_usb_host_init);

// Python API: usb_host.probe() - simple call to test module linkage
static mp_obj_t mod_usb_host_probe(void) {
  TRACE("[USB Host] probe called");
  mp_printf(&mp_plat_print, "[USB Host] probe called\n");
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_usb_host_probe_obj, mod_usb_host_probe);

// Python API: usb_host.task()
// Should be called frequently in the main loop
static mp_obj_t mod_usb_host_task(void) {
  usb_host_core_task();
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_usb_host_task_obj, mod_usb_host_task);

// Python API: usb_host.start_bg_timer(interval_ms=8)
static mp_obj_t mod_usb_host_start_bg_timer(size_t n_args, const mp_obj_t *args) {
  int interval = (n_args > 0) ? mp_obj_get_int(args[0]) : 8;
  usb_host_core_start_bg_timer(interval);
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(mod_usb_host_start_bg_timer_obj,
                                            0, 1, mod_usb_host_start_bg_timer);

// Python API: usb_host.stop_bg_timer()
static mp_obj_t mod_usb_host_stop_bg_timer(void) {
  usb_host_core_stop_bg_timer();
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_usb_host_stop_bg_timer_obj,
                                  mod_usb_host_stop_bg_timer);

// Python API: usb_host.get_hid_report() -> bytes
// Returns the last received 8-byte USB HID keyboard report:
//   byte 0: modifier mask (bit0=LCtrl … bit7=RGui)
//   byte 1: reserved (always 0)
//   bytes 2-7: up to 6 simultaneous keycodes (HID Usage IDs)
static mp_obj_t mod_usb_host_get_hid_report(void) {
  const uint8_t *r = usb_host_core_get_hid_report();
  return mp_obj_new_bytes(r, 8);
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_usb_host_get_hid_report_obj,
                                  mod_usb_host_get_hid_report);

// Python API: usb_host.inject_report(buf)
// buf: 8-byte boot keyboard report from a second keyboard (Bluetooth —
// mp/bt_keyboard.py, 2026-11-29). get_hid_report() returns it merged with
// the USB keyboard's, so the game and every menu see both. Pass bytes(8)
// to release every key held by this source.
static mp_obj_t mod_usb_host_inject_report(mp_obj_t buf_obj) {
  mp_buffer_info_t bi;
  mp_get_buffer_raise(buf_obj, &bi, MP_BUFFER_READ);
  if (bi.len < 8) {
    mp_raise_ValueError(MP_ERROR_TEXT("report must be 8 bytes"));
  }
  usb_host_core_inject_report((const uint8_t *)bi.buf);
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(mod_usb_host_inject_report_obj,
                                  mod_usb_host_inject_report);

// Python API: usb_host.dev_info() -> (mount_count, umount_count, vid, pid)
// vid/pid are of the most recently mounted device.
static mp_obj_t mod_usb_host_dev_info(void) {
  uint32_t mount, umount;
  uint16_t vid, pid;
  usb_host_core_diag_dev(&mount, &umount, &vid, &pid);
  mp_obj_t items[4] = {
      mp_obj_new_int_from_uint(mount),
      mp_obj_new_int_from_uint(umount),
      MP_OBJ_NEW_SMALL_INT(vid),
      MP_OBJ_NEW_SMALL_INT(pid),
  };
  return mp_obj_new_tuple(4, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_usb_host_dev_info_obj, mod_usb_host_dev_info);

// Python API: usb_host.hid_info() -> list of
//   (instance, dev_addr, itf_protocol, protocol_mode, desc_len, report_count,
//    report_descriptor_bytes)
// for each mounted HID interface. itf_protocol: 0=none 1=keyboard 2=mouse;
// protocol_mode: 0=boot 1=report. Only the first 128 descriptor bytes are kept.
static mp_obj_t mod_usb_host_hid_info(void) {
  mp_obj_t list = mp_obj_new_list(0, NULL);
  uint8_t desc[USB_HOST_DIAG_DESC_MAX];
  for (uint8_t i = 0; i < USB_HOST_DIAG_HID_SLOTS; i++) {
    uint8_t dev_addr, itf_protocol, protocol_mode;
    uint16_t desc_len, desc_copied;
    uint32_t report_count;
    if (!usb_host_core_diag_hid(i, &dev_addr, &itf_protocol, &protocol_mode,
                                &desc_len, &report_count, desc, &desc_copied)) {
      continue;
    }
    mp_obj_t items[7] = {
        MP_OBJ_NEW_SMALL_INT(i),
        MP_OBJ_NEW_SMALL_INT(dev_addr),
        MP_OBJ_NEW_SMALL_INT(itf_protocol),
        MP_OBJ_NEW_SMALL_INT(protocol_mode),
        MP_OBJ_NEW_SMALL_INT(desc_len),
        mp_obj_new_int_from_uint(report_count),
        mp_obj_new_bytes(desc, desc_copied),
    };
    mp_obj_list_append(list, mp_obj_new_tuple(7, items));
  }
  return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_usb_host_hid_info_obj, mod_usb_host_hid_info);

// Python API: usb_host.hid_reports(since_seq) -> (next_seq, reports)
// reports: list of (seq, instance, len, first_16_bytes) for every raw HID
// report received since `since_seq` that is still in the 16-entry log.
static mp_obj_t mod_usb_host_hid_reports(mp_obj_t since_obj) {
  uint32_t seq = mp_obj_get_int(since_obj);
  uint32_t next = usb_host_core_diag_report_seq();
  mp_obj_t list = mp_obj_new_list(0, NULL);
  if (next - seq > 16) {
    seq = next - 16;
  }
  for (; seq != next; seq++) {
    uint8_t instance, len, data[USB_HOST_DIAG_REPORT_BYTES];
    if (!usb_host_core_diag_report(seq, &instance, &len, data)) continue;
    mp_obj_t items[4] = {
        mp_obj_new_int_from_uint(seq),
        MP_OBJ_NEW_SMALL_INT(instance),
        MP_OBJ_NEW_SMALL_INT(len),
        mp_obj_new_bytes(data, len < sizeof(data) ? len : sizeof(data)),
    };
    mp_obj_list_append(list, mp_obj_new_tuple(4, items));
  }
  mp_obj_t result[2] = {mp_obj_new_int_from_uint(next), list};
  return mp_obj_new_tuple(2, result);
}
static MP_DEFINE_CONST_FUN_OBJ_1(mod_usb_host_hid_reports_obj, mod_usb_host_hid_reports);

#if defined(MSX_BOARD_PIZERO) || defined(MSX_USE_PIO_USB_HOST)
static mp_obj_t uint_tuple(size_t n, const uint32_t *v) {
  mp_obj_t items[9];
  for (size_t i = 0; i < n; i++) {
    items[i] = mp_obj_new_int_from_uint(v[i]);
  }
  return mp_obj_new_tuple(n, items);
}

// PIO-USB diagnostics (pizero and pico2's PIO-USB build only). Same names
// and layouts as the sibling PB-1000 firmware, so mp/test/usb_kbd_diag.py
// matches between the two.
//
// Python API: usb_host.debug() ->
//   (tick_count, connected, suspended, ints,
//    attach_count, detach_count, ep_complete, ep_stalled, ep_error)
static mp_obj_t mod_usb_host_debug(void) {
  uint32_t v[9];
  usb_host_core_debug(v);
  return uint_tuple(9, v);
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_usb_host_debug_obj, mod_usb_host_debug);

// Python API: usb_host.debug3() ->
//   (setup_count, last_setup, port_reset_count, port_reset_end_count, fullspeed)
// last_setup = (bmRequestType<<24)|(bRequest<<16)|wLength
static mp_obj_t mod_usb_host_debug3(void) {
  uint32_t v[5];
  usb_host_core_debug_setup(v);
  return uint_tuple(5, v);
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_usb_host_debug3_obj, mod_usb_host_debug3);

// Python API: usb_host.debug4() -> (total, (event, ...))
// The last 8 control-endpoint results, oldest first, each
// (result<<28)|(ep_num<<16)|(data_id<<8)|dev_addr -- result: 1=OK 2=STALL
// 3=ERROR; data_id: 0x2D=SETUP 1=DATA1 0=DATA0.
static mp_obj_t mod_usb_host_debug4(void) {
  uint32_t v[8];
  uint32_t total = usb_host_core_debug_ep0_log(v);
  mp_obj_t items[2] = {mp_obj_new_int_from_uint(total),
                       uint_tuple(total < 8 ? total : 8, v)};
  return mp_obj_new_tuple(2, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_usb_host_debug4_obj, mod_usb_host_debug4);

// Python API: usb_host.setup_log() -> list of 9-byte bytes objects
// [dev_addr, bmRequestType, bRequest, wValue(2), wIndex(2), wLength(2)],
// the last 16 setup packets sent, oldest first.
static mp_obj_t mod_usb_host_setup_log(void) {
  uint8_t log[16][9];
  uint32_t n = usb_host_core_debug_setup_log(log);
  mp_obj_t list = mp_obj_new_list(0, NULL);
  for (uint32_t i = 0; i < n; i++) {
    mp_obj_list_append(list, mp_obj_new_bytes(log[i], 9));
  }
  return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_usb_host_setup_log_obj, mod_usb_host_setup_log);
#endif

// Python API: usb_host.is_pio_usb() -> bool
// True when this firmware build drives the keyboard through PIO-USB
// (pizero's onboard port, or pico2's optional "pico2_piousb" build
// variant — see bldfrm_msx.sh) rather than RP2350's native USB host
// controller. Always registered (no #ifdef around the binding itself,
// unlike usb_host.debug() above) so board/variant-agnostic Python code
// (mp/boot.py's CDC-vs-UART-REPL choice) can call it unconditionally;
// only the return value differs per build.
static mp_obj_t mod_usb_host_is_pio_usb(void) {
#if defined(MSX_BOARD_PIZERO) || defined(MSX_USE_PIO_USB_HOST)
  return mp_const_true;
#else
  return mp_const_false;
#endif
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_usb_host_is_pio_usb_obj, mod_usb_host_is_pio_usb);

#ifdef MSX_BOARD_PIZERO
// Python API: usb_host.set_pins(dp[, dp2])
// Chooses the USB keyboard connector(s) before usb_host.init(): 28 = the
// board's own PIO-USB port (GP28/29), 22 = header pins 15/16 (GP22/23, e.g.
// a Pi Zero HAT). With dp2, both are used at the same time (experimental).
static mp_obj_t mod_usb_host_set_pins(size_t n_args, const mp_obj_t *args) {
  mp_int_t pins[2] = {mp_obj_get_int(args[0]),
                      n_args > 1 ? mp_obj_get_int(args[1]) : 0};
  for (size_t i = 0; i < n_args; i++) {
    if ((pins[i] != 22 && pins[i] != 28) || (i == 1 && pins[1] == pins[0])) {
      mp_raise_ValueError(MP_ERROR_TEXT("D+ pin must be 28 or 22"));
    }
  }
  if (!usb_host_core_set_pins(pins[0], pins[1])) {
    mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("USB host already started"));
  }
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(mod_usb_host_set_pins_obj, 1, 2,
                                           mod_usb_host_set_pins);

// Python API: usb_host.ports() -> [(dp_pin, connected, suspended, fullspeed), ...]
static mp_obj_t mod_usb_host_ports(void) {
  mp_obj_t list = mp_obj_new_list(0, NULL);
  uint8_t dp;
  bool connected, suspended, fullspeed;
  for (uint8_t i = 0; usb_host_core_port_info(i, &dp, &connected, &suspended, &fullspeed); i++) {
    mp_obj_t items[4] = {MP_OBJ_NEW_SMALL_INT(dp), mp_obj_new_bool(connected),
                         mp_obj_new_bool(suspended), mp_obj_new_bool(fullspeed)};
    mp_obj_list_append(list, mp_obj_new_tuple(4, items));
  }
  return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_usb_host_ports_obj, mod_usb_host_ports);
#endif

static const mp_rom_map_elem_t usb_host_module_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_usb_host)},
    {MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&mod_usb_host_init_obj)},
#ifdef MSX_BOARD_PIZERO
    {MP_ROM_QSTR(MP_QSTR_set_pins), MP_ROM_PTR(&mod_usb_host_set_pins_obj)},
    {MP_ROM_QSTR(MP_QSTR_ports), MP_ROM_PTR(&mod_usb_host_ports_obj)},
#endif
    {MP_ROM_QSTR(MP_QSTR_probe), MP_ROM_PTR(&mod_usb_host_probe_obj)},
    {MP_ROM_QSTR(MP_QSTR_task), MP_ROM_PTR(&mod_usb_host_task_obj)},
    {MP_ROM_QSTR(MP_QSTR_start_bg_timer),
     MP_ROM_PTR(&mod_usb_host_start_bg_timer_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop_bg_timer),
     MP_ROM_PTR(&mod_usb_host_stop_bg_timer_obj)},
    {MP_ROM_QSTR(MP_QSTR_get_hid_report),
     MP_ROM_PTR(&mod_usb_host_get_hid_report_obj)},
    {MP_ROM_QSTR(MP_QSTR_is_pio_usb), MP_ROM_PTR(&mod_usb_host_is_pio_usb_obj)},
    {MP_ROM_QSTR(MP_QSTR_inject_report),
     MP_ROM_PTR(&mod_usb_host_inject_report_obj)},
    {MP_ROM_QSTR(MP_QSTR_dev_info), MP_ROM_PTR(&mod_usb_host_dev_info_obj)},
    {MP_ROM_QSTR(MP_QSTR_hid_info), MP_ROM_PTR(&mod_usb_host_hid_info_obj)},
    {MP_ROM_QSTR(MP_QSTR_hid_reports), MP_ROM_PTR(&mod_usb_host_hid_reports_obj)},
#if defined(MSX_BOARD_PIZERO) || defined(MSX_USE_PIO_USB_HOST)
    {MP_ROM_QSTR(MP_QSTR_debug), MP_ROM_PTR(&mod_usb_host_debug_obj)},
    {MP_ROM_QSTR(MP_QSTR_debug3), MP_ROM_PTR(&mod_usb_host_debug3_obj)},
    {MP_ROM_QSTR(MP_QSTR_debug4), MP_ROM_PTR(&mod_usb_host_debug4_obj)},
    {MP_ROM_QSTR(MP_QSTR_setup_log), MP_ROM_PTR(&mod_usb_host_setup_log_obj)},
#endif
};
static MP_DEFINE_CONST_DICT(usb_host_module_globals,
                            usb_host_module_globals_table);

const mp_obj_module_t mp_module_usb_host = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&usb_host_module_globals,
};

MP_REGISTER_MODULE(MP_QSTR_usb_host, mp_module_usb_host);
