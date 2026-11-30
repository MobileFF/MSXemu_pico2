/* Cartridge identification and dumping.
 *
 * Megarom detection writes test values to each supported mapper's bank
 * registers and watches which 8KB CPU window changes (§4 of
 * doc/cart_bridge.md). Size comes from mirroring: bank-select registers
 * ignore the unused high bits, so bank N+size/bank_size reads back the
 * same data as bank N. */
#include "dump.h"

#include <string.h>
#include <strings.h>

#include "pico/stdlib.h"
#include "bus.h"
#include "crc32.h"

#define KB8   0x2000u
#define KB16  0x4000u
#define MAX_BANKS 256u
#define CHUNK 4096u

static uint8_t home[0x10000];        /* the slot's whole 64KB view after reset */
static uint8_t chunk[CHUNK];
static uint8_t chunk2[CHUNK];
static uint32_t bank_crc[MAX_BANKS];

static const char *const names[MAP_COUNT] = {
    "plain", "ascii8", "ascii16", "konami", "konamiscc"
};

const char *dump_mapper_name(int m) {
    return (m >= 0 && m < MAP_COUNT) ? names[m] : "?";
}

int dump_mapper_from_name(const char *s) {
    if (!strcasecmp(s, "auto")) return MAP_AUTO;
    for (int i = 0; i < MAP_COUNT; i++)
        if (!strcasecmp(s, names[i])) return i;
    if (!strcasecmp(s, "scc")) return MAP_KONAMI_SCC;
    return -2;
}

/* ---- helpers --------------------------------------------------------- */

static bool last_window_const;       /* set by window_crc(): every byte equal */

static uint32_t window_crc(uint16_t addr, uint32_t len) {
    uint32_t crc = 0;
    bool same = true;
    uint8_t first = 0;
    for (uint32_t off = 0; off < len; off += CHUNK) {
        bus_read_block((uint16_t)(addr + off), chunk, CHUNK);
        if (off == 0) first = chunk[0];
        for (uint32_t i = 0; i < CHUNK && same; i++) same = chunk[i] == first;
        crc = crc32_update(crc, chunk, CHUNK);
    }
    last_window_const = same;
    return crc;
}

/* An absent page reads as all one value: 0xFF with the recommended D0-D7
 * pull-ups, or, without them, whatever the bus capacitance last held,
 * i.e. the previous byte read. Reads of a floating bus that are not
 * constant are caught as unstable by the double read in
 * read_home_stable() / read_chunk_verified(). */
static bool page_empty(int p) {
    const uint8_t *d = home + p * KB16;
    for (uint32_t i = 1; i < KB16; i++)
        if (d[i] != d[0]) return false;
    return true;
}

static bool page_eq(int a, int b) {
    return memcmp(home + a * KB16, home + b * KB16, KB16) == 0;
}

static void read_home(void) {
    bus_read_block(0x0000, home, sizeof home);
}

/* Re-read the home view until two passes agree (unstable bytes = a page
 * that is not really there, or a bad contact). Returns mismatching bytes. */
static uint32_t read_home_stable(const link_t *l) {
    read_home();
    uint32_t diff = 0;
    for (uint32_t off = 0; off < sizeof home; off += CHUNK) {
        bus_read_block((uint16_t)off, chunk, CHUNK);
        for (uint32_t i = 0; i < CHUNK; i++)
            if (chunk[i] != home[off + i]) diff++;
    }
    if (diff) link_printf(l, "# home view: %lu unstable bytes\n", (unsigned long)diff);
    return diff;
}

/* Does writing to `reg` switch `win`? Two different values are written so
 * a register that already held the first value is still noticed. A window
 * that only ever reads as one repeated byte is an empty (floating) area:
 * without pull-ups it echoes whatever the last real read left on the bus,
 * which differs between measurements, so it must not count as switching. */
static bool reg_switches(uint16_t reg, uint16_t win, uint32_t before, bool before_const) {
    bus_write(reg, 1);
    uint32_t c1 = window_crc(win, KB8);
    bool k1 = last_window_const;
    bus_write(reg, 2);
    uint32_t c2 = window_crc(win, KB8);
    bool k2 = last_window_const;
    if (before_const && k1 && k2) return false;
    return c1 != before || c2 != before || c1 != c2;
}

/* ---- detection ------------------------------------------------------- */

