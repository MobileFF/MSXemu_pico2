#ifndef CART_BRIDGE_BUS_H
#define CART_BRIDGE_BUS_H

#include <stdint.h>
#include <stdbool.h>

/* Pin map (see doc/cart_bridge.md §2).
 *
 *   GP0-7   D0-D7        bidirectional (5V-tolerant pads; no internal pulls)
 *   GP8-15  A0-A7        out
 *   GP16    A_HI latch   out — RCLK of a 74HC595 (3.3V supply) whose QA-QH
 *                        drive A8-A15. Its SER and SRCLK are wired to the A0
 *                        (GP8) and A1 (GP9) lines: the high address byte is
 *                        shifted in over those two lines while /RD and /WR
 *                        are high, so no extra pins are needed and the 595
 *                        only ever sees the Pico's 3.3V.
 *   GP17    /RD          out
 *   GP18    /WR          out
 *   GP19    CLK          out, ~3.58MHz PWM (optional)
 *   GP20/21 UART1 TX/RX  emulator link (see link.c)
 *   GP22    SLOT select  open drain onto J5 PA0/PA1/PA3/PA5/PA7:
 *                        low = pages 1-3 in slot 1 (SLOT-A; page 0 in slot
 *                        0 — PA0+PA1 low also arms the board's U5 latch,
 *                        which keeps slot select disabled after /RESET),
 *                        released = slot 3 (nothing; SLOT-B is slot 2)
 *   GP26    /MREQ        out (output only: GP26-28 are not 5V tolerant)
 *   GP27    /RESET       out
 *   GP28    translator /OE  out — for the FXMA108 option (doc §2.1b): held
 *                        high (disabled) until the bus pins are set up
 */
#define PIN_D0      0
#define PIN_A0      8
#define PIN_SER     8    /* = A0 line */
#define PIN_SRCLK   9    /* = A1 line */
#define PIN_LATCH   16
#define PIN_RD      17
#define PIN_WR      18
#define PIN_CLK     19
#define PIN_SLOT    22
#define PIN_MREQ    26
#define PIN_RESET   27
#define PIN_XLAT_OE 28

#define BUS_D_MASK  (0xFFu << PIN_D0)
#define BUS_A_MASK  (0xFFu << PIN_A0)

void    bus_init(void);
void    bus_reset_cart(void);           /* pulse /RESET, then let the cart settle */
void    bus_select_slot(int slot_b);     /* 0 = SLOT-A (slot 1), 1 = SLOT-B (slot 3) */
int     bus_get_slot(void);
uint8_t bus_read(uint16_t addr);
void    bus_write(uint16_t addr, uint8_t val);
void    bus_read_block(uint16_t addr, uint8_t *dst, uint32_t len);
void    bus_set_read_ns(uint32_t ns);    /* /RD low time (default 500ns) */
uint32_t bus_get_read_ns(void);
uint8_t bus_hold(uint16_t addr);        /* debug: keep /MREQ+/RD low at addr */
void    bus_release(void);

#endif
