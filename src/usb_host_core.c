#include "usb_host_core.h"
#include "py/runtime.h"
#include "py/mpprint.h"
#include "py/gc.h"
#include "tusb.h"
#include "host/hcd.h"
#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include <string.h>

#if defined(MSX_BOARD_PIZERO) || defined(MSX_USE_PIO_USB_HOST)
#include "hardware/pio.h"
#include "hardware/timer.h"
#include "pico/time.h"
#include "pio_usb.h"
#include "pio_usb_ll.h"
#endif

/* Latest 8-byte keyboard report of each HID interface ("what is held now").
 * One slot per interface, so two keyboards (or a keyboard with two keyboard
 * interfaces) don't overwrite each other's keys. Merged by
 * usb_host_core_get_hid_report(). */
static uint8_t usb_hid_reports[CFG_TUH_HID][8];

/* Background timer for tuh_task() */
static struct repeating_timer usb_bg_timer;
static bool usb_bg_timer_active = false;

static bool usb_bg_timer_callback(struct repeating_timer *t) {
  (void)t;
  tuh_task();
  return true; /* keep repeating */
}

// TinyUSB debug string helpers
char const *const tu_str_speed[] = {"Full", "Low", "High", "Unknown"};
char const *const tu_str_xfer_result[] = {"OK", "FAIL", "STALL", "ERROR"};
char const *const tu_str_std_request[] = {
    "GET_STATUS",        "CLEAR_FEATURE",  "Reserved",
    "SET_FEATURE",       "Reserved",       "SET_ADDRESS",
    "GET_DESCRIPTOR",    "SET_DESCRIPTOR", "GET_CONFIGURATION",
    "SET_CONFIGURATION", "GET_INTERFACE",  "SET_INTERFACE",
    "SYNCH_FRAME"};

void tu_print_mem(void const *buf, uint32_t count, uint8_t indent) {
  uint8_t const *p = (uint8_t const *)buf;
  for (uint32_t i = 0; i < count; i++) {
    if (i % 16 == 0) {
      if (i > 0) mp_printf(&mp_plat_print, "\n");
      for (uint8_t j = 0; j < indent; j++) mp_printf(&mp_plat_print, " ");
    }
    mp_printf(&mp_plat_print, "%02X ", p[i]);
  }
  mp_printf(&mp_plat_print, "\n");
}

// Helpers for logging to MicroPython REPL
#define TRACE(str) mp_printf(&mp_plat_print, str "\n")
#define DEBUG_PRINTF(...) mp_printf(&mp_plat_print, __VA_ARGS__)

// Custom allocator for TinyUSB (isolates it from SDK heap limits). A pure
// bump allocator (tu_free() below is a no-op) — usage only ever grows,
// driven by one-time device/HID enumeration buffers (descriptors, hub
// state) for however many devices CFG_TUH_DEVICE_MAX/CFG_TUH_HUB allow
// (1 device, 1 hub layer, for the single keyboard this project supports).
//
// 2026-09-27 (Phase 4, PIO-USB bring-up): investigated shrinking this for
// pizero's tighter RAM budget, but confirmed via nm that neither
// usbh.c/hub.c/hid_host.c (the only callers of malloc()/tu_malloc() in
// this static library) actually reference malloc anywhere in this
// project's configuration — this buffer is fully dead-code-eliminated
// regardless of its declared size, on both boards. Left at 64KB
// unconditionally rather than leave a misleading "this helped" comment;
// see bldfrm_msx.sh's MICROPY_C_HEAP_SIZE_VAL for where pizero's real
// Phase 4 RAM budget fix actually lives.
#define USB_HOST_HEAP_SIZE (64 * 1024)
static uint8_t usb_host_heap[USB_HOST_HEAP_SIZE] __attribute__((aligned(8)));
static size_t usb_host_heap_pos = 0;

static void *tu_malloc(size_t size) {
  size = (size + 7) & ~7;
  if (usb_host_heap_pos + size > USB_HOST_HEAP_SIZE) return NULL;
  void *p = &usb_host_heap[usb_host_heap_pos];
  usb_host_heap_pos += size;
  return p;
}

static void *tu_calloc(size_t nmemb, size_t size) {
  size_t total = nmemb * size;
  void *p = tu_malloc(total);
  if (p) memset(p, 0, total);
  return p;
}

static void *tu_realloc(void *ptr, size_t size) {
  if (!ptr) return tu_malloc(size);
  void *q = tu_malloc(size);
  if (q) memcpy(q, ptr, size);
  return q;
}

static void tu_free(void *ptr) { (void)ptr; }


// TinyUSB Event Hooks
void tuh_event_hook_cb(uint8_t rhport, uint32_t eventid, bool in_isr) {
  const char *name = "?";
  switch (eventid) {
    case HCD_EVENT_DEVICE_ATTACH: name = "ATTACH"; break;
    case HCD_EVENT_DEVICE_REMOVE: name = "REMOVE"; break;
    case HCD_EVENT_XFER_COMPLETE: name = "XFER_COMPLETE"; break;
  }
//  DEBUG_PRINTF("[USB Host] event rhport=%u id=%u(%s) in_isr=%d\n",
//               rhport, (unsigned)eventid, name, (int)in_isr);
}

