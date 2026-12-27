#ifndef USB_HOST_CORE_H
#define USB_HOST_CORE_H

#include <stdbool.h>
#include <stdint.h>


void usb_host_core_init(void);
void usb_host_core_task(void);
void usb_host_core_start_bg_timer(int interval_ms);
void usb_host_core_stop_bg_timer(void);

/* PIO-USB builds only (no-op otherwise): make TinyUSB drop and re-enumerate
 * whatever is on the root port. Call after a long run of flash erase/
 * program (interrupts off ~45ms per 4KB sector): the missing SOFs put the
 * bus into suspend, and a hub then keeps its downstream port disabled, so
 * a keyboard behind it stays dead. Blocks ~3ms. */
void usb_host_core_force_reconnect(void);

/* Returns pointer to the last received 8-byte HID keyboard report.
 * Layout: [modifier, reserved, keycode×6]  (USB HID boot protocol) */
const uint8_t *usb_host_core_get_hid_report(void);

/* Feed an 8-byte boot keyboard report from a second keyboard (Bluetooth,
 * 2026-11-29). Merged with the USB keyboard's by
 * usb_host_core_get_hid_report(); pass 8 zero bytes to release every key
 * this source holds. */
void usb_host_core_inject_report(const uint8_t *r);

/* Device / HID interface / raw report diagnostics (all builds), see
 * usb_host_core.c. diag_hid: false if slot idx is unused. diag_report:
 * false if report `seq` (a running number) is no longer in the log. */
#define USB_HOST_DIAG_HID_SLOTS 4      /* = CFG_TUH_HID */
#define USB_HOST_DIAG_DESC_MAX 128
#define USB_HOST_DIAG_REPORT_BYTES 16
void usb_host_core_diag_dev(uint32_t *mount, uint32_t *umount, uint16_t *vid, uint16_t *pid);
bool usb_host_core_diag_hid(uint8_t idx, uint8_t *dev_addr, uint8_t *itf_protocol,
                            uint8_t *protocol_mode, uint16_t *desc_len,
                            uint32_t *report_count, uint8_t *desc, uint16_t *desc_copied);
bool usb_host_core_diag_report(uint32_t seq, uint8_t *instance, uint8_t *len, uint8_t *data);
uint32_t usb_host_core_diag_report_seq(void);

#if defined(MSX_BOARD_PIZERO) || defined(MSX_USE_PIO_USB_HOST)
/* PIO-USB diagnostics (pizero and pico2's PIO-USB build); the tuple layouts
 * are documented at usb_host.debug()/debug3()/debug4()/setup_log() in
 * modusb_host.c. setup_log returns the entry count, ep0_log the running
 * total (at most the last 8 are copied). */
void usb_host_core_debug(uint32_t out[9]);
void usb_host_core_debug_setup(uint32_t out[5]);
uint32_t usb_host_core_debug_setup_log(uint8_t out[16][9]);
uint32_t usb_host_core_debug_ep0_log(uint32_t out[8]);
#endif

#ifdef MSX_BOARD_PIZERO
/* PIO-USB port selection (usb_host.set_pins()): D+ GPIO of the first and
 * optional second (0 = none) root port. Returns false once the host is
 * running. */
bool usb_host_core_set_pins(uint8_t dp, uint8_t dp2);
/* State of root port idx; false if that port is not in use. */
bool usb_host_core_port_info(uint8_t idx, uint8_t *dp, bool *connected,
                             bool *suspended, bool *fullspeed);
#endif

#endif
