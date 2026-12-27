/* PIO-USB event counters and control-transfer history behind
 * usb_host.debug()/debug3()/debug4()/setup_log(), ported from the sibling
 * PB-1000 project. They show how far enumeration got for a device that
 * never mounts (mp/test/usb_kbd_diag.py).
 *
 * Holds the state itself, so include it from exactly one .c file per
 * build: the HCD glue (hcd_pio_usb_pizero.c or hcd_pio_usb_pico2.c).
 * usb_host_core.c declares the hcd_diag_get_*() functions extern. */
#ifndef HCD_PIO_USB_DIAG_H
#define HCD_PIO_USB_DIAG_H

#include <string.h>
#include "pio_usb_ll.h"

#define HCD_DIAG_SETUP_LOG_LEN 16
#define HCD_DIAG_EP0_LOG_LEN 8

enum { HCD_DIAG_OK = 1, HCD_DIAG_STALL = 2, HCD_DIAG_ERROR = 3 };

static volatile uint32_t hcd_diag_attach, hcd_diag_detach;
static volatile uint32_t hcd_diag_complete, hcd_diag_stalled, hcd_diag_error;
static volatile uint32_t hcd_diag_reset, hcd_diag_reset_end;
static volatile uint32_t hcd_diag_setup_count, hcd_diag_ep0_count;
static uint8_t hcd_diag_setup_buf[HCD_DIAG_SETUP_LOG_LEN][9];
static uint32_t hcd_diag_ep0_buf[HCD_DIAG_EP0_LOG_LEN];

static inline void hcd_diag_setup(uint8_t dev_addr, uint8_t const setup[8]) {
  uint8_t *log = hcd_diag_setup_buf[hcd_diag_setup_count % HCD_DIAG_SETUP_LOG_LEN];
  log[0] = dev_addr;
  memcpy(&log[1], setup, 8);
  hcd_diag_setup_count++;
}

/* Called (from the SOF alarm interrupt) for each finished transfer. */
static inline void hcd_diag_xfer(uint32_t result, endpoint_t const *ep) {
  if (result == HCD_DIAG_OK) {
    hcd_diag_complete++;
  } else if (result == HCD_DIAG_STALL) {
    hcd_diag_stalled++;
  } else {
    hcd_diag_error++;
  }
  if ((ep->ep_num & 0x7F) == 0) {
    hcd_diag_ep0_buf[hcd_diag_ep0_count % HCD_DIAG_EP0_LOG_LEN] =
        (result << 28) | ((uint32_t)ep->ep_num << 16) |
        ((uint32_t)ep->data_id << 8) | ep->dev_addr;
    hcd_diag_ep0_count++;
  }
}

/* attach, detach, ep_complete, ep_stalled, ep_error */
void hcd_diag_get_counts(uint32_t out[5]) {
  out[0] = hcd_diag_attach;
  out[1] = hcd_diag_detach;
  out[2] = hcd_diag_complete;
  out[3] = hcd_diag_stalled;
  out[4] = hcd_diag_error;
}

/* setup packets sent, last one as (bmRequestType<<24)|(bRequest<<16)|wLength,
 * bus resets started, bus resets ended */
void hcd_diag_get_setup_info(uint32_t out[4]) {
  uint32_t n = hcd_diag_setup_count;
  uint8_t const *s = &hcd_diag_setup_buf[(n - 1) % HCD_DIAG_SETUP_LOG_LEN][1];
  out[0] = n;
  out[1] = n == 0 ? 0xFFFFFFFFu
                  : ((uint32_t)s[0] << 24) | ((uint32_t)s[1] << 16) |
                        ((uint32_t)s[7] << 8) | s[6];
  out[2] = hcd_diag_reset;
  out[3] = hcd_diag_reset_end;
}

/* Copies the logged setup packets, oldest first; returns how many. */
uint32_t hcd_diag_get_setup_log(uint8_t out[HCD_DIAG_SETUP_LOG_LEN][9]) {
  uint32_t n = hcd_diag_setup_count;
  uint32_t len = n < HCD_DIAG_SETUP_LOG_LEN ? n : HCD_DIAG_SETUP_LOG_LEN;
  for (uint32_t i = 0; i < len; i++) {
    memcpy(out[i], hcd_diag_setup_buf[(n - len + i) % HCD_DIAG_SETUP_LOG_LEN], 9);
  }
  return len;
}

/* Copies the last EP0 results, oldest first; returns the running total. */
uint32_t hcd_diag_get_ep0_log(uint32_t out[HCD_DIAG_EP0_LOG_LEN]) {
  uint32_t n = hcd_diag_ep0_count;
  uint32_t len = n < HCD_DIAG_EP0_LOG_LEN ? n : HCD_DIAG_EP0_LOG_LEN;
  for (uint32_t i = 0; i < len; i++) {
    out[i] = hcd_diag_ep0_buf[(n - len + i) % HCD_DIAG_EP0_LOG_LEN];
  }
  return n;
}

#endif