/* Diagnostics for usb_host.dev_info()/hid_info()/hid_reports() (ported from
 * the sibling PB-1000 project): what the attached device presented and the
 * raw reports it sends, so a keyboard that mounts but produces no keys can
 * be told apart from one that never mounts. See mp/test/usb_kbd_diag.py. */
#define DIAG_REPORT_LOG 16

typedef struct {
  uint8_t used, dev_addr, itf_protocol, protocol_mode;
  uint16_t desc_len;
  uint32_t report_count;
  uint8_t desc[USB_HOST_DIAG_DESC_MAX];
} diag_hid_itf_t;

typedef struct {
  uint8_t instance, len;
  uint8_t data[USB_HOST_DIAG_REPORT_BYTES];
} diag_report_t;

_Static_assert(USB_HOST_DIAG_HID_SLOTS == CFG_TUH_HID, "HID slot count");

static uint32_t diag_mount_count, diag_umount_count;
static uint16_t diag_vid, diag_pid;
static diag_hid_itf_t diag_hid[CFG_TUH_HID];
static diag_report_t diag_reports[DIAG_REPORT_LOG];
static uint32_t diag_report_seq;

void tuh_mount_cb(uint8_t dev_addr) {
  diag_mount_count++;
  tuh_vid_pid_get(dev_addr, &diag_vid, &diag_pid);
}

void tuh_umount_cb(uint8_t dev_addr) {
  (void)dev_addr;
  diag_umount_count++;
}

static void diag_log_report(uint8_t instance, uint8_t const *report, uint16_t len) {
  if (instance < CFG_TUH_HID) diag_hid[instance].report_count++;
  diag_report_t *r = &diag_reports[diag_report_seq % DIAG_REPORT_LOG];
  r->instance = instance;
  r->len = len > 255 ? 255 : (uint8_t)len;
  memcpy(r->data, report, len < sizeof(r->data) ? len : sizeof(r->data));
  diag_report_seq++;
}

void usb_host_core_diag_dev(uint32_t *mount, uint32_t *umount, uint16_t *vid, uint16_t *pid) {
  *mount = diag_mount_count;
  *umount = diag_umount_count;
  *vid = diag_vid;
  *pid = diag_pid;
}

bool usb_host_core_diag_hid(uint8_t idx, uint8_t *dev_addr, uint8_t *itf_protocol,
                            uint8_t *protocol_mode, uint16_t *desc_len,
                            uint32_t *report_count, uint8_t *desc, uint16_t *desc_copied) {
  if (idx >= CFG_TUH_HID || !diag_hid[idx].used) return false;
  diag_hid_itf_t *d = &diag_hid[idx];
  *dev_addr = d->dev_addr;
  *itf_protocol = d->itf_protocol;
  *protocol_mode = d->protocol_mode;
  *desc_len = d->desc_len;
  *report_count = d->report_count;
  *desc_copied = d->desc_len < USB_HOST_DIAG_DESC_MAX ? d->desc_len : USB_HOST_DIAG_DESC_MAX;
  memcpy(desc, d->desc, *desc_copied);
  return true;
}

bool usb_host_core_diag_report(uint32_t seq, uint8_t *instance, uint8_t *len, uint8_t *data) {
  if (seq >= diag_report_seq || diag_report_seq - seq > DIAG_REPORT_LOG) return false;
  diag_report_t *r = &diag_reports[seq % DIAG_REPORT_LOG];
  *instance = r->instance;
  *len = r->len;
  memcpy(data, r->data, sizeof(r->data));
  return true;
}

uint32_t usb_host_core_diag_report_seq(void) {
  return diag_report_seq;
}

/* Keyboards without a boot keyboard interface (typically a wireless keyboard
 * with a touchpad, whose receiver puts keyboard, mouse and media keys on one
 * interface, told apart by a report ID): finds the keyboard report in a HID
 * report descriptor. Only the boot report's own layout is accepted: 8
 * modifier bits, 1 reserved byte, 6 or more key codes. Returns the report ID
 * (0 = the reports carry no ID), or -1 if there is no such report. *keys is
 * set to the number of key codes. */