static int probe_mapper(const link_t *l) {
    uint32_t w[4], w2[4];
    bool wk[4];
    bus_reset_cart();
    for (int i = 0; i < 4; i++) {
        w[i] = window_crc((uint16_t)(0x4000 + i * KB8), KB8);
        wk[i] = last_window_const;
    }
    for (int i = 0; i < 4; i++) w2[i] = window_crc((uint16_t)(0x4000 + i * KB8), KB8);
    for (int i = 0; i < 4; i++) {
        if (w[i] != w2[i]) {
            link_printf(l, "# window %04X unstable — not a megarom test candidate\n",
                        0x4000 + i * KB8);
            return MAP_PLAIN;
        }
    }

    /* Order matters: each test only uses an address that the mappers not
     * yet ruled out ignore (see doc §4). */
    if (reg_switches(0x5000, 0x4000, w[0], wk[0])) { bus_reset_cart(); return MAP_KONAMI_SCC; }
    bus_reset_cart();
    if (reg_switches(0x8000, 0x8000, w[2], wk[2])) { bus_reset_cart(); return MAP_KONAMI; }
    bus_reset_cart();
    if (reg_switches(0x6800, 0x6000, w[1], wk[1])) {
        /* A loosely decoded ASCII16 cart (A11 ignored) also answers at
         * 0x6800, but then 0x4000-0x5FFF moves too. */
        uint32_t lo = window_crc(0x4000, KB8);
        bus_reset_cart();
        return lo == w[0] ? MAP_ASCII8 : MAP_ASCII16;
    }
    bus_reset_cart();
    if (reg_switches(0x7000, 0x8000, w[2], wk[2])) { bus_reset_cart(); return MAP_ASCII16; }
    bus_reset_cart();
    return MAP_PLAIN;
}

static int plan_plain(const link_t *l, dump_plan_t *plan) {
    bus_reset_cart();
    read_home_stable(l);

    bool empty[4];
    for (int p = 0; p < 4; p++) empty[p] = page_empty(p);

    bool inc[4] = { false, false, false, false };
    inc[1] = !empty[1];
    inc[2] = !empty[2] && !(inc[1] && page_eq(1, 2));
    inc[0] = !empty[0] && !(inc[1] && page_eq(0, 1)) && !(inc[2] && page_eq(0, 2));
    inc[3] = inc[0] && !empty[3] && !page_eq(3, 0) && !page_eq(3, 1) && !page_eq(3, 2);

    /* 16KB BASIC cart mirrored at 0x4000 and 0x8000: its program text is
     * addressed at 0x8000+, so keep both copies (emulator maps from 0x4000). */
    const uint8_t *h1 = home + KB16;
    if (inc[1] && !inc[2] && !empty[2] && h1[0] == 'A' && h1[1] == 'B' &&
        h1[2] == 0 && h1[3] == 0 && h1[9] >= 0x80)
        inc[2] = true;

    if (!inc[0] && !inc[1] && !inc[2]) {
        link_printf(l, "ERR no cartridge data found in slot %c\n", bus_get_slot() ? 'B' : 'A');
        return -1;
    }

    int start = inc[0] ? 0 : 1, end = 0;
    for (int p = 0; p < 4; p++) if (inc[p]) end = p;

    plan->mapper = MAP_PLAIN;
    plan->base = (uint16_t)(start * KB16);
    plan->fill_ff = 0;
    for (int p = start; p <= end; p++) if (!inc[p]) plan->fill_ff |= (uint8_t)(1u << p);
    plan->size = (uint32_t)(end - start + 1) * KB16;
    if (start == 1 && end == 1 && memcmp(h1, h1 + KB8, KB8) == 0) plan->size = KB8;

    link_printf(l, "# pages present:%s%s%s%s\n", inc[0] ? " 0000" : "", inc[1] ? " 4000" : "",
                inc[2] ? " 8000" : "", inc[3] ? " C000" : "");
    return 0;
}

static void mega_regs(int m, dump_plan_t *plan) {
    switch (m) {
    case MAP_KONAMI_SCC: plan->bank_size = KB8;  plan->reg = 0x7000; plan->win = 0x6000; break;
    case MAP_KONAMI:     plan->bank_size = KB8;  plan->reg = 0x6000; plan->win = 0x6000; break;
    case MAP_ASCII8:     plan->bank_size = KB8;  plan->reg = 0x6800; plan->win = 0x6000; break;
    default:             plan->bank_size = KB16; plan->reg = 0x7000; plan->win = 0x8000; break;
    }
}

