#ifndef CART_BRIDGE_LINK_H
#define CART_BRIDGE_LINK_H

#include <stdint.h>
#include <stddef.h>

/* A byte stream to a host: USB CDC (PC, plan 1) or UART1 on GP20/GP21
 * (emulator, plan 2). Both speak the same protocol (doc/cart_bridge.md §5);
 * a reply always goes back over the link the command came in on. */
typedef struct link {
    const char *name;
    int  (*getc)(uint32_t timeout_us);           /* <0 on timeout */
    void (*write)(const void *buf, size_t len);
} link_t;

#define LINK_UART_BAUD 2000000u
#define LINK_UART_TX   20
#define LINK_UART_RX   21

extern const link_t link_usb;
extern const link_t link_uart;

void link_init(void);
void link_printf(const link_t *l, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#endif