static int hid_find_keyboard_report(uint8_t const *d, uint16_t len, uint32_t *keys) {
  uint32_t page = 0, size = 0, count = 0, usage = 0, usage_min = 0, bits = 0;
  int id = 0, depth = 0;
  bool in_keyboard = false, modifiers = false;
  uint32_t i = 0;
  while (i < len) {
    uint8_t const item = d[i++];
    uint8_t const n = (item & 3) == 3 ? 4 : (item & 3);
    if (item == 0xFE || i + n > len) return -1; /* long item / cut short */
    uint32_t v = 0;
    for (uint8_t k = 0; k < n; k++) v |= (uint32_t)d[i + k] << (8 * k);
    i += n;
    switch (item & 0xFC) {
      case 0x04: page = v; break;
      case 0x74: size = v; break;
      case 0x94: count = v; break;
      case 0x84: id = (int)(v & 0xFF); bits = 0; modifiers = false; break;
      case 0xA4: case 0xB4: return -1; /* Push/Pop: not supported */
      case 0x08: usage = v; break;
      case 0x18: usage_min = v; break;
      case 0xA0: /* Collection */
        if (depth++ == 0) in_keyboard = page == 0x01 && (usage == 0x06 || usage == 0x07);
        usage = usage_min = 0;
        break;
      case 0xC0: /* End Collection */
        if (--depth <= 0) { depth = 0; in_keyboard = false; }
        usage = usage_min = 0;
        break;
      case 0x80: /* Input; v bit 0 = constant, bit 1 = variable (not array) */
        if (in_keyboard && page == 0x07) {
          if (bits == 0 && size == 1 && count == 8 && usage_min == 0xE0 && (v & 3) == 2) {
            modifiers = true;
          } else if (modifiers && bits == 16 && size == 8 && count >= 6 && (v & 3) == 0) {
            *keys = count;
            return id;
          }
        }
        bits += size * count;
        usage = usage_min = 0;
        break;
      case 0x90: case 0xB0: /* Output, Feature */
        usage = usage_min = 0;
        break;
      default: break;
    }
  }
  return -1;
}

/* hid_find_keyboard_report() result of each mounted interface; -1 for boot
 * interfaces, which don't need it. */
static int16_t hid_keyboard_id[CFG_TUH_HID];

/* A report ID makes the keyboard report 9 bytes, which an endpoint with an
 * 8-byte packet size sends as two packets; TinyUSB hands over each packet as
 * a report of its own. The first one is kept here until the rest arrives. */
static uint8_t hid_keyboard_part[CFG_TUH_HID][8];
static uint8_t hid_keyboard_rest[CFG_TUH_HID];    /* size of the 2nd packet */
static bool hid_keyboard_waiting[CFG_TUH_HID];    /* 1st received, 2nd not yet */

/* The 8-byte boot-layout keyboard report inside a received report, or NULL if
 * it isn't one (or its second packet is still to come). Call it exactly once
 * per received report. */
static uint8_t const *hid_keyboard_report(uint8_t dev_addr, uint8_t instance,
                                          uint8_t const *report, uint16_t len) {
  if (tuh_hid_interface_protocol(dev_addr, instance) == HID_ITF_PROTOCOL_KEYBOARD) {
    return len >= 8 ? report : NULL;
  }
  if (instance >= CFG_TUH_HID || hid_keyboard_id[instance] < 0) return NULL;
  if (hid_keyboard_id[instance] == 0) return len >= 8 ? report : NULL;

  uint8_t *part = hid_keyboard_part[instance];
  bool const waiting = hid_keyboard_waiting[instance];
  hid_keyboard_waiting[instance] = false;
  if (waiting && len == hid_keyboard_rest[instance]) {
    part[7] = report[0]; /* the 6th key */
    return part;
  }
  if (len < 8 || report[0] != hid_keyboard_id[instance]) return NULL;
  if (len > 8) return report + 1;
  memcpy(part, report + 1, 7);
  hid_keyboard_waiting[instance] = true;
  return NULL;
}

void tuh_hid_mount_cb(uint8_t dev_addr, uint8_t instance, uint8_t const *desc_report, uint16_t desc_len) {
  if (instance < CFG_TUH_HID) {
    uint32_t keys = 6;
    hid_keyboard_id[instance] =
        desc_report && tuh_hid_interface_protocol(dev_addr, instance) == HID_ITF_PROTOCOL_NONE
            ? hid_find_keyboard_report(desc_report, desc_len, &keys) : -1;
    /* ID + modifiers + reserved + keys, less the 8 bytes of the 1st packet */
    hid_keyboard_rest[instance] = keys < 13 ? (uint8_t)(keys - 5) : 8;
    hid_keyboard_waiting[instance] = false;
    diag_hid_itf_t *d = &diag_hid[instance];
    d->used = 1;
    d->dev_addr = dev_addr;
    d->itf_protocol = tuh_hid_interface_protocol(dev_addr, instance);
    d->protocol_mode = tuh_hid_get_protocol(dev_addr, instance);
    /* desc_report is NULL if the descriptor didn't fit TinyUSB's buffer */
    d->desc_len = desc_report ? desc_len : 0;
    d->report_count = 0;
    memcpy(d->desc, desc_report, d->desc_len < sizeof(d->desc) ? d->desc_len : sizeof(d->desc));
  }
  tuh_hid_receive_report(dev_addr, instance);
}

void tuh_hid_umount_cb(uint8_t dev_addr, uint8_t instance) {
  (void)dev_addr;
  if (instance < CFG_TUH_HID) {
    diag_hid[instance].used = 0;
    /* Unplugged with a key down: no release report will ever come. */
    memset(usb_hid_reports[instance], 0, 8);
  }
}

