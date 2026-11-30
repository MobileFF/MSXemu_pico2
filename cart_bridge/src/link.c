#include "link.h"

#include <stdarg.h>
#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/stdio_usb.h"
#include "pico/stdio/driver.h"
#include "hardware/uart.h"
#include "hardware/gpio.h"

/* ---- USB CDC ------------------------------------------------------------
 * Goes through the SDK's stdio_usb driver, but calls its out_chars hook
 * directly so binary payloads skip stdio's LF -> CRLF translation. */
static int usb_getc(uint32_t timeout_us) {
    int c = getchar_timeout_us(timeout_us);
    return c == PICO_ERROR_TIMEOUT ? -1 : c;
}

static void usb_write(const void *buf, size_t len) {
    stdio_usb.out_chars((const char *)buf, (int)len);
    stdio_usb.out_flush();
}

const link_t link_usb = { "usb", usb_getc, usb_write };

/* ---- UART1 (emulator link) -------------------------------------------- */
static int uart_getc_t(uint32_t timeout_us) {
    if (!uart_is_readable_within_us(uart1, timeout_us)) return -1;
    return uart_getc(uart1);
}

static void uart_write(const void *buf, size_t len) {
    uart_write_blocking(uart1, (const uint8_t *)buf, len);
}

const link_t link_uart = { "uart", uart_getc_t, uart_write };

void link_init(void) {
    stdio_usb_init();
    uart_init(uart1, LINK_UART_BAUD);
    gpio_set_function(LINK_UART_TX, GPIO_FUNC_UART);
    gpio_set_function(LINK_UART_RX, GPIO_FUNC_UART);
    gpio_pull_up(LINK_UART_RX);      /* idle high when the emulator is not wired */
}

void link_printf(const link_t *l, const char *fmt, ...) {
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof buf) n = sizeof buf - 1;
    l->write(buf, (size_t)n);
}