static int plan_mega(const link_t *l, int m, dump_plan_t *plan) {
    plan->mapper = m;
    mega_regs(m, plan);
    bus_reset_cart();

    for (uint32_t n = 0; n < MAX_BANKS; n++) {
        bus_write(plan->reg, (uint8_t)n);
        bank_crc[n] = window_crc(plan->win, plan->bank_size);
        if ((n & 63) == 63) link_printf(l, "# scanning banks %lu/%u\n", (unsigned long)n + 1, MAX_BANKS);
    }

    uint32_t period = MAX_BANKS;
    for (uint32_t p = 1; p < MAX_BANKS; p <<= 1) {
        bool ok = true;
        for (uint32_t i = p; i < MAX_BANKS && ok; i++) ok = bank_crc[i] == bank_crc[i % p];
        if (ok) { period = p; break; }
    }
    if (period == MAX_BANKS) {
        /* No clean mirror (non-power-of-two ROM, or open bus above it):
         * drop trailing banks that read as blank. */
        memset(chunk, 0xFF, CHUNK);
        uint32_t ff = 0;
        for (uint32_t o = 0; o < plan->bank_size; o += CHUNK) ff = crc32_update(ff, chunk, CHUNK);
        memset(chunk, 0x00, CHUNK);
        uint32_t z = 0;
        for (uint32_t o = 0; o < plan->bank_size; o += CHUNK) z = crc32_update(z, chunk, CHUNK);
        while (period > 1 && (bank_crc[period - 1] == ff || bank_crc[period - 1] == z)) period--;
        link_printf(l, "# no mirror found; %lu banks before blank tail\n", (unsigned long)period);
    }
    if (period < 2) {
        link_printf(l, "ERR %s: bank register has no effect (wrong mapper?)\n", dump_mapper_name(m));
        return -1;
    }
    plan->size = period * plan->bank_size;
    bus_reset_cart();
    return 0;
}

int dump_plan(const link_t *l, int mapper, dump_plan_t *plan) {
    memset(plan, 0, sizeof *plan);
    if (mapper == MAP_AUTO) {
        mapper = probe_mapper(l);
        link_printf(l, "# detected mapper: %s\n", dump_mapper_name(mapper));
    }
    if (mapper == MAP_PLAIN) return plan_plain(l, plan);
    return plan_mega(l, mapper, plan);
}

/* ---- transfer -------------------------------------------------------- */

static int cur_bank = -1;

static void read_image(const dump_plan_t *plan, uint32_t off, uint8_t *dst, uint32_t len) {
    if (plan->mapper == MAP_PLAIN) {
        uint32_t addr = plan->base + off;
        if (plan->fill_ff & (1u << (addr / KB16))) memset(dst, 0xFF, len);
        else bus_read_block((uint16_t)addr, dst, len);
        return;
    }
    int bank = (int)(off / plan->bank_size);
    if (bank != cur_bank) {
        bus_write(plan->reg, (uint8_t)bank);
        cur_bank = bank;
    }
    bus_read_block((uint16_t)(plan->win + off % plan->bank_size), dst, len);
}

/* Read a chunk twice; retry until both passes agree. */
static int read_chunk_verified(const dump_plan_t *plan, uint32_t off, uint32_t len) {
    for (int tries = 0; tries < 4; tries++) {
        read_image(plan, off, chunk, len);
        read_image(plan, off, chunk2, len);
        if (memcmp(chunk, chunk2, len) == 0) return 0;
    }
    return -1;
}

static void put_u16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

int dump_send(const link_t *l, const dump_plan_t *plan) {
    link_printf(l, "OK %s %lu\n", dump_mapper_name(plan->mapper), (unsigned long)plan->size);
    bus_reset_cart();
    cur_bank = -1;

    uint32_t total = 0;
    for (uint32_t off = 0; off < plan->size; off += CHUNK) {
        uint32_t len = plan->size - off < CHUNK ? plan->size - off : CHUNK;
        bool unstable = read_chunk_verified(plan, off, len) != 0;
        uint32_t crc = crc32_update(0, chunk, len);
        uint8_t hdr[3], tail[4];
        hdr[0] = unstable ? 'U' : 'D';       /* 'U': sent, but reads never agreed */
        put_u16(hdr + 1, len);
        put_u32(tail, crc);

        int tries = 0;
        for (;;) {
            l->write(hdr, 3);
            l->write(chunk, len);
            l->write(tail, 4);
            int c = l->getc(5000000);
            if (c == 'A') break;
            if (c == 'N' && ++tries < 5) continue;
            return -1;                       /* 'X', timeout, or too many NAKs */
        }
        total = crc32_update(total, chunk, len);
    }
    uint8_t end[5] = { 'E' };
    put_u32(end + 1, total);
    l->write(end, 5);
    bus_reset_cart();
    return 0;
}