void tuh_hid_report_received_cb(uint8_t dev_addr, uint8_t instance, uint8_t const *report, uint16_t len) {
  diag_log_report(instance, report, len);
  /* kbd[2] == 1: ErrorRollOver (too many keys held) — keep the current
   * state. */
  uint8_t const *kbd = hid_keyboard_report(dev_addr, instance, report, len);
  if (kbd && instance < CFG_TUH_HID && kbd[2] != 0x01) {
    memcpy(usb_hid_reports[instance], kbd, 8);
  }
  tuh_hid_receive_report(dev_addr, instance);
}

/* Second keyboard source (2026-11-29): Bluetooth keyboards (Pico 2 W —
 * mp/bt_keyboard.py via usb_host.inject_report(), src/modbt_classic.c
 * directly) store their latest 8-byte boot report here. Both sources are
 * level-based (a report is "what is held now"), so
 * usb_host_core_get_hid_report() simply merges them: modifiers OR'ed,
 * key codes from the USB keyboard(s) first, then the Bluetooth keyboard's
 * that aren't already there, up to the report's 6 slots. Every reader
 * (msx_keymap.apply_hid_report(), the menus' key polling in
 * modmsx_ui.c, the GUI+key hotkeys in msx_app.py) therefore sees both
 * keyboards without any change of its own. */
static uint8_t ext_hid_report[8] = {0};
static uint8_t merged_hid_report[8] = {0};

void usb_host_core_inject_report(const uint8_t *r) {
  /* ErrorRollOver (too many keys held): keep the current state. */
  if (r[2] == 0x01) {
    return;
  }
  memcpy(ext_hid_report, r, 8);
}

/* Adds report r to m, which already holds n keys; returns the new count. */
static int merge_hid_report(uint8_t *m, int n, const uint8_t *r) {
  m[0] |= r[0];
  for (int i = 2; i < 8 && n < 6; i++) {
    uint8_t k = r[i];
    if (k < 0x04) {
      continue;   /* 0 = none, 1-3 = error codes */
    }
    bool dup = false;
    for (int j = 0; j < n; j++) {
      if (m[2 + j] == k) {
        dup = true;
        break;
      }
    }
    if (!dup) {
      m[2 + n++] = k;
    }
  }
  return n;
}

const uint8_t *usb_host_core_get_hid_report(void) {
  uint8_t *m = merged_hid_report;
  int n = 0;
  memset(m, 0, 8);
  for (int i = 0; i < CFG_TUH_HID; i++) {
    n = merge_hid_report(m, n, usb_hid_reports[i]);
  }
  merge_hid_report(m, n, ext_hid_report);
  return m;
}

#if defined(MSX_BOARD_PIZERO) || defined(MSX_USE_PIO_USB_HOST)
/* Drives pio_usb's 1ms SOF/keepalive/transfer tick ourselves — see the
 * skip_alarm_pool comment in usb_host_core_init_pizero() for why this
 * exists instead of letting the library create its own internal timer.
 *
 * 2026-10-11: this helper (tick counter + alarm handler + the debug
 * query below) is shared verbatim by pico2's optional PIO-USB build
 * variant (usb_host_core_init_pico2_piousb(), further down) — the
 * mechanism is pio_usb-library-level, not board-specific. Only the pin/
 * PIO-instance choice differs per board/variant, in each board's own
 * usb_host_core_init_*() function.
 *
 * 2026-09-27/28 real-hardware finding: this was originally driven via
 * pico_time's alarm_pool API (add_repeating_timer_us(), and before that
 * pio_usb's own internal alarm_pool_create()) — every alarm_pool_
 * create*() call, direct or lazily-created default, unconditionally
 * does `pool->lock = spin_lock_instance(next_striped_spin_lock_num())`
 * (pico_time/time.c), a lock drawn from the same shared 8-wide striped
 * pool used by unrelated subsystems firmware-wide (the same class of
 * hazard as disp_dvi.c's own striped-spinlock finding). Bypassing
 * alarm_pool entirely and driving this from the lower-level
 * hardware_alarm_* API instead (hardware/timer.h) — a self-rearming
 * one-shot alarm, claimed via hardware_alarm_claim_unused(), a one-time
 * claim-bitmap check with no runtime spinlock at all — removes that
 * hazard category outright, a genuine hardening kept regardless of what
 * turned out to actually be causing the crash chased during this same
 * investigation (see usb_host_core_init_pizero()'s own closing note).
 *
 * This handler deliberately does ONLY pio_usb_host_frame() (the one
 * thing pio_usb's own docs say must happen every 1ms, see pio_usb.h) —
 * NOT tuh_task(), which is polled instead from ordinary (non-interrupt)
 * context, once per game frame, via mp/main.py's poll_keyboard() /
 * usb_host.task(). Keeping tuh_task() (actual enumeration/control-
 * transfer processing) out of a 1kHz ISR is both safer and cheaper on
 * CPU budget than polling it that often when ~60Hz is plenty for
 * keyboard responsiveness. */
static volatile uint32_t pio_usb_sof_tick_count = 0;
static int pio_usb_sof_alarm_num = -1;
static absolute_time_t pio_usb_sof_next;

