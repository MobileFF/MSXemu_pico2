/* cart_bridge: reads MSX ROM cartridges through a KZ80-MSXCTRG slot board
 * and sends the image to a PC (USB CDC, tools/cart_dump.py) or to the
 * emulator (UART1). Line-based command protocol: doc/cart_bridge.md §5. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

#include "pico/stdlib.h"
#include "bus.h"
#include "dump.h"
#include "link.h"

#define VERSION "1"

typedef struct {
    const link_t *link;
    char buf[96];
    int  len;
} line_t;

static void cmd_peek(const link_t *l, char *arg) {
    char *end;
    unsigned long addr = strtoul(arg, &end, 16);
    unsigned long len = strtoul(end, NULL, 0);
    if (len == 0) len = 16;
    if (len > 4096) len = 4096;
    for (unsigned long i = 0; i < len; i += 16) {
        char out[80];
        int n = snprintf(out, sizeof out, "# %04lX:", (addr + i) & 0xFFFF);
        for (unsigned long j = i; j < i + 16 && j < len; j++)
            n += snprintf(out + n, sizeof out - n, " %02X", bus_read((uint16_t)(addr + j)));
        snprintf(out + n, sizeof out - n, "\n");
        l->write(out, strlen(out));
    }
    link_printf(l, "OK\n");
}

static void cmd_poke(const link_t *l, char *arg) {
    char *end;
    unsigned long addr = strtoul(arg, &end, 16);
    unsigned long val = strtoul(end, NULL, 16);
    bus_write((uint16_t)addr, (uint8_t)val);
    link_printf(l, "OK\n");
}

static void handle(const link_t *l, char *line) {
    while (*line == ' ') line++;
    char *arg = line;
    while (*arg && *arg != ' ') arg++;
    if (*arg) *arg++ = 0;
    while (*arg == ' ') arg++;

    if (!*line) return;
    if (!strcasecmp(line, "INFO")) {
        link_printf(l, "OK cart_bridge %s slot=%c rd_ns=%lu\n", VERSION,
                    bus_get_slot() ? 'B' : 'A', (unsigned long)bus_get_read_ns());
    } else if (!strcasecmp(line, "SLOT")) {
        char c = (char)toupper((unsigned char)*arg);
        if (c != 'A' && c != 'B') { link_printf(l, "ERR SLOT A|B\n"); return; }
        bus_select_slot(c == 'B');
        link_printf(l, "OK\n");
    } else if (!strcasecmp(line, "RESET")) {
        bus_reset_cart();
        link_printf(l, "OK\n");
    } else if (!strcasecmp(line, "TIMING")) {
        unsigned long ns = strtoul(arg, NULL, 0);
        if (ns) bus_set_read_ns((uint32_t)ns);
        link_printf(l, "OK %lu\n", (unsigned long)bus_get_read_ns());
    } else if (!strcasecmp(line, "PEEK")) {
        cmd_peek(l, arg);
    } else if (!strcasecmp(line, "HOLD")) {
        if (!*arg || !strcasecmp(arg, "OFF")) {
            bus_release();
            link_printf(l, "OK released\n");
        } else {
            uint16_t a = (uint16_t)strtoul(arg, NULL, 16);
            uint8_t v = bus_hold(a);
            link_printf(l, "OK %04X=%02X /MREQ,/RD held low (HOLD OFF to release)\n", a, v);
        }
    } else if (!strcasecmp(line, "POKE")) {
        cmd_poke(l, arg);
    } else if (!strcasecmp(line, "PROBE") || !strcasecmp(line, "DUMP")) {
        int m = *arg ? dump_mapper_from_name(arg) : MAP_AUTO;
        if (m == -2) { link_printf(l, "ERR unknown mapper '%s'\n", arg); return; }
        dump_plan_t plan;
        if (dump_plan(l, m, &plan) != 0) return;
        if (toupper((unsigned char)line[0]) == 'P')
            link_printf(l, "OK %s %lu\n", dump_mapper_name(plan.mapper), (unsigned long)plan.size);
        else
            dump_send(l, &plan);
    } else {
        link_printf(l, "ERR unknown command '%s'\n", line);
    }
}

static void poll(line_t *ln) {
    int c;
    while ((c = ln->link->getc(0)) >= 0) {
        if (c == '\r' || c == '\n') {
            ln->buf[ln->len] = 0;
            if (ln->len) handle(ln->link, ln->buf);
            ln->len = 0;
        } else if (ln->len < (int)sizeof ln->buf - 1) {
            ln->buf[ln->len++] = (char)c;
        }
    }
}

int main(void) {
    link_init();
    bus_init();
    bus_reset_cart();

    line_t usb  = { &link_usb, {0}, 0 };
    line_t uart = { &link_uart, {0}, 0 };
    for (;;) {
        poll(&usb);
        poll(&uart);
        tight_loop_contents();
    }
}