/* 2026-11-12 (ported from the sibling PB-1000 project's real-hardware
 * fix): the next frame is timed from the previous target, not from the
 * end of this one, so SOFs stay exactly 1ms apart however long the
 * frame's transactions took. Previously the interval was always >1ms and
 * jittered by the interrupt latency; a USB hub treats that drift as
 * end-of-frame traffic (babble) and disables the port, so a keyboard
 * behind a hub stopped responding partway through. Devices without a
 * crystal also trim their clock to the SOF interval. The alarm fires
 * PIO_USB_SOF_LEAD_US early and the handler waits for the exact
 * microsecond, absorbing interrupt latency. */
#define PIO_USB_SOF_LEAD_US 20

static void pio_usb_sof_arm(uint alarm_num) {
  hardware_alarm_set_target(alarm_num,
      from_us_since_boot(to_us_since_boot(pio_usb_sof_next) - PIO_USB_SOF_LEAD_US));
}

static void __not_in_flash_func(pio_usb_sof_alarm_handler)(uint alarm_num) {
  while (!time_reached(pio_usb_sof_next)) {
    tight_loop_contents();
  }
  pio_usb_sof_tick_count++;
  pio_usb_host_frame();
  pio_usb_sof_next = delayed_by_us(pio_usb_sof_next, 1000);
  if (hardware_alarm_set_target(alarm_num,
          from_us_since_boot(to_us_since_boot(pio_usb_sof_next) - PIO_USB_SOF_LEAD_US))) {
    /* Target already passed: restart the cadence from now. */
    pio_usb_sof_next = delayed_by_us(get_absolute_time(), 1000);
    pio_usb_sof_arm(alarm_num);
  }
}

#ifdef MSX_BOARD_PIZERO
/* PIO-USB D+ pin (D- is always +1). 28 = the board's own PIO-USB Type-C
 * connector; "bldfrm_msx.sh pizero gp22" passes 22 for a USB-A connector
 * wired to header pins 15/16 (GP22/GP23), e.g. on a Pi Zero HAT. */
#ifndef MSX_PIO_USB_DP_PIN
#define MSX_PIO_USB_DP_PIN 28
#endif

/* Boot-time port selection (usb_host.set_pins()): D+ pin of each PIO-USB
 * root port, D- = D+ + 1. The build-time default is only the starting
 * value. The second port (0 = unused) shares the first one's PIO block,
 * state machines and DMA channel: pio_usb re-points them at each connected
 * port in turn, every 1ms frame. */
static uint8_t pio_usb_dp_pins[2] = {MSX_PIO_USB_DP_PIN, 0};
static bool pio_usb_started = false;

bool usb_host_core_set_pins(uint8_t dp, uint8_t dp2) {
  if (pio_usb_started) return false;
  pio_usb_dp_pins[0] = dp;
  pio_usb_dp_pins[1] = dp2;
  return true;
}

bool usb_host_core_port_info(uint8_t idx, uint8_t *dp, bool *connected,
                             bool *suspended, bool *fullspeed) {
  if (idx >= PIO_USB_ROOT_PORT_CNT) return false;
  root_port_t *root = PIO_USB_ROOT_PORT(idx);
  if (!root->initialized) return false;
  *dp = root->pin_dp;
  *connected = root->connected;
  *suspended = root->suspended;
  *fullspeed = root->is_fullspeed;
  return true;
}

/* Waveshare RP2350-PiZero: the USB-host connector (GPIO28/29) is wired
 * as a PIO-USB port, not RP2350's native USB host controller — see
 * board_config.py's USB_HOST_DP_PIN comment and
 * src/usb_host/pio_usb/PROVENANCE.md (Phase 4,
 * 調査用/RP2350-PiZero_USBキーボード対応調査.md). Deliberately does
 * NOT call set_sys_clock_khz() here, unlike the native-controller path
 * below: clk_sys must stay at whatever onboard DVI set it to (252MHz,
 * disp_dvi.c) — pio_usb_host_init() (src/usb_host/pio_usb/pio_usb_host.c)
 * computes its own PIO clock dividers dynamically from clock_get_hz
 * (clk_sys) at call time rather than requiring a specific fixed
 * frequency — confirmed working on real hardware (keyboard input
 * enumerates and delivers HID reports correctly at 252MHz).
 *
 * 2026-09-28 postscript: the striped-spinlock hardening above (hardware_
 * alarm_* instead of alarm_pool) and the stdio_uart_init() removal are
 * both genuine fixes for real hazards, kept for that reason — but the
 * reproducible "Hard assert" that motivated a full day chasing both of
 * them turned out to be neither: it was ports/rp2/uart.c's mp_uart_init()
 * (MICROPY_HW_ENABLE_UART_REPL's own UART0 IRQ handler) colliding with
 * machine.UART(0, ...) construction in mp/main.py's init_usb() —
 * irq_set_exclusive_handler()'s own hard_assert on a genuinely already-
 * claimed IRQ, num=33 (UART0_IRQ), traced via a temporary override of
 * hard_assertion_failure() printing __builtin_return_address(). The
 * actual reason it took so long to find: real-hardware testing that day
 * was against a stale, never-refreshed on-device copy of this project's
 * mp/main.py (deployed under the name main_msx.py, with no automated
 * sync step between editing the source and re-testing) — every C-side
 * fix was correctly deployed and tested each time (a fresh .uf2 flash
 * each time), but Python-side changes to main.py's pizero branches
 * (skipping boost_peri_clock()/the UART re-sync/start_bg_timer() on
 * pizero) never reached the device until that was noticed and fixed. */
static void usb_host_core_init_pizero(void) {
  /* 2026-09-27 real-hardware finding: stdio_uart_init() (pico-sdk's own
   * low-level UART setup, called here in the native-controller path
   * below because THAT path also reinitializes clk_sys and needs the
   * UART's baud divisor recomputed to match) reinitializes the same
   * physical UART0 hardware pizero's REPL is already actively using —
   * but pizero's REPL is driven entirely through MicroPython's OWN UART
   * driver (MICROPY_HW_ENABLE_UART_REPL). Calling pico-sdk's
   * stdio_uart_init() on top of that, mid-connection, corrupts whatever
   * is currently in flight over the SAME physical UART — confirmed on
   * real hardware. This project never changes clk_sys for USB on
   * pizero (unlike the native-controller path), so there is no baud
   * divisor to fix up here in the first place — just don't call it. */

  pio_usb_configuration_t pio_cfg = PIO_USB_DEFAULT_CONFIG;
  pio_cfg.pin_dp = pio_usb_dp_pins[0];  /* D- = +1 */
  pio_cfg.pio_tx_num = 1;  /* pio1 — pio0 is fully committed to onboard DVI,
                            * see disp_dvi.c; this library needs a whole PIO
                            * block (3 of 4 state machines) to itself. */
  pio_cfg.sm_tx = 0;
  pio_cfg.pio_rx_num = 1;
  pio_cfg.sm_rx = 1;
  pio_cfg.sm_eop = 2;
  /* Highest DMA channel (RP2350 has 16, 0-15), claimed via
   * dma_claim_mask() inside pio_usb.c — deliberately far from DVI's own
   * dma_claim_unused_channel(true) calls (which hand out the lowest free
   * channels first, currently 6 of them) so the two can never collide
   * regardless of which subsystem happens to initialize first. */
  pio_cfg.tx_ch = 15;

  /* 2026-09-27 real-hardware finding #1: pio_usb_host_init() (pio_usb_
   * host.c) unconditionally does `alarm_pool_create(2, 1)` for its own
   * internal 1ms SOF timer whenever pio_cfg.alarm_pool is left NULL (the
   * default — see PIO_USB_DEFAULT_CONFIG) — hardware alarm #2, hardcoded.
   * MicroPython's rp2 port ALSO permanently claims hardware alarm #2 at
   * boot for its own internal soft-timer/scheduler
   * (MICROPY_HW_SOFT_TIMER_ALARM_NUM, ports/rp2/mpconfigport.h) —
   * unconditionally, before any Python code runs. The two claims
   * collided: hw_claim_or_assert's "already claimed" panic, seen on real
   * hardware as a bare "Hard assert" with no further text (this port's
   * panic handler doesn't surface hard_assert()'s formatted message,
   * only the literal string passed to the top-level panic() — the real
   * cause needed source inspection, not the crash output).
   *
   * 2026-09-27/28 real-hardware findings #2 and #3: supplying our own
   * pool, then later driving pio_usb_host_frame() via pico_time's
   * add_repeating_timer_us()/_ms() instead, each independently ran into
   * a same-core self-deadlock/hard_assert once real hardware exercised
   * them (see pio_usb_sof_alarm_handler()'s own comment above — every
   * alarm_pool_create*() call, direct or lazily-created default, draws
   * its lock from the same shared striped spinlock pool, which is what
   * actually causes this class of hazard, not which hardware alarm
   * number gets used). Fixed for good by bypassing alarm_pool entirely
   * — see that comment for the real mechanism (hardware_alarm_* direct,
   * claimed below). */
  pio_cfg.skip_alarm_pool = true;

  if (!tuh_configure(1, TUH_CFGID_RPI_PIO_USB_CONFIGURATION, &pio_cfg)) {
    DEBUG_PRINTF("[USB Host] ERROR: tuh_configure (PIO-USB) failed!\n");
    return;
  }
  if (!tuh_init(1)) {
    DEBUG_PRINTF("[USB Host] ERROR: tuh_init failed!\n");
    return;
  }

  pio_usb_started = true;
  /* Second root port. No tuh_init() for it: TinyUSB takes the port number
   * from each attach event (first port's rhport + 1). */
  if (pio_usb_dp_pins[1] != 0 &&
      pio_usb_host_add_port(pio_usb_dp_pins[1], PIO_USB_PINOUT_DPDM) != 0) {
    DEBUG_PRINTF("[USB Host] ERROR: second PIO-USB port not added\n");
  }

  pio_usb_sof_alarm_num = hardware_alarm_claim_unused(true);
  hardware_alarm_set_callback(pio_usb_sof_alarm_num, pio_usb_sof_alarm_handler);
  pio_usb_sof_next = delayed_by_us(get_absolute_time(), 1000);
  pio_usb_sof_arm((uint)pio_usb_sof_alarm_num);
}
#endif /* MSX_BOARD_PIZERO */

#ifdef MSX_USE_PIO_USB_HOST
/* Pico 2 (main board) optional PIO-USB build variant — bldfrm_msx.sh's
 * "pico2_piousb" target. Pico 2's USB-host port is normally wired to
 * RP2350's native USB host controller (see the plain "#else" path in
 * usb_host_core_init() below), which this variant deliberately does NOT
 * use: a second, separate USB connector is instead wired to a free GPIO
 * pair (GP4=D+, GP5=D-, 22Ω series resistors, no external pull-up/down —
 * see 調査用/RP2350-PiZero_USBキーボード対応調査.md's 2026-10-11 addendum
 * for the cross-project wiring notes this is based on), freeing the
 * native USB controller entirely for a CDC REPL (mpremote over USB-C
 * directly, replacing the external USB-UART adapter this project used
 * before — see micropython_msx.cmake's MICROPY_HW_USB_CDC condition and
 * mp/boot.py's usb_host.is_pio_usb() check).
 *
 * Ported 2026-10-11 from a sibling project (PB-1000 emulator)'s own
 * working Pico 2 + PIO-USB + native-CDC port, itself originally based on
 * this project's pizero PIO-USB work — see the same addendum above for
 * the full knowledge-sharing trail. Structurally this is
 * usb_host_core_init_pizero() with only the pin/PIO-instance choice
 * changed (GP4/pio0 instead of GP28/pio1 — pio0 is completely unused on
 * a pico2 build, unlike pizero where it's committed to onboard DVI); the
 * skip_alarm_pool requirement, the hardware_alarm_*-driven SOF tick, and
 * every other real-hardware finding documented on that function apply
 * identically here and are not repeated. Does NOT call
 * set_sys_clock_khz()/stdio_uart_init() for the same reason pizero's
 * version doesn't: pio_usb_host_init() computes its PIO clock dividers
 * dynamically from clk_sys at call time, so pico2's normal 250MHz
 * (board_config.py's SYS_CLOCK_HZ) needs no adjustment for USB timing,
 * and there is no UART0 REPL active on this variant to corrupt (CDC
 * REPL only — see above). Not yet real-hardware verified on this
 * project's own pico2 board as of this commit; see the addendum for
 * what IS independently confirmed (PB-1000's own Pico 2 build, same
 * library/pins/approach, different codebase).
 */
static void usb_host_core_init_pico2_piousb(void) {
  pio_usb_configuration_t pio_cfg = PIO_USB_DEFAULT_CONFIG;
  pio_cfg.pin_dp = 4;      /* GP4; D- = +1 = GP5 */
  pio_cfg.pio_tx_num = 0;  /* pio0 — unused elsewhere on a pico2 build */
  pio_cfg.sm_tx = 0;
  pio_cfg.pio_rx_num = 0;
  pio_cfg.sm_rx = 1;
  pio_cfg.sm_eop = 2;
  pio_cfg.tx_ch = 15;      /* highest DMA channel — see
                            * usb_host_core_init_pizero()'s own comment
                            * on why (defensive, avoids collision with
                            * anything else that claims low channel
                            * numbers first). */
  pio_cfg.skip_alarm_pool = true;  /* mandatory — see
                                    * usb_host_core_init_pizero()'s
                                    * finding #1/#2/#3 comment. */

  if (!tuh_configure(1, TUH_CFGID_RPI_PIO_USB_CONFIGURATION, &pio_cfg)) {
    DEBUG_PRINTF("[USB Host] ERROR: tuh_configure (PIO-USB) failed!\n");
    return;
  }
  if (!tuh_init(1)) {
    DEBUG_PRINTF("[USB Host] ERROR: tuh_init failed!\n");
    return;
  }

  pio_usb_sof_alarm_num = hardware_alarm_claim_unused(true);
  hardware_alarm_set_callback(pio_usb_sof_alarm_num, pio_usb_sof_alarm_handler);
  pio_usb_sof_next = delayed_by_us(get_absolute_time(), 1000);
  pio_usb_sof_arm((uint)pio_usb_sof_alarm_num);
}
#endif /* MSX_USE_PIO_USB_HOST */

/* Real-hardware bring-up diagnostic — lets Python poll core0/PIO-USB
 * root-port liveness (msx.dvi_debug()'s own sibling, same rationale —
 * see disp_dvi.c). Exposed as usb_host.debug(). Kept as a permanent,
 * low-cost tool rather than removed, matching this project's established
 * pattern for this class of hard-won bring-up diagnostics.
 *
 * Still inside the outer "#if defined(MSX_BOARD_PIZERO) ||
 * defined(MSX_USE_PIO_USB_HOST)" guard opened near the top of this tick-
 * counter/alarm-handler section (not reopened here — pio_usb_sof_tick_
 * count/PIO_USB_ROOT_PORT below are only declared/available inside that
 * same guard). */
extern void hcd_diag_get_counts(uint32_t out[5]);
extern void hcd_diag_get_setup_info(uint32_t out[4]);
extern uint32_t hcd_diag_get_setup_log(uint8_t out[16][9]);
extern uint32_t hcd_diag_get_ep0_log(uint32_t out[8]);

/* The root port to report on: the first one with a device, else port 0. */
static root_port_t *debug_root_port(void) {
  for (int i = 0; i < PIO_USB_ROOT_PORT_CNT; i++) {
    root_port_t *root = PIO_USB_ROOT_PORT(i);
    if (root->initialized && root->connected) return root;
  }
  return PIO_USB_ROOT_PORT(0);
}

void usb_host_core_debug(uint32_t out[9]) {
  root_port_t *root = debug_root_port();
  out[0] = pio_usb_sof_tick_count;
  out[1] = root->connected;
  out[2] = root->suspended;
  out[3] = root->ints;
  hcd_diag_get_counts(&out[4]);
}

void usb_host_core_debug_setup(uint32_t out[5]) {
  hcd_diag_get_setup_info(out);
  out[4] = debug_root_port()->is_fullspeed;
}

uint32_t usb_host_core_debug_setup_log(uint8_t out[16][9]) {
  return hcd_diag_get_setup_log(out);
}

uint32_t usb_host_core_debug_ep0_log(uint32_t out[8]) {
  return hcd_diag_get_ep0_log(out);
}
#endif /* MSX_BOARD_PIZERO || MSX_USE_PIO_USB_HOST (opened near this
          section's start, around pio_usb_sof_tick_count's declaration) */

void usb_host_core_init(void) {
#if defined(MSX_BOARD_PIZERO) || defined(MSX_USE_PIO_USB_HOST)
  /* The host keeps running across a soft reset. Starting it again would
   * claim a second alarm and send every SOF twice. */
  if (pio_usb_sof_alarm_num >= 0) return;
#endif
#ifdef MSX_BOARD_PIZERO
  usb_host_core_init_pizero();
  return;
#elif defined(MSX_USE_PIO_USB_HOST)
  usb_host_core_init_pico2_piousb();
  return;
#else
  /* clk_sys must be a clean multiple of 12 MHz for the USB SIE's
   * full-speed bit timing. 144 MHz (12*12) is a conservative common
   * choice, but caps CPU-bound emulation speed hard while USB host mode
   * is active (it's always active here, for the keyboard). 240 MHz
   * (12*20) is another standard, well-supported multiple that gets
   * closer to this board's normal 250 MHz operating clock. */
  set_sys_clock_khz(240000, true);
  sleep_ms(10);
  stdio_uart_init();

  gc_info_t gcstate;
  gc_info(&gcstate);
//  DEBUG_PRINTF("[USB Host] Native Init: free=%u used=%u sysclk=%u MHz\n",
//               (unsigned)gcstate.free, (unsigned)gcstate.used,
//               (unsigned)(clock_get_hz(clk_sys) / 1000000));

  if (!tuh_init(0)) {
    DEBUG_PRINTF("[USB Host] ERROR: tuh_init failed!\n");
    return;
  }
#endif
}

void usb_host_core_task(void) {
  tuh_task();
}

void usb_host_core_start_bg_timer(int interval_ms) {
  if (usb_bg_timer_active) return;
  if (interval_ms < 1) interval_ms = 8;
  add_repeating_timer_ms(-interval_ms, usb_bg_timer_callback, NULL, &usb_bg_timer);
  usb_bg_timer_active = true;
}

void usb_host_core_stop_bg_timer(void) {
  if (!usb_bg_timer_active) return;
  cancel_repeating_timer(&usb_bg_timer);
  usb_bg_timer_active = false;
}

/* 2026-11-12: see usb_host_core.h. Two steps, because pio_usb_host_frame()
 * checks for a new connection *before* dispatching ints, and the HCD glue
 * handles ATTACH before REMOVE within one dispatch: first only raise
 * DISCONNECT (root stays "connected", so the next frame posts just
 * HCD_EVENT_DEVICE_REMOVE), then, a few frames later, mark the root
 * disconnected so the following frame sees the idle line again and posts
 * HCD_EVENT_DEVICE_ATTACH — TinyUSB then bus-resets and enumerates the
 * hub/keyboard from scratch (events are consumed by tuh_task(), which the
 * menu/game loops already poll). Real hardware: a keyboard behind a hub
 * died after every Mega ROM copy to flash. */
void usb_host_core_force_reconnect(void) {
#if defined(MSX_BOARD_PIZERO) || defined(MSX_USE_PIO_USB_HOST)
  for (int i = 0; i < PIO_USB_ROOT_PORT_CNT; i++) {
    root_port_t *root = PIO_USB_ROOT_PORT(i);
    if (!root->initialized || !root->connected) continue;
    uint32_t s = save_and_disable_interrupts();
    root->ints |= PIO_USB_INTS_DISCONNECT_BITS;
    restore_interrupts(s);
    sleep_ms(3);
    s = save_and_disable_interrupts();
    root->connected = false;
    root->suspended = true;
    restore_interrupts(s);
  }
#endif
}
