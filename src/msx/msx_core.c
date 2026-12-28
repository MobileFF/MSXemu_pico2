/*
 * MSX1 Emulator Core - Implementation
 *
 * Hardware emulated:
 *   CPU : Z80 @ 3.579545 MHz
 *   VDP : TMS9918A  (vrEmuTms9918, MIT)
 *   PSG : AY-3-8910 (emu2149, MIT)
 *   PPI : i8255 (slot select, keyboard matrix)
 *   ROM : slot 0 (BIOS), slot 1/2 (cartridge, optional mapper)
 *   RAM : slot 3, 64KB
 */

#include "msx_core.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <malloc.h>

/* Pico SDK headers — only used when display support is compiled in */
#ifdef __arm__
#include "hardware/spi.h"
#include "hardware/gpio.h"
#include "hardware/dma.h"
#include "hardware/clocks.h"
#include "hardware/structs/bus_ctrl.h"
#include "pico/time.h"
#include "pico/multicore.h"
#define HAVE_PICO_SDK 1
#else
#define HAVE_PICO_SDK 0
#endif

/* YM2413 synthesis runs on core1: Pico 2 since 2026-11-12, PiZero since
 * 2026-12-28 (between the DVI interrupts, see disp_dvi.c core1_dvi_main()).
 * See the "YM2413 on core1" block. */
#if HAVE_PICO_SDK
#define MSX_FM_ON_CORE1 1
#else
#define MSX_FM_ON_CORE1 0
#endif
static void fm_log_drop_pending(void);
static void fm_write_data(msx_state_t *msx, uint8_t data);

/* -----------------------------------------------------------------------
 * TMS9918 color palette → RGB565 (big-endian for ILI9341)
 * RGB888 source values from the TMS9918 datasheet / de-facto standard.
 * ----------------------------------------------------------------------- */
static const uint32_t tms_palette_rgb888[16] = {
    0x000000, /* 0: transparent (rendered as background) */
    0x000000, /* 1: black */
    0x21C842, /* 2: medium green */
    0x5EDC78, /* 3: light green */
    0x5455ED, /* 4: dark blue */
    0x7D76FC, /* 5: light blue */
    0xD4524D, /* 6: dark red */
    0x42EBF5, /* 7: cyan */
    0xFC5554, /* 8: medium red */
    0xFF7978, /* 9: light red */
    0xD4C154, /* 10: dark yellow */
    0xE6CE80, /* 11: light yellow */
    0x21B03B, /* 12: dark green */
    0xC95BBB, /* 13: magenta */
    0xCCCCCC, /* 14: gray */
    0xFFFFFF, /* 15: white */
};

/* Accessor for src/msx/display/disp_dvi.c (Waveshare RP2350-PiZero only)
 * — tms_palette_rgb888[] above is file-static; DVI needs the raw RGB888
 * table to build its own plain (non-byte-swapped) RGB565 palette, since
 * msx->palette565[] is already byte-swapped for the LCD's SPI convention
 * (see rgb888_to_565be() below). Cheap enough (16 entries, called once at
 * DVI init) that a getter beats duplicating the table. */
const uint32_t *msx_tms_palette_rgb888(void) {
    return tms_palette_rgb888;
}

/* Convert RGB888 → RGB565 big-endian (byte-swapped) as ILI9341 expects. */
static inline uint16_t rgb888_to_565be(uint32_t rgb888) {
    uint8_t r = (rgb888 >> 16) & 0xFF;
    uint8_t g = (rgb888 >>  8) & 0xFF;
    uint8_t b =  rgb888        & 0xFF;
    uint16_t v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
    /* byte-swap for SPI big-endian transfer */
    return (uint16_t)((v >> 8) | (v << 8));
}

/* -----------------------------------------------------------------------
 * Cart mapper helpers
 * ----------------------------------------------------------------------- */

/* Scan for known bank-select write patterns (LD (nn),A into the various
 * mapper register address ranges). No size-based shortcut here — callers
 * decide whether/when scanning is worthwhile (see detect_mapper() vs
 * msx_detect_mapper() below). */
static uint8_t scan_mapper_patterns(const uint8_t *data, uint32_t size) {
    uint32_t ascii8_hits = 0, ascii16_hits = 0, konami_hits = 0;
    /* Konami SCC (2026-11-08): selectors 0x5000/0x7000/0x9000/0xB000, same
     * address set openMSX's ROM-type guesser counts. 0x7000 is shared with
     * ASCII8/ASCII16's own ranges, so scc_hits (all four) decides the
     * ranking while scc_excl (0x5000/0x9000/0xB000 only — addresses no
     * other supported mapper uses) must be non-zero at all, or an ASCII
     * cart that happens to write 0x7000 a lot would be misread as SCC. */
    uint32_t scc_hits = 0, scc_excl = 0;
    /* FM-PAC (2026-11-12): its own ID string. Its bank register 0x7FF7
     * would otherwise count as ASCII8 hits below — and as ASCII8 a write
     * there switches 0xA000-0xBFFF instead of 0x4000-0x7FFF, so _FMPAC
     * (code in bank 1) fell through to Syntax Error. */
    if (size >= 0x20 && memcmp(data + 0x18, "PAC2OPLL", 8) == 0)
        return MSX_MAPPER_FMPAC;
    for (uint32_t i = 0; i + 3 < size; i++) {
        /* LD (nn),A  opcode = 0x32 followed by 16-bit address */
        if (data[i] == 0x32) {
            uint16_t addr = (uint16_t)(data[i+1] | (data[i+2] << 8));
            if (addr >= 0x6000 && addr <= 0x7FFF) {
                if      (addr >= 0x7800) ascii8_hits++;
                else if (addr >= 0x7000) { ascii8_hits++; ascii16_hits++; }
                else if (addr >= 0x6800) ascii8_hits++;
                else                     { ascii8_hits++; ascii16_hits++; }
            }
            if (addr == 0x6000 || addr == 0x8000 || addr == 0xA000) {
                konami_hits++;
            }
            if (addr == 0x5000 || addr == 0x9000 || addr == 0xB000) {
                scc_hits++;
                scc_excl++;
            } else if (addr == 0x7000) {
                scc_hits++;
            }
        }
    }

    if (scc_excl > 0 && scc_hits >= konami_hits && scc_hits >= ascii8_hits)
        return MSX_MAPPER_KONAMI_SCC;
    if (konami_hits >= ascii8_hits && konami_hits > 0) return MSX_MAPPER_KONAMI;
    if (ascii16_hits > ascii8_hits / 2)                return MSX_MAPPER_ASCII16;
    if (ascii8_hits > 0)                               return MSX_MAPPER_ASCII8;
    return MSX_MAPPER_PLAIN;
}

/* Detect mapper type from a FULL ROM's size and content (used internally
 * by msx_load_cart()). Heuristic: scan for known bank-select write
 * patterns. ROMs ≤32KB can't be bank-switched at all (they fit in two
 * fixed 16KB pages), so skip scanning and return PLAIN outright. */
static uint8_t detect_mapper(const uint8_t *data, uint32_t size) {
    if (size <= 0x8000) {
        return MSX_MAPPER_PLAIN;  /* fits in two 16KB pages */
    }
    return scan_mapper_patterns(data, size);
}

/* Public: run the same heuristic against a caller-supplied buffer (e.g.
 * just a short prefix of a large ROM read for this purpose) — used by
 * msx_load_cart_paged() callers that don't have the whole ROM in RAM.
 * Deliberately has NO size-based PLAIN shortcut (unlike detect_mapper()
 * above): the caller already knows the ROM as a whole is large enough to
 * need paging, so a small prefix here is just an I/O-size tradeoff, not
 * evidence the ROM itself is unbanked. */
uint8_t msx_detect_mapper(const uint8_t *data, uint32_t size) {
    return scan_mapper_patterns(data, size);
}

uint8_t msx_detect_mapper_full(const uint8_t *rom, uint32_t size, uint32_t prefix_len) {
    const uint32_t rtype_boot = 0x17u * 0x4000u;
    if (size >= rtype_boot + 0x4000u &&
        !(rom[0] == 'A' && rom[1] == 'B') &&
        rom[rtype_boot] == 'A' && rom[rtype_boot + 1] == 'B') {
        return MSX_MAPPER_RTYPE;
    }
    return scan_mapper_patterns(rom, prefix_len < size ? prefix_len : size);
}

/* Instrumentation for measuring megarom bank-switch/cache-miss frequency
 * on real hardware (see msx_get_cart_fetch_stats()) — bankswitch_count
 * counts every cart_page_refill() call (i.e. every bank-select register
 * write for a paged cart, hit or miss); fetch_count counts only the
 * subset that actually missed the cache and paid the synchronous
 * flash-file read in cart_fetch_from_pyfile() (modmsx.c). The gap between
 * the two is the cache hit rate; fetch_count directly correlates with the
 * per-frame stalls responsible for megarom's lower FPS vs. plain ROMs. */
static volatile uint32_t cart_bankswitch_count = 0;
static volatile uint32_t cart_fetch_count = 0;

/* Clears a paged slot's cache bookkeeping (primary + victim pool) back
 * to "nothing resident" — shared by msx_cart_alloc()'s paged-mode
 * cleanup, msx_load_cart_paged()'s initial setup, and msx_eject_cart(). */
static void cart_reset_page_state(msx_state_t *msx, uint8_t slot) {
    for (int win = 0; win < 4; win++) {
        msx->cart_cache_page[slot][win] = -1;
        msx->cart_win[slot][win] = NULL;
    }
    for (int v = 0; v < MSX_CART_VICTIM_SLOTS; v++) msx->cart_victim_page[slot][v] = -1;
    msx->cart_victim_next[slot] = 0;
}

#if MSX_CART_VICTIM_SLOTS > 0
/* Swaps two MSX_CART_PAGE_SIZE regions using a small fixed-size stack
 * scratch buffer (never the full 8KB — this project has hit real
 * problems from oversized stack buffers before). Only used on a victim-
 * cache hit (see cart_page_refill()) — bank-switch writes are far rarer
 * than memory reads, so this cost is negligible next to the SD/flash
 * fetch it avoids. Unused (and left undefined, see cart_page_refill()'s
 * own #if) when MSX_CART_VICTIM_SLOTS==0 — there is no victim pool to
 * swap into. */
static void cart_swap_pages(uint8_t *a, uint8_t *b) {
    uint8_t scratch[256];
    for (uint32_t off = 0; off < MSX_CART_PAGE_SIZE; off += sizeof(scratch)) {
        memcpy(scratch, a + off, sizeof(scratch));
        memcpy(a + off, b + off, sizeof(scratch));
        memcpy(b + off, scratch, sizeof(scratch));
    }
}
#endif

/* Selects ROM page `rom_page` (in MSX_CART_PAGE_SIZE units) as visible
 * for one window, via the registered fetch callback if it isn't already
 * resident — either in that window's own primary slot, or in the shared
 * victim pool any window's eviction can land in (see MSX_CART_VICTIM_SLOTS
 * in msx_core.h). Three cases, cheapest first:
 *   1. Already this window's resident page — no-op.
 *   2. Resident in the shared victim pool (this window, or a *different*
 *      window, evicted it earlier — content is identical either way, it's
 *      just ROM bytes) — swap it into the window's primary slot; the
 *      window's previous page becomes the new victim-pool occupant. One
 *      cart_swap_pages() call, no fetch.
 *   3. Miss — move the window's current page into the victim pool
 *      (round-robin across MSX_CART_VICTIM_SLOTS), then fetch the new
 *      page into the now-free primary slot. On fetch failure the stale
 *      cache content is left in place (a visible/audible glitch, not a
 *      crash) and the fetch is retried next time this bank is selected —
 *      same contract as before the victim pool existed. */
static void cart_page_refill(msx_state_t *msx, uint8_t slot_idx, uint8_t win,
                              uint32_t rom_page) {
    cart_bankswitch_count++;
    int32_t *page = &msx->cart_cache_page[slot_idx][win];
    if (*page == (int32_t)rom_page) return;

    /* 2026-11-10: ROM resident in memory-mapped flash (msx_load_cart_xip())
     * — a bank switch is just a pointer update, no copy, no fetch. */
    if (msx->cart_xip[slot_idx]) {
        uint32_t pages = msx->cart_size[slot_idx] / MSX_CART_PAGE_SIZE;
        if (pages == 0) pages = 1;
        msx->cart_win[slot_idx][win] = msx->cart_xip[slot_idx] +
                                       (rom_page % pages) * MSX_CART_PAGE_SIZE;
        *page = (int32_t)rom_page;
        return;
    }

    uint8_t *win_buf  = &msx->cart_cache[slot_idx][(uint32_t)win * MSX_CART_PAGE_SIZE];

#if MSX_CART_VICTIM_SLOTS > 0
    int32_t *victims  = msx->cart_victim_page[slot_idx];

    for (uint8_t v = 0; v < MSX_CART_VICTIM_SLOTS; v++) {
        if (victims[v] == (int32_t)rom_page) {
            uint8_t *victim_buf = &msx->cart_cache[slot_idx]
                [(4u + v) * MSX_CART_PAGE_SIZE];
            cart_swap_pages(win_buf, victim_buf);
            victims[v] = *page;
            *page      = (int32_t)rom_page;
            return;
        }
    }

    cart_fetch_count++;

    uint8_t v = msx->cart_victim_next[slot_idx];
    msx->cart_victim_next[slot_idx] = (uint8_t)((v + 1) % MSX_CART_VICTIM_SLOTS);
    uint8_t *victim_buf = &msx->cart_cache[slot_idx][(4u + v) * MSX_CART_PAGE_SIZE];
    memcpy(victim_buf, win_buf, MSX_CART_PAGE_SIZE);
    victims[v] = *page;
#else
    /* 2026-10-04: no shared victim pool at all (MSX_CART_VICTIM_SLOTS==0
     * — pizero only, see msx_core.h's comment: this board's C heap is
     * fragmented enough in practice that even the 1-slot/40KB cache
     * malloc() still failed on real hardware, only the exact 4-page/32KB
     * size — no victim pages at all — fit). Every bank-switch miss just
     * directly refetches into the window's own primary slot; there is no
     * "this page was evicted a moment ago, maybe it's still sitting in
     * the shared pool" fast path to check. Strictly more cart_fetch_cb()
     * calls on bank-switch-heavy Mega ROMs than with a victim pool (see
     * the >0 branch's own history for why that pool was added at all),
     * but correctness-neutral: a cache miss was always handled correctly
     * before the victim pool existed too, just slower. */
    cart_fetch_count++;
#endif

    uint32_t total_pages = msx->cart_size[slot_idx] / MSX_CART_PAGE_SIZE;
    if (total_pages == 0) total_pages = 1;
    uint32_t safe_page   = rom_page % total_pages;
    uint32_t byte_offset = safe_page * MSX_CART_PAGE_SIZE;

    if (msx->cart_fetch_cb &&
        msx->cart_fetch_cb(msx->cart_fetch_userdata, slot_idx, byte_offset, win_buf)) {
        *page = (int32_t)rom_page;
    }
}

/* Return pointer to the effective 8KB page for a cart slot address.
 * addr: 0x0000–0xFFFF (full Z80 address space). */
static const uint8_t *cart_page_ptr(msx_state_t *msx, uint8_t slot_idx,
                                     uint16_t addr) {
    if (msx->cart_size[slot_idx] == 0) return NULL;

    if (msx->cart_paged[slot_idx]) {
        /* Mega ROM mode: cache is always 4 uniform 8KB windows regardless
         * of mapper type (ASCII16's 16KB windows are just two adjacent
         * 8KB cache slots — see cart_mapper_write()'s paged branch), at a
         * fixed position each (unlike the shared victim pool past index
         * 4 — see cart_page_refill()), so reads need no indirection. */
        /* 2026-11-10: via cart_win[] (one pointer per window) so the same
         * read path serves both the RAM cache (pointers fixed at the 4
         * cache pages) and an XIP-mapped ROM (pointers move on every
         * bank switch — see msx_load_cart_xip()). */
        if (addr < 0x4000 || addr >= 0xC000) return NULL;
        const uint8_t *w = msx->cart_win[slot_idx][(addr - 0x4000) >> 13];
        return w ? w + (addr & 0x1FFF) : NULL;
    }

    if (!msx->cart[slot_idx]) return NULL;

    const uint8_t *rom   = msx->cart[slot_idx];
    uint32_t       size  = msx->cart_size[slot_idx];
    uint8_t        mtype = msx->cart_type[slot_idx];
    uint8_t       *bank  = msx->cart_bank[slot_idx];

    switch (mtype) {
    case MSX_MAPPER_PLAIN: {
        /* 2026-11-30: an 8KB or 16KB ROM is mirrored through the whole
         * slot (0x0000-0xFFFF), as on a real cartridge whose ROM chip only
         * decodes /SLTSL and the low address lines. Some games rely on it:
         * Zenji's header sits at 0x4000 but its INIT is 0x06C7 and all its
         * code runs from page 0 (CALSLT selects the cart in page 0 for
         * that call). Without the mirror, page 0 read 0xFF and the game
         * hung on the MSX logo. A 32KB image whose halves are identical
         * (a 16KB ROM dumped twice) is cut to 16KB at load — see
         * plain_mirror_fixup(). */
        if (size == 0x2000u || size == 0x4000u)
            return rom + (addr & (size - 1u));
        /* Linear mapping: slot starts at 0x4000 (page 1 of the slot).
         * ROM occupies 0x4000–0x4000+size-1.  Reads below or above → NULL. */
        if (addr < 0x4000) return NULL;
        uint32_t offset = addr - 0x4000;
        if (offset >= size) return NULL;
        return rom + offset;
    }
    case MSX_MAPPER_ASCII8: {
        /* Four 8KB windows: 0x4000–0x5FFF, 0x6000–0x7FFF,
         *                   0x8000–0x9FFF, 0xA000–0xBFFF */
        if (addr < 0x4000 || addr >= 0xC000) return NULL;
        uint8_t  win    = (addr - 0x4000) >> 13;  /* 0–3 */
        uint32_t offset = (uint32_t)bank[win] * 0x2000u + (addr & 0x1FFF);
        if (offset >= size) return NULL;
        return rom + offset;
    }
    case MSX_MAPPER_ASCII16: {
        /* Two 16KB windows: 0x4000–0x7FFF (bank[0]), 0x8000–0xBFFF (bank[1]) */
        if (addr < 0x4000 || addr >= 0xC000) return NULL;
        uint8_t  win    = (addr >= 0x8000) ? 1 : 0;
        uint32_t offset = (uint32_t)bank[win] * 0x4000u + (addr & 0x3FFF);
        if (offset >= size) return NULL;
        return rom + offset;
    }
    case MSX_MAPPER_KONAMI: {
        /* Four 8KB windows; page 0 fixed at 0x4000–0x5FFF.
         * Windows: 0x4000 (fixed=0), 0x6000 (bank[1]),
         *          0x8000 (bank[2]), 0xA000 (bank[3]) */
        if (addr < 0x4000 || addr >= 0xC000) return NULL;
        uint8_t win     = (addr - 0x4000) >> 13;  /* 0–3 */
        uint8_t pg      = (win == 0) ? 0 : bank[win];
        uint32_t offset = (uint32_t)pg * 0x2000u + (addr & 0x1FFF);
        if (offset >= size) return NULL;
        return rom + offset;
    }
    case MSX_MAPPER_FMPAC: {
        /* One 16KB window at 0x4000-0x7FFF (bank[0]); nothing elsewhere.
         * SRAM/registers are handled in fmpac_read() before this. */
        if (addr < 0x4000 || addr >= 0x8000) return NULL;
        uint32_t banks  = size / 0x4000u;
        if (banks == 0) return NULL;
        uint32_t offset = ((uint32_t)bank[0] % banks) * 0x4000u + (addr & 0x3FFF);
        if (offset >= size) return NULL;
        return rom + offset;
    }
    case MSX_MAPPER_RTYPE:      /* bank[] holds 8KB page numbers, see cart_default_banks() */
    case MSX_MAPPER_KONAMI_SCC: {
        /* Four switchable 8KB windows (incl. 0x4000, unlike KONAMI).
         * Bank numbers wrap at the ROM size like the real mapper's
         * address decoding — the SCC-enable value 0x3F in particular is
         * normally far past the end of the ROM. (The SCC register window
         * itself is handled in msx_mem_read() before this is reached.) */
        if (addr < 0x4000 || addr >= 0xC000) return NULL;
        uint8_t  win    = (addr - 0x4000) >> 13;  /* 0–3 */
        uint32_t pages  = size / 0x2000u;
        if (pages == 0) return NULL;
        uint32_t offset = ((uint32_t)bank[win] % pages) * 0x2000u + (addr & 0x1FFF);
        if (offset >= size) return NULL;
        return rom + offset;
    }
    default:
        return NULL;
    }
}

/* -----------------------------------------------------------------------
 * SCC (K051649) register window — see msx_core.h's SCC block
 * ----------------------------------------------------------------------- */
static uint8_t scc_read(const msx_state_t *msx, uint16_t addr);

/* True when addr is inside an enabled SCC register window of this slot. */
static inline bool scc_window(const msx_state_t *msx, uint8_t slot_idx,
                              uint16_t addr) {
    return msx->cart_type[slot_idx] == MSX_MAPPER_KONAMI_SCC &&
           (uint16_t)(addr - 0x9800u) < 0x0800u &&
           (msx->cart_bank[slot_idx][2] & 0x3F) == 0x3F;
}

/* Cart read for slot_idx. 2026-11-10: the paged (Mega ROM) case — the
 * hot one, every Z80 fetch from such a cart — is inlined here as a
 * single window-pointer lookup instead of a call into cart_page_ptr()'s
 * mapper switch. */
static uint8_t fmpac_read(msx_state_t *msx, uint8_t slot_idx, uint16_t addr);

static inline __attribute__((always_inline))
uint8_t cart_read(msx_state_t *msx, uint8_t slot_idx, uint16_t addr) {
    if (msx->cart_type[slot_idx] == MSX_MAPPER_FMPAC) {
        /* Hot path (2026-11-12): plain ROM fetch from a paged FM-PAC —
         * the FM-PAC menu and its music driver run from here. Registers
         * (0x7FF6/0x7FF7) and SRAM go through fmpac_read(). Real hardware:
         * with every access via fmpac_read(), busy rose 90% -> 113%
         * while the menu played music. */
        uint16_t rel = (uint16_t)(addr - 0x4000u);
        const uint8_t *b = msx->cart_bank[slot_idx];
        if (rel < 0x3FF6u && b[2] != 0x4D) {
            if (msx->cart_paged[slot_idx]) {
                const uint8_t *w = msx->cart_win[slot_idx][rel >> 13];
                if (w) return w[addr & 0x1FFF];
            } else if (msx->cart_size[slot_idx] == 0x4000u) {
                return msx->cart[slot_idx][rel];   /* fm_rom= FM-BIOS copy */
            }
        }
        return fmpac_read(msx, slot_idx, addr);
    }
    if (msx->cart_paged[slot_idx]) {
        uint16_t rel = (uint16_t)(addr - 0x4000u);
        if (rel < 0x8000u) {
            if (scc_window(msx, slot_idx, addr)) return scc_read(msx, addr);
            const uint8_t *w = msx->cart_win[slot_idx][rel >> 13];
            if (w) return w[addr & 0x1FFF];
        }
        return 0xFF;
    }
    if (scc_window(msx, slot_idx, addr)) return scc_read(msx, addr);
    const uint8_t *p = cart_page_ptr(msx, slot_idx, addr);
    return p ? *p : 0xFF;
}

/* Read side of the window (0x100-byte image, mirrored up to 0x9FFF).
 * Only the waveform RAM is readable on a real SCC; the write-only
 * frequency/volume/key-on registers read back as 0xFF. 0xA0-0xBF reads
 * ch5's waveform (= the shared ch4/ch5 table), as on the real chip. */
static uint8_t scc_read(const msx_state_t *msx, uint16_t addr) {
    uint8_t off = (uint8_t)addr;
    if (off < 0x80) return msx->scc_wave[off];
    if (off >= 0xA0 && off < 0xC0) return msx->scc_wave[0x60u + (off & 0x1F)];
    return 0xFF;
}

/* -----------------------------------------------------------------------
 * FM-PAC (MSX_MAPPER_FMPAC) — see msx_core.h. cart_bank[slot] holds
 * {bank, enable, reg 0x5FFE, reg 0x5FFF}, so save states carry it.
 * ----------------------------------------------------------------------- */
static inline bool fmpac_sram_on(const uint8_t *b) {
    return b[2] == 0x4D && b[3] == 0x69;
}

static uint8_t fmpac_read(msx_state_t *msx, uint8_t slot_idx, uint16_t addr) {
    if (addr < 0x4000 || addr >= 0x8000) return 0xFF;
    const uint8_t *b = msx->cart_bank[slot_idx];
    uint16_t rel = addr & 0x3FFF;
    if (rel == 0x3FF6) return b[1];
    if (rel == 0x3FF7) return b[0];
    if (fmpac_sram_on(b)) {
        if (rel < 0x1FFE) return msx->fmpac_sram ? msx->fmpac_sram[rel] : 0xFF;
        if (rel == 0x1FFE) return b[2];
        if (rel == 0x1FFF) return b[3];
        return 0xFF;
    }
    if (msx->cart_paged[slot_idx]) {
        const uint8_t *w = msx->cart_win[slot_idx][rel >> 13];
        return w ? w[addr & 0x1FFF] : 0xFF;
    }
    const uint8_t *p = cart_page_ptr(msx, slot_idx, addr);
    return p ? *p : 0xFF;
}

/* malloc() for the large cart blocks (8-32KB) on the small fixed C heap.
 * newlib's malloc (dlmalloc) grows the heap by asking sbrk() for the WHOLE
 * request (page-rounded) even when free space already sits at the top of
 * the heap, so a top chunk left by earlier alloc/free churn makes a 32KB
 * request overrun the 64KB limit although enough space is free in total
 * (real hardware 2026-11-20: every plain 32KB cart failed with "cart_alloc
 * failed" while 24KB still succeeded). On failure, hand the top chunk back
 * with malloc_trim(0) and retry: the next extension then starts lower. */
static void *cheap_malloc(size_t n) {
    void *p = malloc(n);
    if (!p) {
        malloc_trim(0);
        p = malloc(n);
    }
    return p;
}

/* cart[slot] is C heap, or (msx_set_cart_rom()) memory-mapped flash. */
static void cart_rom_free(uint8_t *p) {
#if HAVE_PICO_SDK
    if ((uintptr_t)p >= XIP_BASE && (uintptr_t)p < SRAM_BASE) return;
#endif
    free(p);
}

/* Called whenever a slot's cart_type has just been set: a full FM-PAC
 * image gets its SRAM (blank = 0xFF, as openMSX's); once no slot holds
 * one it is released. The 16KB FM-BIOS-only copy (msx.ini fm_rom=)
 * gets none — the BIOS doesn't use it. */
static void fmpac_prepare(msx_state_t *msx, uint8_t slot) {
    (void)slot;
    bool need = false;
    for (uint8_t s = 0; s < 2; s++)
        if (msx->cart_type[s] == MSX_MAPPER_FMPAC && msx->cart_size[s] > 0x4000u) need = true;
    if (need && !msx->fmpac_sram) {
        msx->fmpac_sram = (uint8_t *)cheap_malloc(0x2000);
        if (msx->fmpac_sram) memset(msx->fmpac_sram, 0xFF, 0x2000);
    } else if (!need && msx->fmpac_sram) {
        free(msx->fmpac_sram);
        msx->fmpac_sram = NULL;
    }
}

/* -----------------------------------------------------------------------
 * Direct-read map (2026-11-13) — see z80.h's rmap[]. The Z80 core reads
 * plain ROM/RAM bytes straight from these pointers instead of calling
 * msx_mem_read() for every opcode/operand byte. Real hardware: the
 * FM-PAC menu's logo animation keeps the Z80 busy in a ROM-resident
 * division loop (~40% more instructions per frame than BASIC's idle
 * loop) and pushed core0 past the frame budget (busy ~107%, FPS ~56,
 * FM music audibly slow).
 *
 * Mirrors msx_mem_read()/cart_read() exactly: any page whose bytes
 * aren't a plain array (FDC registers, FM-PAC 0x7FF6/7 + SRAM, the SCC
 * window, empty slots) is left NULL or cut short by rlim so those
 * addresses still take read_byte. Rebuilt on every slot-select write,
 * every cart-area write (mapper registers), every cart load/eject/reset
 * and once per frame as a safety net.
 * ----------------------------------------------------------------------- */
static void rmap_cart(msx_state_t *msx, uint8_t idx, uint8_t p,
                      const uint8_t **ptr, uint16_t *lim) {
    *ptr = NULL; *lim = 0;
    if (msx->cart_size[idx] == 0) return;
    uint8_t type = msx->cart_type[idx];
    /* Only a mirrored PLAIN ROM (8/16KB, see cart_page_ptr()) shows up in
     * pages 0 and 3 of the slot; everything else lives in 0x4000-0xBFFF
     * (and cart_win[] below has just those four windows). */
    if ((p < 2 || p > 5) &&
        (msx->cart_paged[idx] || type != MSX_MAPPER_PLAIN)) return;
    uint16_t base = (uint16_t)(p * 0x2000u);
    uint16_t l = 0x2000;
    if (type == MSX_MAPPER_FMPAC) {
        if (p > 3 || fmpac_sram_on(msx->cart_bank[idx])) return;
        if (p == 3) l = 0x1FF6;              /* 0x7FF6/0x7FF7: registers */
    } else if (scc_window(msx, idx, 0x9800)) {
        if (p == 4) l = 0x1800;              /* 0x9800-0x9FFF: SCC */
    }
    const uint8_t *b;
    if (msx->cart_paged[idx]) {
        b = msx->cart_win[idx][p - 2];
    } else {
        b = cart_page_ptr(msx, idx, base);
        /* Only when the whole 8KB maps contiguously (a short PLAIN ROM
         * or an odd-sized image falls back to read_byte). */
        if (b && cart_page_ptr(msx, idx, (uint16_t)(base + 0x1FFFu)) != b + 0x1FFF) b = NULL;
    }
    if (!b) return;
    *ptr = b; *lim = l;
}

void msx_rmap_update(msx_state_t *msx) {
    z80 *z = &msx->cpu;
    for (uint8_t p = 0; p < 8; p++) {
        uint8_t slot = (msx->slot_select >> ((p >> 1) * 2)) & 0x03;
        const uint8_t *ptr = NULL;
        uint16_t lim = 0;
        switch (slot) {
        case 0:
            if (p < MSX_BIOS_SIZE / 0x2000u) { ptr = msx->bios + p * 0x2000u; lim = 0x2000; }
            break;
        case 1:
            if (!msx->fdc.enabled) rmap_cart(msx, 0, p, &ptr, &lim);
            break;
        case 2:
            rmap_cart(msx, 1, p, &ptr, &lim);
            break;
        default:
            ptr = msx->ram + p * 0x2000u; lim = 0x2000;
            break;
        }
        z->rmap[p] = ptr;
        z->rlim[p] = lim;
    }
}

/* Built-in synthesis: per-channel phase step for the current period.
 * Same formula as PicoChiptuneOrchestra's chip_scc.c (f = clock /
 * (32*(freq+1)), 16.16 phase over a 32-entry wave) but computed per
 * write instead of from its 16KB table: step = K/(freq+1) with
 * K = 3579545*65536/MSX_AUDIO_RATE (fits in 32 bits). One hardware
 * divide on the M33; period writes are at most a few hundred per second. */
#define SCC_STEP_K ((uint32_t)(((uint64_t)MSX_CLOCK_HZ << 16) / MSX_AUDIO_RATE))

static void scc_update_step(msx_state_t *msx, uint8_t ch) {
    uint32_t freq = msx->scc_reg[ch * 2u] | ((uint32_t)(msx->scc_reg[ch * 2u + 1u] & 0x0F) << 8);
    msx->scc_step[ch] = (freq <= 8) ? 0 : SCC_STEP_K / (freq + 1u);   /* <=8 halts */
}

/* One output sample from the SCC shadow, ~±9600 full scale (5 ch x
 * int8 wave x 4-bit volume) — scaled by scc_gain at the mix. Ported from
 * chip_scc.c's scc_render(): ch3/ch4 share the 0x60-0x7F wave table;
 * a keyed-off or halted channel keeps its phase frozen. */
static inline int32_t scc_render(msx_state_t *msx) {
    uint8_t keys = msx->scc_reg[0x0F];
    int32_t mix = 0;
    for (uint8_t ch = 0; ch < 5; ch++) {
        if (!(keys & (1u << ch)) || msx->scc_step[ch] == 0) continue;
        uint32_t ph = msx->scc_phase[ch] += msx->scc_step[ch];
        uint8_t base = (ch < 4) ? (uint8_t)(ch << 5) : 0x60u;
        int8_t  smp  = (int8_t)msx->scc_wave[base + ((ph >> 16) & 0x1F)];
        mix += (int32_t)smp * (msx->scc_reg[0x0A + ch] & 0x0F);
    }
    return mix;
}

void msx_set_fm(msx_state_t *msx, bool enable, uint16_t gain) {
    msx->fm_enabled = enable;
    msx->fm_gain    = gain;
    if (!enable) msx->fm_active = false;
}

void msx_set_fm_id(msx_state_t *msx, bool enable) {
    msx->fm_id = enable;
}

void msx_fm_state_save(const msx_state_t *msx, uint8_t *buf) {
    msx_fm_sync();
    memcpy(buf, MSX_FM_STATE_MAGIC, 4);
    buf[4] = msx->fm_addr;
    if (msx->opll) memcpy(buf + 5, msx->opll->reg, 0x40);
    else memset(buf + 5, 0, 0x40);
}

/* Replays the saved registers through OPLL_writeReg() — restores pitch,
 * instruments, volumes and key-on state (envelopes restart, which is
 * inaudible next to the save/load pause). Missing block (older save) ->
 * FM silent until the game writes to it again. */
void msx_fm_state_load(msx_state_t *msx, const uint8_t *buf, uint32_t len) {
    if (!msx->opll) return;
    msx_fm_sync();
    fm_log_drop_pending();
    OPLL_reset(msx->opll);
    msx->fm_active = false;
    if (!buf || len < MSX_FM_STATE_SZ || memcmp(buf, MSX_FM_STATE_MAGIC, 4) != 0) return;
    msx->fm_addr = buf[4];
    bool any = false;
    for (uint32_t r = 0; r < 0x40; r++) {
        OPLL_writeReg(msx->opll, r, buf[5 + r]);
        if (buf[5 + r]) any = true;
    }
    msx->fm_active = any && msx->fm_enabled;
}

void msx_set_psg_gain(msx_state_t *msx, uint16_t gain) {
    msx->psg_gain = gain;
}

void msx_set_scc_internal(msx_state_t *msx, bool enable, uint16_t gain) {
    msx->scc_internal = enable;
    msx->scc_gain     = gain;
}

static void scc_write(msx_state_t *msx, uint16_t addr, uint8_t data) {
    uint8_t off = (uint8_t)addr;
    if (off < 0x80) {
        msx->scc_wave[off] = data;
    } else if (off < 0xA0) {
        uint8_t r = off & 0x0F;               /* 0x90-0x9F mirror 0x80-0x8F */
        msx->scc_reg[r] = data;
        if (r < 0x0A) scc_update_step(msx, (uint8_t)(r >> 1));
    } else if (off >= 0xE0) {
        msx->scc_deform = data;               /* stored only (not emulated) */
    }
    /* 0xA0-0xDF: no effect on a plain (non-SCC+) SCC. */
}

static void scc_reset(msx_state_t *msx) {
    memset(msx->scc_wave, 0, sizeof(msx->scc_wave));
    memset(msx->scc_reg, 0, sizeof(msx->scc_reg));
    memset(msx->scc_step, 0, sizeof(msx->scc_step));
    memset(msx->scc_phase, 0, sizeof(msx->scc_phase));
    msx->scc_deform = 0;
}

void msx_scc_state_save(const msx_state_t *msx, uint8_t *buf) {
    memcpy(buf, MSX_SCC_STATE_MAGIC, 4);
    memcpy(buf + 4, msx->scc_wave, 0x80);
    memcpy(buf + 4 + 0x80, msx->scc_reg, 0x10);
    buf[4 + 0x80 + 0x10] = msx->scc_deform;
}

void msx_scc_state_load(msx_state_t *msx, const uint8_t *buf, uint32_t len) {
    scc_reset(msx);
    if (!buf || len < MSX_SCC_STATE_SZ || memcmp(buf, MSX_SCC_STATE_MAGIC, 4) != 0) return;
    memcpy(msx->scc_wave, buf + 4, 0x80);
    memcpy(msx->scc_reg, buf + 4 + 0x80, 0x10);
    msx->scc_deform = buf[4 + 0x80 + 0x10];
    for (uint8_t ch = 0; ch < 5; ch++) scc_update_step(msx, ch);
}

/* Power-on bank registers for a mapper (2026-11-12). Most start at
 * pages 0-3; R-Type's fixed 0x4000 window is 16KB block 0x17 (8KB pages
 * 0x2E/0x2F) with block 0 at 0x8000. */
static void cart_default_banks(msx_state_t *msx, uint8_t slot) {
    uint8_t *b = msx->cart_bank[slot];
    if (msx->cart_type[slot] == MSX_MAPPER_RTYPE) {
        b[0] = 0x2E; b[1] = 0x2F; b[2] = 0; b[3] = 1;
    } else if (msx->cart_type[slot] == MSX_MAPPER_FMPAC) {
        b[0] = 0; b[1] = 0; b[2] = 0; b[3] = 0;   /* bank 0, ports off, SRAM off */
    } else {
        b[0] = 0; b[1] = 1; b[2] = 2; b[3] = 3;
    }
}

/* Points all 4 windows of a paged (cache or XIP) cart at what its bank
 * registers currently select — after load, reset, or a save-state load
 * (2026-11-12: save-state loads used to restore cart_bank[] without
 * refilling the windows, leaving paged carts showing stale pages). */
static void cart_refill_all(msx_state_t *msx, uint8_t slot) {
    if (!msx->cart_paged[slot]) return;
    const uint8_t *b = msx->cart_bank[slot];
    uint32_t pg[4];
    switch (msx->cart_type[slot]) {
    case MSX_MAPPER_ASCII16:
        pg[0] = b[0] * 2u; pg[1] = b[0] * 2u + 1u;
        pg[2] = b[1] * 2u; pg[3] = b[1] * 2u + 1u;
        break;
    case MSX_MAPPER_KONAMI:
        pg[0] = 0; pg[1] = b[1]; pg[2] = b[2]; pg[3] = b[3];
        break;
    case MSX_MAPPER_FMPAC:     /* windows 2/3 are never read (fmpac_read()) */
        pg[0] = b[0] * 2u; pg[1] = b[0] * 2u + 1u; pg[2] = 0; pg[3] = 1;
        break;
    default:   /* ASCII8, KONAMI_SCC, RTYPE: one 8KB page per window */
        for (int w = 0; w < 4; w++) pg[w] = b[w];
        break;
    }
    for (uint8_t w = 0; w < 4; w++) cart_page_refill(msx, slot, w, pg[w]);
}

/* Handle writes that update mapper bank registers. */
static void cart_mapper_write(msx_state_t *msx, uint8_t slot_idx,
                               uint16_t addr, uint8_t data) {
    uint8_t mtype = msx->cart_type[slot_idx];
    uint8_t *bank = msx->cart_bank[slot_idx];
    bool     paged = msx->cart_paged[slot_idx];

    switch (mtype) {
    case MSX_MAPPER_ASCII8:
        if      (addr >= 0x6000 && addr <= 0x67FF) {
            bank[0] = data;
            if (paged) cart_page_refill(msx, slot_idx, 0, data);
        } else if (addr >= 0x6800 && addr <= 0x6FFF) {
            bank[1] = data;
            if (paged) cart_page_refill(msx, slot_idx, 1, data);
        } else if (addr >= 0x7000 && addr <= 0x77FF) {
            bank[2] = data;
            if (paged) cart_page_refill(msx, slot_idx, 2, data);
        } else if (addr >= 0x7800 && addr <= 0x7FFF) {
            bank[3] = data;
            if (paged) cart_page_refill(msx, slot_idx, 3, data);
        }
        break;
    case MSX_MAPPER_ASCII16:
        /* Each 16KB logical page = 2 adjacent 8KB physical cache slots. */
        if (addr >= 0x6000 && addr <= 0x67FF) {
            bank[0] = data;
            if (paged) {
                cart_page_refill(msx, slot_idx, 0, (uint32_t)data * 2u);
                cart_page_refill(msx, slot_idx, 1, (uint32_t)data * 2u + 1u);
            }
        } else if (addr >= 0x7000 && addr <= 0x77FF) {
            bank[1] = data;
            if (paged) {
                cart_page_refill(msx, slot_idx, 2, (uint32_t)data * 2u);
                cart_page_refill(msx, slot_idx, 3, (uint32_t)data * 2u + 1u);
            }
        }
        break;
    case MSX_MAPPER_KONAMI:
        if      (addr >= 0x6000 && addr <= 0x6FFF) {
            bank[1] = data;
            if (paged) cart_page_refill(msx, slot_idx, 1, data);
        } else if (addr >= 0x8000 && addr <= 0x8FFF) {
            bank[2] = data;
            if (paged) cart_page_refill(msx, slot_idx, 2, data);
        } else if (addr >= 0xA000 && addr <= 0xAFFF) {
            bank[3] = data;
            if (paged) cart_page_refill(msx, slot_idx, 3, data);
        }
        break;
    case MSX_MAPPER_KONAMI_SCC:
        /* Selectors live in the first 2KB of 0x5000/0x7000/0x9000/0xB000
         * (addr & 0x1800 == 0x1000 within each 8KB window). */
        if (addr >= 0x4000 && addr < 0xC000) {
            if ((addr & 0x1800) == 0x1000) {
                uint8_t win = (uint8_t)((addr - 0x4000) >> 13);
                bank[win] = data;
                if (paged) cart_page_refill(msx, slot_idx, win, data);
            } else if (scc_window(msx, slot_idx, addr)) {
                scc_write(msx, addr, data);
            }
        }
        break;
    case MSX_MAPPER_FMPAC: {
        if (addr < 0x4000 || addr >= 0x8000) break;
        uint16_t rel = addr & 0x3FFF;
        switch (rel) {
        case 0x1FFE:
        case 0x1FFF:
            if (!(bank[1] & 0x10)) bank[2 + (rel & 1)] = data;
            break;
        case 0x3FF4:                    /* YM2413, memory-mapped (always on) */
            msx->fm_addr = data;
            break;
        case 0x3FF5:
            fm_write_data(msx, data);
            break;
        case 0x3FF6:
            bank[1] = data & 0x11;
            if (data & 0x10) { bank[2] = 0; bank[3] = 0; }   /* SRAM locked off */
            break;
        case 0x3FF7: {
            uint8_t nb = data & 0x03;
            if (nb != bank[0]) {
                bank[0] = nb;
                if (paged) {
                    cart_page_refill(msx, slot_idx, 0, nb * 2u);
                    cart_page_refill(msx, slot_idx, 1, nb * 2u + 1u);
                }
            }
            break;
        }
        default:
            if (rel < 0x1FFE && fmpac_sram_on(bank) && msx->fmpac_sram)
                msx->fmpac_sram[rel] = data;
            break;
        }
        break;
    }
    case MSX_MAPPER_RTYPE:
        if (addr >= 0x4000 && addr < 0x8000) {
            uint8_t blk = data & ((data & 0x10) ? 0x17 : 0x1F);
            bank[2] = (uint8_t)(blk * 2u);
            bank[3] = (uint8_t)(blk * 2u + 1u);
            if (paged) {
                cart_page_refill(msx, slot_idx, 2, bank[2]);
                cart_page_refill(msx, slot_idx, 3, bank[3]);
            }
        }
        break;
    default:
        break;
    }
}

/* -----------------------------------------------------------------------
 * Z80 memory read/write callbacks
 * ----------------------------------------------------------------------- */
uint8_t msx_mem_read(void *userdata, uint16_t addr) {
    msx_state_t *msx = (msx_state_t *)userdata;

    /* Determine which 16KB page and which slot services it */
    uint8_t page = addr >> 14;  /* 0–3 */
    uint8_t slot = (msx->slot_select >> (page * 2)) & 0x03;

    switch (slot) {
    case 0: /* BIOS/BASIC */
        if (addr < MSX_BIOS_SIZE) return msx->bios[addr];
        return 0xFF;

    case 1: /* Cartridge slot 1 */ {
        /* Virtual FDD (mode=disk, mp/msx_fdd.py): a Disk ROM's own FDC
         * registers are memory-mapped into its own cart slot's page,
         * overlaying what would otherwise be ROM data there (real
         * hardware — the ROM chip simply doesn't respond in that address
         * range; the FDC IC does). Checked before cart_page_ptr() so it
         * takes priority; no-op (falls through to normal ROM/cache reads)
         * when mode=disk isn't active. */
        /* fdc.enabled tested inline first (2026-11-10): only mode=disk
         * enables it, and every other cart read used to pay a function
         * call here. */
        if (msx->fdc.enabled && msx_fdc_addr_in_range(&msx->fdc, addr)) {
            return msx_fdc_read(&msx->fdc, addr);
        }
        return cart_read(msx, 0, addr);
    }
    case 2: /* Cartridge slot 2 */
        if (msx->cart_size[1] == 0) {
            /* Empty slot 2: answer like an MSX-MUSIC ROM's ID string
             * ("APRLOPLL" at 0x4018 — 0x401C "OPLL" is what most titles
             * check) when the built-in YM2413 is on; no "AB" header, so
             * the BIOS doesn't try to boot it. */
            /* Hidden when slot 1 holds a real FM-PAC: its ROM looks for
             * an "APRLOPLL" elsewhere and would defer to it. */
            if (msx->fm_id && msx->fm_enabled && msx->opll && (uint16_t)(addr - 0x4018u) < 8u &&
                msx->cart_type[0] != MSX_MAPPER_FMPAC)
                return (uint8_t)"APRLOPLL"[addr - 0x4018u];
            return 0xFF;
        }
        return cart_read(msx, 1, addr);
    case 3: /* RAM */
        return msx->ram[addr];

    default:
        return 0xFF;
    }
}

void msx_mem_write(void *userdata, uint16_t addr, uint8_t data) {
    msx_state_t *msx = (msx_state_t *)userdata;

    uint8_t page = addr >> 14;
    uint8_t slot = (msx->slot_select >> (page * 2)) & 0x03;

    switch (slot) {
    case 0:
        /* BIOS ROM is read-only */
        break;

    case 1:
        /* See msx_mem_read()'s matching comment. */
        if (msx_fdc_addr_in_range(&msx->fdc, addr)) {
            msx_fdc_write(&msx->fdc, addr, data);
            break;
        }
        cart_mapper_write(msx, 0, addr, data);
        msx_rmap_update(msx);   /* bank / SRAM / SCC enable may have changed */
        break;

    case 2:
        cart_mapper_write(msx, 1, addr, data);
        msx_rmap_update(msx);
        break;

    case 3:
        msx->ram[addr] = data;
        break;
    }
}

/* -----------------------------------------------------------------------
 * Z80 I/O port read/write callbacks
 *
 * superzazu/z80 port callbacks receive z80* (not userdata).
 * We recover the msx_state_t via the cpu field being first in the struct.
 * ----------------------------------------------------------------------- */
uint8_t msx_port_read(z80 *cpu, uint8_t port) {
    msx_state_t *msx = (msx_state_t *)cpu;  /* cpu is first member */

    switch (port) {
    /* VDP data port */
    case 0x98:
        return vrEmuTms9918ReadData(msx->vdp);

    /* VDP status port */
    case 0x99:
        return vrEmuTms9918ReadStatus(msx->vdp);

    /* PSG data read */
    case 0xA2:
        /* Register 14 (I/O Port A) is joystick state on real MSX hardware;
         * emu2149 treats R14/R15 as plain storage (no I/O simulation), so
         * intercept it here and return the port selected by the last
         * register-15 write (bit 6) instead of the stored (stale) value. */
        if (msx->psg_reg == 14) {
            return msx->joy_state[msx->joy_select & 1];
        }
        return PSG_readReg(msx->psg, msx->psg_reg);

    /* PPI port A: slot select */
    case 0xA8:
        return msx->slot_select;

    /* PPI port B: keyboard matrix row */
    case 0xA9:
        return msx->key_matrix[msx->key_row & 0x0F];

    /* PPI port C */
    case 0xAA:
        return msx->ppi_c;

    default:
        return 0xFF;
    }
}

/* -----------------------------------------------------------------------
 * YM2413 on core1 — 2026-11-12 (Pico 2), 2026-12-28 (PiZero)
 *
 * Inline on core0, emu2413 cost ~30% of a frame (real hardware: busy
 * 90% -> 121%, 60 -> 49 FPS, and the audio underran — heard as crackle).
 * Core0 now only logs each register write with its sample position in
 * the frame; at frame end the log is handed to core1, which renders that
 * frame's FM samples while core0 emulates the next frame. Core0 mixes
 * them in one frame later, so the whole audio output (PSG/SCC too) is
 * delayed by one frame (~17ms) to stay in step.
 *
 * Flash safety: MicroPython's own flash writes only lock out core1 when
 * it runs a _thread (rp2_flash.c use_multicore_lockout()), so core1 idles
 * in a RAM-resident loop and leaves it only for a job; msx_fm_sync()
 * (called before the runtime menu, reset, save/load) waits for the
 * current job to finish. cart_xip.c's own flash writes lock core1 out
 * explicitly (it registers as a lockout victim).
 *
 * PiZero: core1 belongs to disp_dvi.c, which launches it and calls
 * msx_fm_core1_poll() from its idle loop; the DVI interrupt preempts the
 * render. core1 is not a lockout victim there, so cart_xip.c calls
 * msx_fm_sync() before each flash write instead.
 * ----------------------------------------------------------------------- */
#if MSX_FM_ON_CORE1
typedef struct { uint16_t pos; uint8_t reg; uint8_t val; } fm_wr_t;
#define FM_LOG_MAX 256
static fm_wr_t  fm_log[2][FM_LOG_MAX];
static uint16_t fm_log_n[2];
static uint8_t  fm_log_cur;                 /* core0 appends to fm_log[fm_log_cur] */
static int16_t  fm_out[MSX_AUDIO_BUF_SIZE]; /* core1 output, then core0 mix target */
static int16_t  audio_prev[MSX_AUDIO_BUF_SIZE];
static uint32_t audio_prev_n;
static volatile uint32_t fm_job_seq, fm_done_seq;
static uint32_t fm_job_n;
static uint8_t  fm_job_log;
static bool     fm_job_render, fm_prev_rendered;
static OPLL    *fm_job_opll;
static volatile uint32_t fm_log_overflow;
static bool     fm_core1_running;
/* 2026-11-12 diagnostics (msx.fm_stats()): cumulative core0 wait for core1
 * at frame end, and core1 render time, in microseconds. */
static uint32_t fm_wait_us_total;
static volatile uint32_t fm_render_us_total;

static void fm_core1_render(void) {
    OPLL *o = fm_job_opll;
    const fm_wr_t *log = fm_log[fm_job_log];
    uint32_t n = fm_log_n[fm_job_log], k = 0;
    for (uint32_t i = 0; i < fm_job_n; i++) {
        while (k < n && log[k].pos <= i) { OPLL_writeReg(o, log[k].reg, log[k].val); k++; }
        fm_out[i] = fm_job_render ? OPLL_calc(o) : 0;
    }
    while (k < n) { OPLL_writeReg(o, log[k].reg, log[k].val); k++; }
}

/* Runs the pending job, if any (core1 only). RAM-resident, so that core1
 * touches flash only while a job is pending. */
void __attribute__((noinline)) __not_in_flash_func(msx_fm_core1_poll)(void) {
    if (fm_job_seq == fm_done_seq) return;
    uint32_t t0 = time_us_32();
    fm_core1_render();
    fm_render_us_total += time_us_32() - t0;   /* PiZero: incl. DVI interrupts */
    __dmb();
    fm_done_seq = fm_job_seq;
    __sev();
}

#if !(defined(MSX_BOARD_PIZERO) && MSX_BOARD_PIZERO)
static void __not_in_flash_func(fm_core1_main)(void) {
    multicore_lockout_victim_init();
    for (;;) {
        msx_fm_core1_poll();
        __wfe();   /* a job posted after the poll has set the event flag */
    }
}
#endif

void msx_fm_sync(void) {
    if (!fm_core1_running) return;
    /* A job takes well under one frame; 200ms means core1 is gone (e.g.
     * reset by MicroPython's soft-reboot thread teardown) — stop using it
     * rather than hang. */
    uint32_t t0 = time_us_32();
    while (fm_done_seq != fm_job_seq) {
        if (time_us_32() - t0 > 200000u) { fm_core1_running = false; return; }
        tight_loop_contents();
    }
}

static void fm_core1_start(void) {
#if defined(MSX_BOARD_PIZERO) && MSX_BOARD_PIZERO
    msx_fm_sync();                    /* DVI may be running already: keep core1 */
#else
    multicore_reset_core1();          /* also after a MicroPython soft reset */
#endif
    fm_job_seq = fm_done_seq = 0;
    fm_log_n[0] = fm_log_n[1] = 0;
    fm_log_cur = 0;
    audio_prev_n = 0;
    fm_prev_rendered = false;
#if !(defined(MSX_BOARD_PIZERO) && MSX_BOARD_PIZERO)
    /* Own stack, NOT multicore_launch_core1()'s default: this port's
     * linker script gives SCRATCH_X (the SDK's core1 stack) 0 bytes and
     * runs core0's stack across 0x2007F000-0x20082000, so the default
     * core1 SP (end of SCRATCH_X = 0x20080000) lands in the middle of
     * core0's stack — real hardware hung inside msx.init(). The render
     * path is shallow (emu2413, no recursion); 1.5KB is ample. */
    static uint32_t fm_core1_stack[384];
    multicore_launch_core1_with_stack(fm_core1_main, fm_core1_stack, sizeof(fm_core1_stack));
    fm_core1_running = true;
#endif
}

#if defined(MSX_BOARD_PIZERO) && MSX_BOARD_PIZERO
void msx_fm_core1_ready(void) { fm_core1_running = true; }
#endif

/* End of msx_run_frame(): finish the previous frame's audio (its PSG/SCC
 * samples + core1's FM render of it) into msx->audio_buf, keep this
 * frame's PSG/SCC for next time, and dispatch this frame's FM job. */
static void fm_core1_frame_end(msx_state_t *msx) {
    uint32_t n_cur = msx->audio_write_pos;
    uint32_t tw = time_us_32();
    msx_fm_sync();
    fm_wait_us_total += time_us_32() - tw;
    uint32_t n_prev = audio_prev_n;
    int32_t gain = msx->fm_gain;
    for (uint32_t i = 0; i < n_prev; i++) {
        int32_t v = audio_prev[i];
        if (fm_prev_rendered) v += ((int32_t)fm_out[i] * gain) >> 9;
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        fm_out[i] = (int16_t)v;
    }
    memcpy(audio_prev, msx->audio_buf, n_cur * sizeof(int16_t));
    audio_prev_n = n_cur;
    memcpy(msx->audio_buf, fm_out, n_prev * sizeof(int16_t));
    msx->audio_write_pos = n_prev;

    fm_job_opll   = msx->opll;
    fm_job_log    = fm_log_cur;
    fm_job_n      = n_cur;
    fm_job_render = msx->fm_active;
    fm_prev_rendered = fm_job_render;
    fm_log_cur ^= 1;
    fm_log_n[fm_log_cur] = 0;
    __dmb();
    fm_job_seq++;
    __sev();
}

uint32_t msx_fm_log_overflow(void) { return fm_log_overflow; }
void msx_fm_stats(uint32_t *wait_us, uint32_t *render_us) {
    *wait_us = fm_wait_us_total; *render_us = fm_render_us_total;
}
static void fm_log_drop_pending(void) { fm_log_n[fm_log_cur] = 0; }
#else
static void fm_log_drop_pending(void) {}
void msx_fm_sync(void) {}
uint32_t msx_fm_log_overflow(void) { return 0; }
void msx_fm_stats(uint32_t *wait_us, uint32_t *render_us) { *wait_us = 0; *render_us = 0; }
#endif

/* YM2413 data write to register fm_addr — I/O port 0x7D, or an FM-PAC's
 * memory-mapped 0x7FF5. */
static void fm_write_data(msx_state_t *msx, uint8_t data) {
    if (msx->fm_enabled && msx->opll && msx->fm_addr < 0x40) {
#if MSX_FM_ON_CORE1
        if (fm_core1_running) {
            uint16_t n = fm_log_n[fm_log_cur];
            if (n < FM_LOG_MAX) {
                fm_log[fm_log_cur][n] = (fm_wr_t){ (uint16_t)msx->audio_write_pos,
                                                    msx->fm_addr, data };
                fm_log_n[fm_log_cur] = (uint16_t)(n + 1);
            } else {
                fm_log_overflow++;
            }
        } else
#endif
        OPLL_writeReg(msx->opll, msx->fm_addr, data);
        msx->fm_active = true;
    }
}

void msx_port_write(z80 *cpu, uint8_t port, uint8_t data) {
    msx_state_t *msx = (msx_state_t *)cpu;

    switch (port) {
    /* VDP data write */
    case 0x98:
        vrEmuTms9918WriteData(msx->vdp, data);
        break;

    /* VDP register/address write */
    case 0x99:
        vrEmuTms9918WriteAddr(msx->vdp, data);
        break;

    /* PSG register select */
    case 0xA0:
        msx->psg_reg = data & 0x0F;
        PSG_writeIO(msx->psg, 0, data);
        break;

    /* PSG data write */
    case 0xA1:
        /* Register 15 (I/O Port B) bit 6 selects which joystick port
         * register 14 reads back on real MSX hardware. */
        if (msx->psg_reg == 15) {
            msx->joy_select = (data >> 6) & 1;
        }
        PSG_writeIO(msx->psg, 1, data);
        break;

    /* YM2413 (MSX-MUSIC) address / data */
    case 0x7C:
        msx->fm_addr = data;
        break;
    case 0x7D:
        fm_write_data(msx, data);
        break;

    /* PPI port A: slot select (2 bits per page) */
    case 0xA8:
        msx->slot_select = data;
        msx_rmap_update(msx);
        break;

    /* PPI port C: keyboard row select (bits 3:0) + misc */
    case 0xAA:
        msx->ppi_c  = data;
        msx->key_row = data & 0x0F;
        break;

    /* PPI control word (mode set) — accept but ignore */
    case 0xAB:
        break;

    default:
        break;
    }
}

/* -----------------------------------------------------------------------
 * msx_set_joystick
 * ----------------------------------------------------------------------- */
void msx_set_joystick(msx_state_t *msx, uint8_t port, uint8_t state) {
    if (port > 1) return;
    msx->joy_state[port] = state | 0xC0;  /* bits 6-7 always 1 (unused) */
}

/* -----------------------------------------------------------------------
 * VDP interrupt helper
 * ----------------------------------------------------------------------- */
/* TMS9918A INT enable flag is in register 1 bit 5. */
#define TMS_R1_INT_ENABLE 0x20u

static inline bool vdp_int_enabled(msx_state_t *msx) {
    return (vrEmuTms9918RegValue(msx->vdp, TMS_REG_1) & TMS_R1_INT_ENABLE) != 0;
}

/* -----------------------------------------------------------------------
 * Audio: generate PSG samples for one scanline worth of time.
 * Called once per scanline during frame execution.
 * ----------------------------------------------------------------------- */
static void audio_generate_scanline(msx_state_t *msx) {
    /* 2026-11-09: audio_buf is now SIGNED, centered on 0 (the PWM ISR in
     * modmsx.c adds the midpoint back). PSG_calc() is unipolar (0..~12240),
     * so its DC is removed with a one-pole high-pass (~3.4Hz at ~22kHz,
     * Q8 state) before the bipolar built-in SCC is mixed in. */
    /* 2026-11-11: exactly MSX_AUDIO_RATE/MSX_FPS samples per frame
     * (~1.93 per active line, fraction carried across lines/frames) —
     * was a fixed 2 per line = 384/frame vs the ~370 the ISR consumes. */
    msx->audio_acc += MSX_AUDIO_RATE;
    while (msx->audio_acc >= MSX_FPS * MSX_LINES_ACTIVE) {
        msx->audio_acc -= MSX_FPS * MSX_LINES_ACTIVE;
        if (msx->audio_write_pos < MSX_AUDIO_BUF_SIZE) {
            int32_t psg = PSG_calc(msx->psg);
            msx->psg_dc += ((psg << 8) - msx->psg_dc) >> 10;
            int32_t mix = psg - (msx->psg_dc >> 8);
            if (msx->psg_gain != 256) mix = (mix * (int32_t)msx->psg_gain) >> 8;
            if (msx->scc_internal && (msx->scc_reg[0x0F] & 0x1F)) {
                mix += (scc_render(msx) * (int32_t)msx->scc_gain) >> 8;
            }
#if !MSX_FM_ON_CORE1
            if (msx->fm_active) {
                /* emu2413: one loud melody channel swings ~+-4000, about
                 * twice a PSG channel (+-2040 after DC removal), so the
                 * default gain (256) halves it. (On hardware: same mix, on
                 * core1's output in fm_core1_frame_end().) */
                mix += ((int32_t)OPLL_calc(msx->opll) * (int32_t)msx->fm_gain) >> 9;
            }
#endif
            if (mix > 32767) mix = 32767;
            if (mix < -32768) mix = -32768;
            msx->audio_buf[msx->audio_write_pos++] = (int16_t)mix;
        }
    }
}

/* -----------------------------------------------------------------------
 * msx_init
 * ----------------------------------------------------------------------- */
void msx_init(msx_state_t *msx) {
    /* Free any VDP/PSG/cart heap allocations from a previous msx_init()
     * call before the memset() below drops those pointers — otherwise
     * every re-init (e.g. re-running the MicroPython script without a
     * hardware reset in between) permanently leaks ~16.8KB from the
     * small (tens of KB) C heap. Safe to call unconditionally: on the
     * very first-ever call, msx is all-zero static/BSS memory already,
     * so vdp/psg/cart are NULL and msx_destroy() is a no-op. */
    msx_destroy(msx);

    memset(msx, 0, sizeof(*msx));

    msx->scc_internal = true;   /* built-in SCC on by default */
    msx->scc_gain     = 256;
    msx->psg_gain     = 256;

    /* Build RGB565 palette */
    for (int i = 0; i < 16; i++) {
        msx->palette565[i] = rgb888_to_565be(tms_palette_rgb888[i]);
    }

#ifndef MSX_BOARD_PIZERO
    /* Precompute display-scale column mapping (avoids a division per pixel) */
    for (int ox = 0; ox < MSX_DISP_W; ox++) {
        msx->disp_col_src[ox] = (uint16_t)(ox * MSX_SCREEN_W / MSX_DISP_W);
    }
#endif

    /* Initialize VDP */
    msx->vdp = vrEmuTms9918New();

    /* Initialize PSG. Real MSX hardware feeds the AY-3-8910/YM2149 with
     * half the Z80 clock (3.579545MHz / 2 = 1.789772MHz) — passing the
     * full Z80 clock here (as emu2149's `clock` parameter, with
     * clk_div left at its default disabled state) doubled every tone
     * generator's computed frequency, making all PSG output sound
     * roughly an octave too high. */
    msx->psg = PSG_new(MSX_CLOCK_HZ / 2, MSX_AUDIO_RATE);
    PSG_setVolumeMode(msx->psg, 1);  /* YM2149 volume table */

    /* YM2413 (~3.4KB). Static storage, NOT the C heap: a first try with
     * OPLL_new() at boot left the 64KB C heap without the contiguous 32KB
     * msx_cart_alloc() needs for small carts (real hardware: "cart_alloc
     * failed" swapping to ANTADV.ROM). Runs internally at clk/72
     * (~49.7kHz), sampled at MSX_AUDIO_RATE (no rate converter — see
     * emu2413.c's local-changes note). */
    static OPLL s_opll;
#if MSX_FM_ON_CORE1
    fm_core1_start();                 /* resets core1 first: it may hold s_opll */
#endif
    OPLL_init(&s_opll, MSX_CLOCK_HZ, MSX_AUDIO_RATE);
    msx->opll = &s_opll;
    msx->fm_enabled = true;
    msx->fm_gain    = 256;
    /* quality=1 (emu2149's oversampling rate converter) was tried to
     * reduce aliasing, but its ~20 update_output() calls per PSG_calc()
     * (vs 1 at quality=0) measurably slowed msx_run_frame(), which — since
     * MSX music sequencers are driven by the frame interrupt — was
     * perceived as BGM playing at the wrong tempo. Left at the default 0
     * (nearest-neighbor) to keep emulation speed correct. */

    /* Initialize Z80 */
    z80_init(&msx->cpu);
    msx->cpu.read_byte  = msx_mem_read;
    msx->cpu.write_byte = msx_mem_write;
    msx->cpu.port_in    = msx_port_read;
    msx->cpu.port_out   = msx_port_write;
    msx->cpu.userdata   = msx;

    /* Keyboard all keys released (active-low: 0xFF = no key) */
    memset(msx->key_matrix, 0xFF, sizeof(msx->key_matrix));

    /* Joystick: nothing pressed (active-low: 0xFF = neutral) */
    msx->joy_state[0] = 0xFF;
    msx->joy_state[1] = 0xFF;
    msx->joy_select   = 0;

    /* Default slot layout: BIOS in all pages until BIOS overrides */
    msx->slot_select = 0x00;  /* slot 0 everywhere; BIOS will set up RAM */

    msx->audio_samples_per_frame = MSX_AUDIO_RATE / MSX_FPS;
    msx->initialized = true;
}

/* -----------------------------------------------------------------------
 * msx_load_bios
 * ----------------------------------------------------------------------- */
bool msx_load_bios(msx_state_t *msx, const uint8_t *data, uint32_t size) {
    if (!msx->initialized || !data || size < 0x4000 || size > MSX_BIOS_SIZE) {
        return false;
    }
    memcpy(msx->bios, data, size);
    msx->bios_loaded = true;
    return true;
}

/* Direct pointer to the 32KB BIOS buffer (msx->bios), for zero-copy
 * loading — see msx_mark_bios_loaded()'s comment. Always valid once
 * msx_init() has run (bios[] is part of the static msx_state_t, not
 * separately allocated). */
uint8_t *msx_get_bios_ptr(msx_state_t *msx) {
    return msx->bios;
}

/* Companion to msx_get_bios_ptr(): call after writing the BIOS image
 * directly into that buffer (e.g. via Python's f.readinto(msx.get_bios_
 * view())) instead of going through msx_load_bios()'s own memcpy — same
 * size validation as msx_load_bios(), just without copying data that's
 * already in place. Exists because MicroPython's GC heap on this board is
 * tight enough that even a single ~32KB scratch bytearray for
 * msx_load_bios()'s `data` argument was observed to fail allocation on
 * real hardware; reading straight into msx->bios (already-resident,
 * always-there memory) avoids needing that scratch buffer at all — same
 * zero-copy principle as msx_get_ram_ptr()/msx_get_vram_ptr() for
 * save-states. */
bool msx_mark_bios_loaded(msx_state_t *msx, uint32_t size) {
    if (!msx->initialized || size < 0x4000 || size > MSX_BIOS_SIZE) {
        return false;
    }
    msx->bios_loaded = true;
    return true;
}

/* -----------------------------------------------------------------------
 * msx_load_cart
 * ----------------------------------------------------------------------- */

/* 2026-11-30: a 32KB PLAIN image whose two halves are identical is a 16KB
 * ROM dumped (or distributed) twice; treat it as 16KB so cart_page_ptr()
 * mirrors it through the whole slot, as on the real cartridge (Zenji's
 * code runs from page 0). The allocation stays 32KB (cart_alloc_cap[]);
 * only the visible size changes. */
static void plain_mirror_fixup(msx_state_t *msx, uint8_t slot) {
    if (msx->cart_type[slot] != MSX_MAPPER_PLAIN || msx->cart_paged[slot] ||
        msx->cart_size[slot] != 0x8000u || !msx->cart[slot]) return;
    if (memcmp(msx->cart[slot], msx->cart[slot] + 0x4000, 0x4000) == 0)
        msx->cart_size[slot] = 0x4000u;
}

bool msx_load_cart(msx_state_t *msx, uint8_t slot, const uint8_t *data,
                   uint32_t size, uint8_t mapper) {
    if (!msx->initialized || slot > 1 || !data || size == 0) return false;
    if (size > MSX_CART_MAX_SIZE) return false;

    /* Free previous cart if any */
    msx_eject_cart(msx, slot);
    /* A small in-RAM cart never touches cart_cache[] — free it explicitly
     * (msx_eject_cart() no longer does, to let a paged-to-paged swap
     * reuse it instead — see that function's comment) so it doesn't sit
     * around permanently reserved out of the small-cart C-heap budget. */
    free(msx->cart_cache[slot]);
    msx->cart_cache[slot] = NULL;

    msx->cart[slot] = (uint8_t *)cheap_malloc(size);
    if (!msx->cart[slot]) return false;

    memcpy(msx->cart[slot], data, size);
    msx->cart_size[slot] = size;

    /* Auto-detect mapper if caller requests it */
    msx->cart_type[slot] = (mapper == MSX_MAPPER_PLAIN && size > 0x8000)
                            ? detect_mapper(data, size)
                            : mapper;
    plain_mirror_fixup(msx, slot);

    /* Initialize bank registers: page 0 maps to ROM page 0, etc. */
    cart_default_banks(msx, slot);
    fmpac_prepare(msx, slot);
    msx_rmap_update(msx);

    return true;
}

/* -----------------------------------------------------------------------
 * msx_cart_alloc / msx_cart_finalize
 *
 * Two-phase, zero-copy alternative to msx_load_cart() for callers that
 * can't hand over a `data` pointer with the whole cart already in a
 * Python-owned buffer — msx_cart_alloc() mallocs msx->cart[slot] and
 * returns it so the caller can write the ROM directly into that memory
 * (e.g. via Python's f.readinto(memoryview) straight from SD), then
 * msx_cart_finalize() does the mapper-detect/bank-init work
 * msx_load_cart() normally does right after its memcpy. Exists for the
 * same reason as msx_get_bios_ptr()/msx_mark_bios_loaded(): a full-size
 * (up to 32KB) Python scratch bytearray for msx_load_cart()'s `data`
 * argument was observed to fail allocation on this board's GC heap even
 * right after gc.collect(); writing straight into the already-malloc'd
 * msx->cart[slot] avoids needing that scratch buffer at all.
 * ----------------------------------------------------------------------- */
uint8_t *msx_cart_alloc(msx_state_t *msx, uint8_t slot, uint32_t size) {
    if (!msx->initialized || slot > 1 || size == 0 || size > MSX_CART_MAX_SIZE) {
        return NULL;
    }
    /* Deliberately NOT msx_eject_cart(msx, slot) here — that would free()
     * cart[slot], which is exactly the malloc()/free() cycle this
     * function exists to avoid (see cart_alloc_cap[]'s comment in
     * msx_core.h). cart_cache[slot] IS still freed explicitly right here
     * though (unlike msx_eject_cart(), which now preserves it for
     * msx_load_cart_paged() to reuse — see that function's comment): a
     * small in-RAM cart never touches it, so it shouldn't sit around
     * permanently reserved out of the small-cart C-heap budget. */
    free(msx->cart_cache[slot]);
    msx->cart_cache[slot] = NULL;
    msx->cart_paged[slot] = false;
    msx->cart_xip[slot] = NULL;
    cart_reset_page_state(msx, slot);

    if (!(msx->cart[slot] && msx->cart_alloc_cap[slot] >= size)) {
        /* No existing block, or it's too small — round small carts up to
         * MSX_CART_INRAM_MAX so this capacity, once established, covers
         * every future in-RAM cart on this slot (the common case: nothing
         * bigger than that is ever routed here — see MSX_CART_INRAM_MAX's
         * comment). Bigger requests (rare/unused in practice) just get
         * exactly what they ask for, no reuse benefit either way. */
        uint32_t new_cap = (size <= MSX_CART_INRAM_MAX) ? MSX_CART_INRAM_MAX : size;
        uint8_t *fresh = (uint8_t *)cheap_malloc(new_cap);
        if (!fresh) return NULL;
        cart_rom_free(msx->cart[slot]);
        msx->cart[slot] = fresh;
        msx->cart_alloc_cap[slot] = new_cap;
    }
    msx->cart_size[slot] = size;
    return msx->cart[slot];
}

uint8_t *msx_cart_alloc_exact(msx_state_t *msx, uint8_t slot, uint32_t size) {
    if (!msx->initialized || slot > 1 || size == 0 || size > MSX_CART_INRAM_MAX) return NULL;
    msx_eject_cart(msx, slot);
    free(msx->cart_cache[slot]);
    msx->cart_cache[slot] = NULL;
    msx->cart[slot] = (uint8_t *)cheap_malloc(size);
    if (!msx->cart[slot]) return NULL;
    msx->cart_alloc_cap[slot] = size;
    msx->cart_size[slot] = size;
    return msx->cart[slot];
}

/* Like msx_cart_alloc_exact(), but the ROM (<= 32KB) stays where it is, in
 * flash: no C heap. Follow with msx_cart_finalize(). */
bool msx_set_cart_rom(msx_state_t *msx, uint8_t slot, const uint8_t *rom, uint32_t size) {
    if (!msx->initialized || slot > 1 || !rom || size == 0 || size > MSX_CART_INRAM_MAX) return false;
    msx_eject_cart(msx, slot);
    free(msx->cart_cache[slot]);
    msx->cart_cache[slot] = NULL;
    msx->cart[slot] = (uint8_t *)rom;
    msx->cart_alloc_cap[slot] = 0;   /* never reused as a RAM buffer */
    msx->cart_size[slot] = size;
    return true;
}

bool msx_cart_finalize(msx_state_t *msx, uint8_t slot, uint8_t mapper) {
    if (!msx->initialized || slot > 1 || !msx->cart[slot]) return false;
    uint32_t size = msx->cart_size[slot];

    msx->cart_type[slot] = (mapper == MSX_MAPPER_PLAIN && size > 0x8000)
                            ? detect_mapper(msx->cart[slot], size)
                            : mapper;
    plain_mirror_fixup(msx, slot);

    cart_default_banks(msx, slot);
    fmpac_prepare(msx, slot);
    msx_rmap_update(msx);

    return true;
}

/* -----------------------------------------------------------------------
 * msx_set_cart_fetch_cb / msx_load_cart_paged
 * ----------------------------------------------------------------------- */
void msx_set_cart_fetch_cb(msx_state_t *msx, msx_cart_fetch_fn cb, void *userdata) {
    msx->cart_fetch_cb       = cb;
    msx->cart_fetch_userdata = userdata;
}

/* See cart_bankswitch_count/cart_fetch_count's comment above
 * cart_page_refill(). Cumulative since boot — callers typically sample
 * the delta over a known interval (e.g. msx_main.py's periodic FPS print)
 * to get a fetches/sec figure comparable against the FPS drop. */
void msx_get_cart_fetch_stats(msx_state_t *msx, uint32_t *bankswitch_count,
                               uint32_t *fetch_count) {
    (void)msx;
    if (bankswitch_count) *bankswitch_count = cart_bankswitch_count;
    if (fetch_count) *fetch_count = cart_fetch_count;
}

bool msx_load_cart_paged(msx_state_t *msx, uint8_t slot, uint32_t total_size,
                          uint8_t mapper) {
    if (!msx->initialized || slot > 1 || total_size == 0) return false;
    if (mapper == MSX_MAPPER_PLAIN) return false;  /* paging needs banking */

    /* Free previous cart if any (either mode). msx_eject_cart()
     * deliberately does NOT free cart_cache[slot] — see its own comment —
     * so a paged-to-paged swap (e.g. Swap Cartridge from one Mega ROM to
     * another) reuses the same block below instead of free()ing and
     * malloc()ing the identical size straight back. */
    msx_eject_cart(msx, slot);

    if (!msx->cart_cache[slot]) {
        msx->cart_cache[slot] = (uint8_t *)cheap_malloc((4u + MSX_CART_VICTIM_SLOTS) * MSX_CART_PAGE_SIZE);
        if (!msx->cart_cache[slot]) return false;
    }

    msx->cart_paged[slot] = true;
    msx->cart_size[slot]  = total_size;
    msx->cart_type[slot]  = mapper;

    /* Same initial bank state as msx_load_cart(): page N maps to ROM
     * page N. Force an initial synchronous fetch for all 4 windows so
     * the cache holds valid data before the CPU executes anything. */
    cart_default_banks(msx, slot);
    fmpac_prepare(msx, slot);

    cart_reset_page_state(msx, slot);
    for (uint8_t win = 0; win < 4; win++) {
        msx->cart_win[slot][win] = &msx->cart_cache[slot][(uint32_t)win * MSX_CART_PAGE_SIZE];
    }
    cart_refill_all(msx, slot);
    msx_rmap_update(msx);

    return true;
}

/* -----------------------------------------------------------------------
 * msx_load_cart_xip — see msx_core.h
 * ----------------------------------------------------------------------- */
bool msx_load_cart_xip(msx_state_t *msx, uint8_t slot, const uint8_t *rom,
                       uint32_t total_size, uint8_t mapper) {
    if (!msx->initialized || slot > 1 || !rom || total_size == 0) return false;
    if (mapper == MSX_MAPPER_PLAIN) return false;

    msx_eject_cart(msx, slot);   /* keeps cart_cache[] for a later paged load */

    msx->cart_paged[slot] = true;
    msx->cart_xip[slot]   = rom;
    msx->cart_size[slot]  = total_size;
    msx->cart_type[slot]  = mapper;
    cart_default_banks(msx, slot);
    fmpac_prepare(msx, slot);

    cart_reset_page_state(msx, slot);
    cart_refill_all(msx, slot);
    msx_rmap_update(msx);
    return true;
}

/* -----------------------------------------------------------------------
 * msx_eject_cart
 * ----------------------------------------------------------------------- */
void msx_eject_cart(msx_state_t *msx, uint8_t slot) {
    if (slot > 1) return;
    /* Silence an external SCC that was being driven by this cart. */
    if (msx->cart_type[slot] == MSX_MAPPER_KONAMI_SCC) scc_reset(msx);
    /* Genuinely frees cart[slot] (unlike msx_cart_alloc()'s own internal
     * cleanup, which deliberately keeps reusing this block across swaps —
     * see cart_alloc_cap[]'s comment in msx_core.h). Called here for a
     * real "nothing loaded" state and (from Python, e.g.
     * mp/msx_mode_switch.py's swap_cartridge()) unconditionally before
     * every cart load, regardless of which mode comes next.
     *
     * cart_cache[slot] is deliberately NOT freed here, unlike cart[]
     * above — real-hardware finding (2026-09-20): this general eject is
     * called from Python *before* load_cart_smart()/load_cart_paged()
     * even knows whether the next load will be paged again, so freeing
     * cart_cache[] unconditionally here defeated msx_load_cart_paged()'s
     * own "reuse this fixed-size block across paged-to-paged swaps"
     * fix — every Swap Cartridge between two Mega ROMs still hit the
     * exact free-then-immediately-need-the-same-size C-heap
     * fragmentation failure that fix exists to avoid (see
     * msx_load_cart_paged()'s comment), just one level up the call
     * chain. Deferred instead to whichever load actually runs next:
     * msx_load_cart_paged() reuses it if still present; msx_load_cart()
     * (below) frees it explicitly, since a small in-RAM cart never
     * touches it and permanently reserving it there would eat into the
     * small-cart C-heap budget instead. */
    cart_rom_free(msx->cart[slot]);
    msx->cart[slot]         = NULL;
    msx->cart_alloc_cap[slot] = 0;
    msx->cart_paged[slot] = false;
    msx->cart_xip[slot] = NULL;     /* flash-resident, never free()'d */
    msx->cart_size[slot] = 0;
    msx->cart_type[slot] = MSX_MAPPER_PLAIN;
    fmpac_prepare(msx, slot);           /* frees the FM-PAC SRAM if unused now */
    memset(msx->cart_bank[slot], 0, sizeof(msx->cart_bank[slot]));
    cart_reset_page_state(msx, slot);
    msx_rmap_update(msx);
    // 2026-10-05 TRIED AND REVERTED: briefly force-freed cart_cache[slot]
    // here too, to test whether a real-hardware core1 (DVI) crash on
    // paged Mega ROM loads was specific to the reuse path (vs. a fresh
    // malloc() of the same size). Result: forcing a fresh allocation
    // every time did NOT prevent the crash — it then hit on the FIRST
    // paged load too (previously 100% reliable), across 3 separate fresh
    // boots. This disproves "reuse vs fresh" as the deciding factor; the
    // crash looks probabilistic/timing-dependent rather than tied to
    // which code path allocates the buffer. Reverted — the reuse
    // optimization is genuinely needed (see this function's own comment)
    // and wasn't the cause.
}

/* -----------------------------------------------------------------------
 * msx_reset
 * ----------------------------------------------------------------------- */
void msx_reset(msx_state_t *msx) {
    /* Z80 reset: PC = 0, registers cleared */
    z80_init(&msx->cpu);
    msx->cpu.read_byte  = msx_mem_read;
    msx->cpu.write_byte = msx_mem_write;
    msx->cpu.port_in    = msx_port_read;
    msx->cpu.port_out   = msx_port_write;
    msx->cpu.userdata   = msx;

    vrEmuTms9918Reset(msx->vdp);
    PSG_reset(msx->psg);

    msx->slot_select    = 0x00;
    msx->key_row        = 0;
    msx->ppi_c          = 0;
    msx->psg_reg        = 0;
    msx->frame_tcycles  = 0;
    msx->current_line   = 0;
    msx->audio_write_pos = 0;

    memset(msx->key_matrix, 0xFF, sizeof(msx->key_matrix));

    msx->joy_state[0] = 0xFF;
    msx->joy_state[1] = 0xFF;
    msx->joy_select   = 0;

    msx_fdc_reset(&msx->fdc);

    /* SCC: shadow cleared and the external chip reset (sound off). Mapper
     * banks back to power-on 0-3 for SCC carts (also disables the SCC
     * window) — real cartridges reset their selectors on /RESET too. Left
     * as-is for the other mappers to keep their existing behavior. */
    for (uint8_t sl = 0; sl < 2; sl++) {
        if (msx->cart_type[sl] != MSX_MAPPER_KONAMI_SCC &&
            msx->cart_type[sl] != MSX_MAPPER_RTYPE &&
            msx->cart_type[sl] != MSX_MAPPER_FMPAC) continue;
        cart_default_banks(msx, sl);
        cart_refill_all(msx, sl);
    }
    scc_reset(msx);

    msx_fm_sync();
    fm_log_drop_pending();            /* drop writes logged before the reset */
    if (msx->opll) OPLL_reset(msx->opll);
    msx->fm_active = false;
    msx->fm_addr   = 0;
    msx_rmap_update(msx);
}

/* -----------------------------------------------------------------------
 * msx_setup_display
 * ----------------------------------------------------------------------- */
void msx_setup_display(msx_state_t *msx, void *spi_inst,
                       uint8_t cs_pin, uint8_t dc_pin) {
    msx->spi_inst     = spi_inst;
    msx->spi_cs_pin   = cs_pin;
    msx->spi_dc_pin   = dc_pin;
    msx->display_ready = (spi_inst != NULL);
}

/* -----------------------------------------------------------------------
 * msx_run_frame
 * Run one complete NTSC frame.
 * Returns: number of audio samples generated this frame.
 * ----------------------------------------------------------------------- */
uint32_t msx_run_frame(msx_state_t *msx) {
    if (!msx->initialized || !msx->bios_loaded) return 0;

    msx->audio_write_pos = 0;  /* reset per-frame audio buffer */
    /* Safety net for state changed from Python between frames (cart
     * load/eject, msx.slot_select poke, FDC enable, state load). */
    msx_rmap_update(msx);

    /* Render into the buffer NOT currently exposed to the display/render
     * functions, so a concurrent DMA transfer of the previous frame can't
     * race with these writes. */
    uint16_t *wbuf = msx->framebuf[1 - msx->framebuf_ready_idx];

    for (uint32_t line = 0; line < MSX_LINES_TOTAL; line++) {
        /* Run Z80 for one scanline worth of T-states */
        unsigned long cycles_before = msx->cpu.cyc;
        while ((msx->cpu.cyc - cycles_before) < MSX_TCYCLES_LINE) {
            z80_step(&msx->cpu);
        }

        /* Render active scanline into framebuf */
        if (line < MSX_LINES_ACTIVE) {
            vrEmuTms9918ScanLine(msx->vdp, (uint8_t)line, msx->scanline_buf);
            uint16_t *dst = wbuf + line * MSX_SCREEN_W;
            for (int x = 0; x < MSX_SCREEN_W; x++) {
                dst[x] = msx->palette565[msx->scanline_buf[x] & 0x0F];
            }
            /* Generate audio for this active scanline */
            audio_generate_scanline(msx);
        }

        /* Assert VDP interrupt after last active line */
        if (line == MSX_LINES_ACTIVE && vdp_int_enabled(msx)) {
            z80_gen_int(&msx->cpu, 0xFF);
        }
    }

    msx->frame_tcycles = (uint32_t)msx->cpu.cyc;
    msx->framebuf_ready_idx = 1 - msx->framebuf_ready_idx;  /* publish this frame */
#if MSX_FM_ON_CORE1
    if (fm_core1_running) fm_core1_frame_end(msx);
#endif
    return msx->audio_write_pos;
}

/* -----------------------------------------------------------------------
 * ILI9341 SPI helpers + DMA rendering (Pico SDK only)
 * ----------------------------------------------------------------------- */
#if HAVE_PICO_SDK

static int msx_dma_chan = -1;  /* claimed once, reused every frame */

/* --- Low-level SPI helpers (blocking, used only for commands) --- */

static inline void _ili_cs(msx_state_t *msx, bool low) {
    gpio_put(msx->spi_cs_pin, low ? 0 : 1);
}
static inline void _ili_dc(msx_state_t *msx, bool data) {
    gpio_put(msx->spi_dc_pin, data ? 1 : 0);
}
static void _ili_cmd(msx_state_t *msx, uint8_t cmd) {
    _ili_dc(msx, false);
    _ili_cs(msx, true);
    spi_write_blocking((spi_inst_t *)msx->spi_inst, &cmd, 1);
    _ili_cs(msx, false);
}
static void _ili_data(msx_state_t *msx, const uint8_t *d, size_t n) {
    _ili_dc(msx, true);
    _ili_cs(msx, true);
    spi_write_blocking((spi_inst_t *)msx->spi_inst, d, n);
    _ili_cs(msx, false);
}
static void _ili_data1(msx_state_t *msx, uint8_t v) {
    _ili_data(msx, &v, 1);
}

/* Set ILI9341 pixel window (CASET + PASET + RAMWR). CS stays LOW for pixel data. */
static void _ili_set_window(msx_state_t *msx,
                             uint16_t x0, uint16_t y0,
                             uint16_t x1, uint16_t y1) {
    uint8_t buf[4];

    buf[0]=x0>>8; buf[1]=x0; buf[2]=x1>>8; buf[3]=x1;
    _ili_cmd(msx, 0x2A); _ili_data(msx, buf, 4);  /* CASET */

    buf[0]=y0>>8; buf[1]=y0; buf[2]=y1>>8; buf[3]=y1;
    _ili_cmd(msx, 0x2B); _ili_data(msx, buf, 4);  /* PASET */

    _ili_cmd(msx, 0x2C);   /* RAMWR — CS will be pulled low by DMA caller */
}

/* -----------------------------------------------------------------------
 * msx_boost_peri_clock
 * ----------------------------------------------------------------------- */
void msx_boost_peri_clock(void) {
    uint32_t sys_hz = clock_get_hz(clk_sys);
    clock_configure(clk_peri,
                     0,
                     CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS,
                     sys_hz,
                     sys_hz);
}

/* -----------------------------------------------------------------------
 * msx_boost_dma_priority
 * ----------------------------------------------------------------------- */
void msx_boost_dma_priority(void) {
    busctrl_hw->priority = BUSCTRL_BUS_PRIORITY_DMA_R_BITS |
                            BUSCTRL_BUS_PRIORITY_DMA_W_BITS;
}

/* -----------------------------------------------------------------------
 * msx_init_display_hardware
 * Full ILI9341 initialization. Call once at startup.
 * ----------------------------------------------------------------------- */
void msx_init_display_hardware(msx_state_t *msx,
                                uint8_t spi_id, uint32_t baudrate,
                                uint8_t mosi_pin, uint8_t sck_pin,
                                uint8_t cs_pin,  uint8_t dc_pin,
                                uint8_t rst_pin, uint8_t bl_pin,
                                uint16_t lcd_w, uint16_t lcd_h,
                                bool rotate_180) {
    spi_inst_t *spi = (spi_id == 0) ? spi0 : spi1;

    /* Store config */
    msx->spi_inst    = spi;
    msx->spi_cs_pin  = cs_pin;
    msx->spi_dc_pin  = dc_pin;
    msx->spi_rst_pin = rst_pin;
    msx->spi_bl_pin  = bl_pin;
    msx->spi_baudrate = baudrate;
    /* Clamp to the compile-time max (LCD_W/LCD_H) — that's also the size
     * of the static black_row clear buffer below. */
    msx->lcd_w = (lcd_w > 0 && lcd_w <= LCD_W) ? lcd_w : LCD_W;
    msx->lcd_h = (lcd_h > 0 && lcd_h <= LCD_H) ? lcd_h : LCD_H;
    msx->rotate_180 = rotate_180;

    /* Configure control GPIO (CS, DC, BL) — keep RST separate, see below */
    gpio_init(cs_pin);  gpio_set_dir(cs_pin,  GPIO_OUT); gpio_put(cs_pin,  1);
    gpio_init(dc_pin);  gpio_set_dir(dc_pin,  GPIO_OUT); gpio_put(dc_pin,  0);
    gpio_init(bl_pin);  gpio_set_dir(bl_pin,  GPIO_OUT); gpio_put(bl_pin,  0);

    /* Ensure SPI function pins are correct (may already be set by MicroPython) */
    gpio_set_function(mosi_pin, GPIO_FUNC_SPI);
    gpio_set_function(sck_pin,  GPIO_FUNC_SPI);

    /* SPI1_RX (GP12) doubles as SD-MISO; a pull-up ensures the line reads
     * 0xFF when the SD card tri-states MISO (CS deasserted).  Without this,
     * a floating MISO can appear as 0x00, causing sdcard.cmd() to return a
     * false "OK" and sdcard.readinto() to time out waiting for a 0xFE token.
     * gpio_set_function() in spi_init() preserves the pull-up bit, so this
     * survives subsequent machine.SPI.init() calls in the SD driver. */
    if (spi == spi1) {
        gpio_pull_up(12);   /* SPI1_RX = GP12 = SD MISO */
    }

    /* Configure SPI without calling spi_init().
     * spi_init() resets and re-enables the peripheral; when MicroPython's
     * machine.SPI already owns SPI1 (shared SD card bus), resetting it
     * destroys the Python driver state and breaks subsequent SD reads.
     * Python's spi_init already set the format and enabled the peripheral;
     * we only need to set the target baudrate and ensure DMA/SSE bits. */
    spi_set_baudrate(spi, baudrate);
    spi_set_format(spi, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    hw_set_bits(&spi_get_hw(spi)->dmacr,
                SPI_SSPDMACR_TXDMAE_BITS | SPI_SSPDMACR_RXDMAE_BITS);
    hw_set_bits(&spi_get_hw(spi)->cr1, SPI_SSPCR1_SSE_BITS);

    /* Hardware reset — rst_pin (GP7) is a dedicated GPIO, not shared with SPI.
     * Leave it as GPIO_OUT HIGH after the reset pulse. */
    gpio_init(rst_pin); gpio_set_dir(rst_pin, GPIO_OUT); gpio_put(rst_pin, 1);
    gpio_put(rst_pin, 0); sleep_ms(10);
    gpio_put(rst_pin, 1); sleep_ms(120);

    /* ILI9341 init sequence (matches ili9341.py on this board) */
    _ili_cmd(msx, 0x01);   /* SWRESET */
    sleep_ms(150);
    _ili_cmd(msx, 0x11);   /* SLPOUT */
    sleep_ms(255);

    _ili_cmd(msx, 0x3A); _ili_data1(msx, 0x55); /* PIXFMT: 16-bit RGB565 */
    /* MADCTL: 0x28 = normal landscape (MV=1,BGR=1, matches st7796.py/
     * ili9341.py); 0xE8 additionally inverts MX+MY for a 180° flip while
     * staying in landscape (MV/BGR unchanged) — CASET/PASET addressing
     * and the centering math below are unaffected either way. */
    _ili_cmd(msx, 0x36); _ili_data1(msx, msx->rotate_180 ? 0xE8 : 0x28);
    _ili_cmd(msx, 0x29);                         /* DISPON */
    sleep_ms(20);

    /* Clear screen to black — msx->lcd_w × msx->lcd_h pixels, one row at
     * a time. black_row is sized for the compile-time max (LCD_W); a
     * smaller runtime panel just uses a prefix of it per row. */
    _ili_set_window(msx, 0, 0, msx->lcd_w - 1, msx->lcd_h - 1);
    _ili_dc(msx, true);
    _ili_cs(msx, true);
    static const uint8_t black_row[LCD_W * 2] = {0};  /* zeros in flash */
    for (int row = 0; row < msx->lcd_h; row++) {
        spi_write_blocking(spi, black_row, (size_t)msx->lcd_w * 2u);
    }
    _ili_cs(msx, false);

    /* Backlight on */
    gpio_put(bl_pin, 1);

    msx->display_ready = true;
}

/* 2026-09-04: LCD (msx_render_to_display_1to1()) and HDMI
 * (msx_render_to_hdmi()) share the same physical SPI bus AND the same
 * msx_dma_chan (see hdmi_apply_spi_settings()'s comment — this has always
 * been true for the blocking HDMI path too). Now that HDMI also leaves a
 * DMA transfer in-flight (asynchronous, like the LCD path already did —
 * see msx_render_to_hdmi()'s comment for why), whichever of the two CS
 * pins is currently asserted must be tracked so the *next* function to
 * touch the bus — LCD or HDMI, in either order, regardless of
 * hdmi_frame_skip — can correctly wait for it and deassert the right pin
 * before reconfiguring the bus for itself. -1 = bus currently idle. */
static int dma_active_cs_pin = -1;

/* Waits for any in-flight DMA + SPI shift-register activity left by a
 * PREVIOUS call (LCD or HDMI, whichever used the bus last) to fully
 * finish, and deasserts its CS pin. Must be called at the top of every
 * function that is about to reconfigure/use the shared spi_inst/
 * msx_dma_chan, before touching either — unlike msx_wait_display() (the
 * Python-facing version below), this does NOT check msx->display_ready,
 * since it must also work when only HDMI (no LCD) is active. */
static inline void _spi_dma_wait(spi_inst_t *spi) {
    if (msx_dma_chan >= 0 && dma_channel_is_busy(msx_dma_chan)) {
        dma_channel_wait_for_finish_blocking(msx_dma_chan);
    }
    while (spi_is_busy(spi)) { tight_loop_contents(); }
    while (spi_is_readable(spi)) { (void)spi_get_hw(spi)->dr; }
    if (dma_active_cs_pin >= 0) {
        gpio_put((uint)dma_active_cs_pin, 1);
        dma_active_cs_pin = -1;
    }
}

/* -----------------------------------------------------------------------
 * msx_wait_display — wait for any in-flight DMA transfer (LCD or HDMI,
 * see _spi_dma_wait()'s comment above) to finish. Exposed to Python;
 * called after render_to_display_1to1()/render_to_hdmi() and before any
 * SD card access.
 *
 * 2026-09-06: now also checks hdmi_ready, not just display_ready. Used to
 * be display_ready-only "purely for backward compatibility", documented
 * right here as meaning "a no-op without an LCD configured" — real-
 * hardware finding: that gap is a genuine bug, not a harmless
 * simplification. msx_render_to_hdmi_raw332() (menu/UI frames) leaves its
 * DMA transfer in-flight the same way msx_render_to_hdmi() does — at
 * 8MHz baud, a full ~49KB frame takes ~49ms to actually finish clocking
 * out. Every caller that shows a menu screen then immediately does
 * SD-heavy work right after (the boot-time ROM selector -> load_cart_
 * smart(), or msx_runtime_menu.py's "Loading…"/"Saving…" draws ->
 * cart/state I/O) calls this function expecting it to actually drain
 * that transfer first — hdmi_suspend()'s own fixed 20ms settling pause
 * (msx_menu.py) is nowhere near enough. With the old display_ready-only
 * guard, a display=hdmi (no LCD) session got no draining at all here:
 * the SD driver's spi.init() call could reconfigure the same physical
 * SPI1 peripheral's baud/mode registers *while* the previous menu
 * frame's DMA transfer was still actively clocking bits out — observed
 * on real hardware as picture corruption right after the boot ROM
 * selector, degrading into a full "No Signal". msx->spi_inst is
 * guaranteed non-NULL whenever hdmi_ready is true (msx_init_hdmi_output()
 * sets it unconditionally — see its own comment), so this is safe.
 * ----------------------------------------------------------------------- */
void msx_wait_display(msx_state_t *msx) {
    // 2026-09-30 real-hardware finding: disp_dvi.c also sets
    // display_ready=true ("reused as the generic 'a display backend is
    // up' flag" — see its own comment), which broke the invariant this
    // function's 2026-09-06 comment above documents as making it safe
    // ("msx->spi_inst is guaranteed non-NULL whenever [this guard passes]").
    // DVI never sets spi_inst (it doesn't use SPI at all — PIO/DMA only),
    // so with display_ready=true from DVI, this fell through to
    // _spi_dma_wait(NULL) -> spi_is_busy(NULL) -> a NULL-pointer hardware-
    // register dereference: a silent hard fault (no Python exception, no
    // further output) — reproduced as a 100%-repeatable freeze the moment
    // GUI+F7 called this for the first time in a DVI session (every
    // earlier call site in the boot path happened to never reach this
    // function on DVI before). Check spi_inst directly rather than trust
    // the ready flags alone — it's the actual resource being accessed.
    if (msx->spi_inst == NULL) return;
    if (!msx->display_ready && !msx->hdmi_ready) return;
    _spi_dma_wait((spi_inst_t *)msx->spi_inst);
}

/* 2026-09-05: LCD backlight on/off — plain GPIO (spi_bl_pin), no bus
 * access. Lets main.py turn the backlight off when 'display' is switched
 * live to 'hdmi' (LCD/HDMI are mutually exclusive — a boot that starts on
 * 'hdmi' skips LCD init outright, so this only matters after a live
 * switch away from 'lcd', where the panel was already initialized at
 * boot and would otherwise just sit lit showing a stale/frozen image).
 * No-op if the LCD was never initialized. */
void msx_set_backlight(msx_state_t *msx, bool on) {
    if (!msx->display_ready) return;
    gpio_put(msx->spi_bl_pin, on ? 1 : 0);
}

#ifndef MSX_BOARD_PIZERO   /* scaled LCD path; no LCD on PiZero */
/* Nearest-neighbor scale a batch of `n_rows` output rows starting at
 * output row `oy0` (MSX_DISP_W wide each) into `dst`. Source row for each
 * maps as `oy * MSX_SCREEN_H / MSX_DISP_H` (exact 2:3). */
static inline void _build_scaled_rows(msx_state_t *msx, int oy0, int n_rows,
                                       uint16_t *dst) {
    const uint16_t *col_src = msx->disp_col_src;
    for (int i = 0; i < n_rows; i++) {
        int sy = (oy0 + i) * MSX_SCREEN_H / MSX_DISP_H;
        const uint16_t *srow = msx->framebuf[msx->framebuf_ready_idx] + sy * MSX_SCREEN_W;
        uint16_t *drow = dst + (size_t)i * MSX_DISP_W;
        for (int ox = 0; ox < MSX_DISP_W; ox++) {
            drow[ox] = srow[col_src[ox]];
        }
    }
}

static inline void _dma_wait_chan(void) {
    if (msx_dma_chan >= 0 && dma_channel_is_busy(msx_dma_chan)) {
        dma_channel_wait_for_finish_blocking(msx_dma_chan);
    }
}

static void _dma_start_rows(spi_inst_t *spi, const uint16_t *rows, uint32_t n_rows) {
    dma_channel_config cfg = dma_channel_get_default_config(msx_dma_chan);
    channel_config_set_transfer_data_size(&cfg, DMA_SIZE_8);
    channel_config_set_read_increment(&cfg, true);
    channel_config_set_write_increment(&cfg, false);
    channel_config_set_dreq(&cfg, spi_get_dreq(spi, true));

    dma_channel_configure(
        msx_dma_chan, &cfg,
        &spi_get_hw(spi)->dr,     /* write to SPI TX FIFO */
        (const uint8_t *)rows,    /* read from the scaled row-batch buffer */
        n_rows * MSX_DISP_W * 2u,
        true                      /* start immediately */
    );
}

/* -----------------------------------------------------------------------
 * msx_render_to_display — scales framebuf (256x192) by 1.5x to
 * MSX_DISP_W x MSX_DISP_H (384x288) and streams it to the ST7796 in
 * batches of MSX_DISP_ROW_BATCH rows via DMA (single-row transfers proved
 * far slower than the theoretical SPI rate due to per-transfer overhead).
 * Batches are double-buffered so the CPU can build the next batch while
 * DMA sends the current one.
 * The final batch's DMA is left in-flight; call msx_wait_display() before
 * the next render or SD card access.
 * ----------------------------------------------------------------------- */
void msx_render_to_display(msx_state_t *msx) {
    if (!msx->display_ready) return;

    spi_inst_t *spi = (spi_inst_t *)msx->spi_inst;
    /* 2026-09-04: HDMI (msx_render_to_hdmi()) now also leaves a DMA
     * transfer in-flight on this same shared bus/channel — must drain it
     * (and deassert its CS) before reconfiguring anything below, in case
     * the caller didn't already do so via msx_wait_display(). */
    _spi_dma_wait(spi);

    /* Enforce SPI settings — sdcard readblocks() calls machine.SPI.init() which
     * internally calls spi_init(), resetting SPI1 and clearing DMACR.  Re-apply
     * baudrate, format, and DMA enable every render so DMA always fires.
     * (A full spi_init() here — hardware reset via RESETS, tried when this
     * bus started also being switched to the HDMI link's SPI mode every
     * frame — did not fix the underlying instability and introduced new
     * glitches of its own; see msx_render_to_hdmi()'s comment.) */
    msx->spi_actual_baudrate = spi_set_baudrate(spi, msx->spi_baudrate ? msx->spi_baudrate : 40000000u);
    spi_set_format(spi, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    hw_set_bits(&spi_get_hw(spi)->dmacr,
                SPI_SSPDMACR_TXDMAE_BITS | SPI_SSPDMACR_RXDMAE_BITS);
    hw_set_bits(&spi_get_hw(spi)->cr1, SPI_SSPCR1_SSE_BITS);

    /* Set pixel window — blocks briefly for the 3 command bytes */
    _ili_set_window(msx,
                    MSX_DISP_X_OFFSET,
                    MSX_DISP_Y_OFFSET,
                    MSX_DISP_X_OFFSET + MSX_DISP_W - 1,
                    MSX_DISP_Y_OFFSET + MSX_DISP_H - 1);

    /* Pull CS low and set DC=data for the pixel stream */
    gpio_put(msx->spi_dc_pin, 1);
    gpio_put(msx->spi_cs_pin, 0);

    /* Claim DMA channel on first use */
    if (msx_dma_chan < 0) {
        msx_dma_chan = dma_claim_unused_channel(true);
    }

    const int n_batches = MSX_DISP_H / MSX_DISP_ROW_BATCH;

    int cur = 0;
    _build_scaled_rows(msx, 0, MSX_DISP_ROW_BATCH, msx->disp_row_buf[cur]);
    _dma_start_rows(spi, msx->disp_row_buf[cur], MSX_DISP_ROW_BATCH);

    for (int b = 1; b < n_batches; b++) {
        int next = 1 - cur;
        _build_scaled_rows(msx, b * MSX_DISP_ROW_BATCH, MSX_DISP_ROW_BATCH,
                            msx->disp_row_buf[next]); /* overlaps in-flight DMA */
        _dma_wait_chan();
        _dma_start_rows(spi, msx->disp_row_buf[next], MSX_DISP_ROW_BATCH);
        cur = next;
    }
    /* Return with the last batch's DMA in-flight — caller does other work
     * while it completes, then calls msx_wait_display(). */
    dma_active_cs_pin = (int)msx->spi_cs_pin;
}
#else
void msx_render_to_display(msx_state_t *msx) { (void)msx; }
#endif

/* -----------------------------------------------------------------------
 * msx_render_to_display_1to1 — native 256x192 framebuf, centered, single
 * DMA transfer (no scaling). For A/B-comparing against the scaled path.
 * ----------------------------------------------------------------------- */
void msx_render_to_display_1to1(msx_state_t *msx) {
    if (!msx->display_ready) return;

    spi_inst_t *spi = (spi_inst_t *)msx->spi_inst;
    /* Cheap in the common case (a single dma_channel_is_busy() register
     * read — actually blocks only if something is genuinely still
     * in-flight, e.g. a leftover HDMI transfer from hdmi_frame_skip
     * frames ago, or the emulator-menu race this same check would also
     * have caught — see main.py's GUI+F7 handler comment). */
    _spi_dma_wait(spi);

    /* (See msx_render_to_display()'s comment above the equivalent lines —
     * a full spi_init() was tried here too when this bus started also
     * being switched to the HDMI link's SPI mode every frame; it neither
     * fixed the underlying instability nor avoided new glitches, so this
     * stays the lighter reconfiguration.) */
    msx->spi_actual_baudrate = spi_set_baudrate(spi, msx->spi_baudrate ? msx->spi_baudrate : 40000000u);
    spi_set_format(spi, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    hw_set_bits(&spi_get_hw(spi)->dmacr,
                SPI_SSPDMACR_TXDMAE_BITS | SPI_SSPDMACR_RXDMAE_BITS);
    hw_set_bits(&spi_get_hw(spi)->cr1, SPI_SSPCR1_SSE_BITS);

    const int x0 = (msx->lcd_w - MSX_SCREEN_W) / 2;
    const int y0 = (msx->lcd_h - MSX_SCREEN_H) / 2;
    _ili_set_window(msx, x0, y0, x0 + MSX_SCREEN_W - 1, y0 + MSX_SCREEN_H - 1);

    gpio_put(msx->spi_dc_pin, 1);
    gpio_put(msx->spi_cs_pin, 0);

    if (msx_dma_chan < 0) {
        msx_dma_chan = dma_claim_unused_channel(true);
    }

    dma_channel_config cfg = dma_channel_get_default_config(msx_dma_chan);
    channel_config_set_transfer_data_size(&cfg, DMA_SIZE_8);
    channel_config_set_read_increment(&cfg, true);
    channel_config_set_write_increment(&cfg, false);
    channel_config_set_dreq(&cfg, spi_get_dreq(spi, true));

    dma_channel_configure(
        msx_dma_chan, &cfg,
        &spi_get_hw(spi)->dr,
        (const uint8_t *)msx->framebuf[msx->framebuf_ready_idx],
        MSX_SCREEN_W * MSX_SCREEN_H * 2u,
        true
    );
    dma_active_cs_pin = (int)msx->spi_cs_pin;
}

/* -----------------------------------------------------------------------
 * HDMI bridge output — see hdmi_bridge/README.md for this project's own
 * HDMI addon background/history and doc/hdmi_bridge_phase2_report.md for
 * how it was originally validated. The receiver firmware itself now lives
 * in the shared ../../../hdmi_bridge_receiver sibling project (see its
 * README.md) since the protocol is fully self-describing and the receiver
 * is receiver-side generic — no longer specific to this project.
 *
 * Wire protocol: each CS-low burst is a packet = an 8-byte self-describing
 * header followed by a payload, matching
 * ../../../hdmi_bridge_receiver/main.c's protocol comment (the
 * authoritative spec — this same generic receiver firmware serves both
 * this project and PB-1000_emu_AG2's sender, auto-adapting to whichever is
 * plugged in without reflashing). Header: [0]=pkt_type, [1]=bpp (for
 * PKT_FRAME) or palette entry count (for PKT_PALETTE), [2..3]=width
 * (big-endian), [4..5]=height (big-endian), [6]=scale, [7]=reserved(0).
 * Kept in sync manually since the two sides build separately (pico-sdk C
 * vs MicroPython C module). MSX1 has a fixed 16-color hardware palette
 * (see tms_palette_rgb888[] above), so game frames are sent as PKT_FRAME
 * with bpp=4 (2 pixels/byte — half the bytes of direct RGB332) with the
 * palette itself sent once via PKT_PALETTE (not per-frame — MSX1's
 * palette never changes, so this costs nothing ongoing). PKT_FRAME with
 * bpp=8 (1 byte/pixel, no palette) is used for menu/UI screens that draw
 * outside the 16-color palette (see msx_render_to_hdmi_raw332()). */
#define HDMI_PKT_PALETTE      0x00u
#define HDMI_PKT_FRAME        0x01u
/* Matches the receiver's PKT_CLEAR_SCREEN (0x04, see hdmi_bridge_receiver's
 * main.c) — a dedicated, header-only (1 dummy payload byte) command that
 * memset()s the receiver's output framebuffer directly AND resets its
 * per-layer (game/menu/bezel) max-size window-centering tracking state.
 * Deliberately NOT the same as sending an all-black PKT_FRAME: doing that
 * instead would register as a real KIND_PIXEL frame on the receiver and
 * pollute its centering-window tracking for that layer (the receiver's
 * own comment on PKT_CLEAR_SCREEN explains why this was split out as its
 * own packet type instead of reusing PKT_FRAME/PKT_TEXT_CMDS). */
#define HDMI_PKT_CLEAR_SCREEN 0x04u
static inline uint8_t hdmi_scale_of(const msx_state_t *msx) {
    return msx->hdmi_scale ? msx->hdmi_scale : (uint8_t)HDMI_SCALE_DEFAULT;
}

static inline void hdmi_apply_spi_settings(msx_state_t *msx, spi_inst_t *spi) {
    /* Same bus as the LCD/SD (shared MOSI/SCK), switching between this
     * link's CPOL=1/CPHA=1 (mode 3 — required by the HDMI receiver's PL022
     * SPI slave, which was found on real hardware to lose synchronization
     * within a few bytes in mode 0; see doc/hdmi_bridge_phase2_report.md)
     * and the LCD's own CPOL=0/CPHA=0.
     *
     * KNOWN ISSUE (real hardware, config.txt display=both): switching
     * between these two SPI modes every single frame was found to be
     * unreliable on this hardware regardless of how the switch is done —
     * both a light spi_set_baudrate()+spi_set_format() and a full
     * spi_init() (hardware reset via RESETS) were tried; neither avoided
     * an eventual LCD white-out / HDMI signal loss, and the full-reset
     * version additionally introduced visible glitches (a shifted HDMI
     * image, LCD flicker at the top of the screen) with no improvement in
     * stability, so it was reverted in favor of the lighter, faster
     * reconfiguration below. display=lcd or display=hdmi (config.txt) —
     * which switch modes rarely, only around occasional SD access, not
     * every frame — have not shown these problems. See
     * doc/hdmi_bridge_phase2_report.md and hdmi_bridge/README.md for
     * the full investigation; frequent same-peripheral SPI mode
     * switching on RP2350 remains an open problem. */
    spi_set_baudrate(spi, msx->hdmi_baudrate ? msx->hdmi_baudrate : 10000000u);
    spi_set_format(spi, 8, SPI_CPOL_1, SPI_CPHA_1, SPI_MSB_FIRST);

    /* 2026-09-04: msx_render_to_hdmi()'s DMA-driven send (see
     * hdmi_frame_buf_pal4's comment) relies on the SPI peripheral's DMA
     * request line and the peripheral itself both being enabled
     * (SSPDMACR_TXDMAE + SSPCR1_SSE). Until now this function never set
     * either bit itself — it silently relied on msx_init_display_hardware()
     * (the LCD path) having already done so at boot, since both paths
     * share the same spi_inst. That's a real, easy-to-miss coupling: a
     * boot with display=hdmi (LCD/HDMI are mutually exclusive — see
     * main.py's _display_mode — so this always skips LCD init entirely)
     * would leave these bits never set, and HDMI's DMA transfer would
     * silently never fire
     * (the FIFO would just sit there — see hdmi_bridge_phase2_report.md's
     * comment). Set them explicitly here so this function is
     * self-sufficient regardless of whether the LCD was ever initialized.
     * Idempotent/harmless to repeat every call (already set = no-op). */
    hw_set_bits(&spi_get_hw(spi)->dmacr,
                SPI_SSPDMACR_TXDMAE_BITS | SPI_SSPDMACR_RXDMAE_BITS);
    hw_set_bits(&spi_get_hw(spi)->cr1, SPI_SSPCR1_SSE_BITS);
}

/* RGB565 (byte-swapped, as stored in framebuf) -> RGB332 byte. Shared by
 * the palette send and (in the RAW332 fallback, not currently used) a
 * per-pixel path — top 3 bits of R, top 3 bits of G, top 2 bits of B,
 * matching the HDMI receiver's HSTX expand_tmds config (verified against
 * the phase2 test pattern on real hardware). */
static inline uint8_t hdmi_565be_to_332(uint16_t raw565be) {
    uint16_t px = (uint16_t)((raw565be >> 8) | (raw565be << 8));
    uint8_t r3 = (px >> 13) & 0x07;
    uint8_t g3 = (px >> 8)  & 0x07;
    uint8_t b2 = (px >> 3)  & 0x03;
    return (uint8_t)((r3 << 5) | (g3 << 2) | b2);
}

/* 2026-09-05: HDMI receiver hardware-reset line — see
 * hdmi_bridge_receiver's notes/sender_reset_line.md. Real-hardware
 * finding: powering up (or hot-plugging) the receiver Pico 2 while the
 * HDMI cable is already connected can leave it stuck in a bad initial
 * state — suspected backfeed through the TMDS lines' series resistors
 * charging the chip's IO rail before VSYS is applied, upsetting
 * power-on-reset timing. A spare sender GPIO wired directly to the
 * receiver's RUN pin (RP2350's dedicated hardware reset input, distinct
 * from GPIO0-29) forces a real power-on-equivalent reset regardless of
 * whatever firmware state the receiver was stuck in.
 *
 * Idle Hi-Z (input) rather than a permanently-driven push-pull output —
 * the receiver board already has its own pull-up on RUN, so Hi-Z reads
 * as a stable High; only briefly switched to output-low to assert the
 * reset, then released back to Hi-Z. Safer across a power-sequencing
 * mismatch between the two boards than fighting the receiver's own
 * pull-up (or a floating RUN if the sender resets first) with a
 * continuously-driven line. */
static int hdmi_reset_pin = -1;

void msx_hdmi_reset_init(uint8_t reset_pin) {
    hdmi_reset_pin = (int)reset_pin;
    gpio_init(reset_pin);
    gpio_set_dir(reset_pin, GPIO_IN); /* idle: Hi-Z, receiver's own pull-up holds RUN High */
}

void msx_hdmi_reset_pulse(void) {
    if (hdmi_reset_pin < 0) return;
    uint pin = (uint)hdmi_reset_pin;
    gpio_set_dir(pin, GPIO_OUT);
    gpio_put(pin, 0);
    sleep_ms(20);
    gpio_set_dir(pin, GPIO_IN); /* back to Hi-Z; pull-up restores High */
}

void msx_send_hdmi_palette(msx_state_t *msx) {
    if (!msx->hdmi_ready) return;

    spi_inst_t *spi = (spi_inst_t *)msx->spi_inst;
    _spi_dma_wait(spi); /* drain any transfer left in-flight by the LCD or a prior HDMI frame */
    hdmi_apply_spi_settings(msx, spi);

    uint8_t palette332[16];
    for (int i = 0; i < 16; i++) {
        palette332[i] = hdmi_565be_to_332(msx->palette565[i]);
    }

    uint8_t header[8] = { (uint8_t)HDMI_PKT_PALETTE, 16, 0, 0, 0, 0, 0, 0 };
    gpio_put(msx->hdmi_cs_pin, 0);
    spi_write_blocking(spi, header, sizeof(header));
    spi_write_blocking(spi, palette332, sizeof(palette332));
    gpio_put(msx->hdmi_cs_pin, 1);
}

void msx_init_hdmi_output(msx_state_t *msx, uint8_t cs_pin, uint32_t baudrate) {
    /* 2026-09-06: msx->spi_inst is otherwise only ever set by
     * msx_init_display_hardware() (the LCD path) — every HDMI send
     * function (msx_send_hdmi_palette()/msx_render_to_hdmi()/
     * msx_clear_hdmi()/msx_render_to_hdmi_raw332()) reads it back via
     * `(spi_inst_t *)msx->spi_inst` with no null check. That was a latent
     * gap even before display=lcd/hdmi became strictly exclusive (an
     * explicit boot_exclusive+display=hdmi combo hit it too), but a
     * display=hdmi boot now *always* skips msx_init_display_hardware()
     * entirely, making it unconditional: msx->spi_inst stayed NULL and
     * the very first HDMI send (right here, msx_send_hdmi_palette()
     * below) dereferenced it — spi_write_blocking(NULL, ...) with no
     * fault handler installed hangs the whole board with no further
     * serial output, exactly matching the real-hardware report ("HDMI
     * bridge output enabled..." printed, then nothing — no boot ROM
     * selector on either output). This project always wires the HDMI
     * bridge onto SPI1 (shared with the LCD/SD, see HDMI_CS_PIN's
     * comment in main.py) regardless of which side ends up owning
     * display=lcd/hdmi at boot, so spi1 is always the correct value here
     * — harmless to (re)assign even if msx_init_display_hardware() also
     * set it to the same instance. */
    msx->spi_inst = spi1;
    msx->hdmi_cs_pin  = cs_pin;
    msx->hdmi_baudrate = baudrate;
    /* Idle high (deasserted) — matches the HDMI receiver's SPI0 slave CSn
     * convention (active low), same as the LCD's own CS pin. */
    gpio_init(cs_pin);
    gpio_set_dir(cs_pin, GPIO_OUT);
    gpio_put(cs_pin, 1);
    msx->hdmi_ready = true;

    /* MSX1's 16-color palette is fixed hardware (tms_palette_rgb888[]
     * above) and never changes, so sending it once here — rather than
     * requiring every caller to remember a separate step — covers the
     * common case for free. Safe/idempotent to also call
     * msx_send_hdmi_palette() again manually later if ever needed. */
    msx_send_hdmi_palette(msx);
}

/* 2026-09-04: Packed-pixel FULL-FRAME buffer for the HDMI link (2 pixels/
 * byte, 24576 bytes total — MSX_SCREEN_W/2 * MSX_SCREEN_H). Previously a
 * single 128-byte row buffer reused per row: msx_render_to_hdmi() built one
 * row, then blocked on spi_write_blocking() for it, 192 times per frame —
 * this cost ~40ms/frame at the default 10MHz baud (measured on real
 * hardware, see doc/hdmi_bridge_phase2_report.md), during which the CPU
 * could do nothing else, dropping FPS from ~44 to ~17 whenever HDMI output
 * was active (mitigated only by hdmi_frame_skip, i.e. sending less often —
 * not by making each send itself cheaper).
 *
 * Now the whole frame is built into this static buffer first (cheap —
 * plain palette-index lookups, no bus access), then sent as ONE DMA-driven
 * SPI transfer that's left in-flight (same pattern already proven by
 * msx_render_to_display_1to1(), see main.py's run() loop: DMA started,
 * then msx.run_frame() computes the NEXT frame while it's still clocking
 * out, then msx.wait_display() only when the bus is needed again). This
 * lets the SPI transfer time overlap with Z80/VDP emulation instead of
 * blocking it.
 *
 * RAM cost: this used to be flagged as risky ("a full-frame scratch buffer
 * here was found on real hardware to starve MicroPython's GC heap and
 * cause a MemoryError at boot") — but per doc/memory_usage.md this board's
 * static (.bss) globals like framebuf/hdmi_row_buf do NOT draw from the
 * MicroPython GC heap (a separate, tighter budget); the earlier MemoryError
 * was specific to a much bigger *LCD* scratch buffer discussed there.
 * Verify with msx.debug via gc.mem_free() before/after on real hardware
 * per doc/dev_guide.md's guidance for any new static buffer regardless.
 *
 * 2026-09-06: briefly shared storage with a RAW332 full-frame buffer
 * (see msx_render_to_hdmi_raw332()'s own comment) via a union, after a
 * first attempt giving RAW332 its own separate 49152-byte buffer failed
 * to link ("GcHeap is too small") on this board — confirming the
 * earlier "static .bss doesn't pressure the GC heap" note only holds up
 * to a point. 2026-09-08: RAW332 went back to a small per-row buffer
 * instead (menu/UI frames have no FPS target to protect, so there was
 * never a real need for a full-frame buffer there — see its own
 * comment), so this union is gone too; back to a plain array, its own
 * 24576 bytes. */
/* 2026-09-27 (Phase 4, PIO-USB bring-up): this buffer (and
 * hdmi_row_buf_raw332 below) exist only for the "HDMI bridge" companion-
 * board feature (a second Pico2+PICO-HDMI-PLUS over SPI) — structurally
 * unusable on the Waveshare RP2350-PiZero, which has its own onboard DVI
 * output instead (disp_dvi.c) and no HDMI-bridge SPI wiring at all
 * (board_config.py never sets DISPLAY_TYPE to allow display=hdmi there —
 * see _init_display()'s board branch in mp/main.py). msx_render_to_hdmi()
 * itself already no-ops via its `if (!msx->hdmi_ready) return;` guard
 * (hdmi_ready can never become true on pizero, since msx.init_hdmi_output()
 * is never called), but the 24576+256 = ~24.25KB of static buffers behind
 * it were being permanently wasted on pizero's already-tight RAM budget
 * regardless — real-hardware bring-up of PIO-USB (this Phase) needed that
 * RAM back for the GC heap (a MemoryError importing main.py itself,
 * despite passing the build's own link-time GcHeap-size check — that
 * check only verifies a 64KB floor, not that 64KB is actually enough for
 * this specific program). Excluded outright for pizero rather than
 * shrunk, since the feature has no meaning there at all. */
#ifndef MSX_BOARD_PIZERO
static uint8_t hdmi_frame_buf_pal4[(MSX_SCREEN_W / 2) * MSX_SCREEN_H];
#endif

/* Reverse-lookup: which of the 16 palette entries does this (byte-swapped)
 * RGB565 pixel match? framebuf only ever contains exact palette565[]
 * values (the VDP always writes a palette lookup result, never a blended
 * color), so this always finds an exact match. Checking the previous
 * pixel's index first is a cheap win for typical content (solid color
 * runs — backgrounds, borders — are extremely common in MSX graphics). */
#ifndef MSX_BOARD_PIZERO
static inline uint8_t hdmi_find_palette_index(const msx_state_t *msx, uint16_t raw565be) {
    static uint8_t last_idx = 0;
    if (msx->palette565[last_idx] == raw565be) {
        return last_idx;
    }
    for (uint8_t i = 0; i < 16; i++) {
        if (msx->palette565[i] == raw565be) {
            last_idx = i;
            return i;
        }
    }
    return 0; /* shouldn't happen; falls back to palette entry 0 */
}
#endif

/* 2026-09-04: Now asynchronous — builds the whole frame, kicks off ONE
 * DMA-driven SPI transfer, and returns with it left in-flight (mirrors
 * msx_render_to_display_1to1()). The caller (main.py's run() loop) should
 * call msx.run_frame() (or other CPU work) next, and only touch the
 * shared SPI bus again — another render, msx.wait_display(), SD access —
 * after this transfer has had a chance to finish; every such entry point
 * now calls _spi_dma_wait() internally first regardless, so correctness
 * doesn't depend on the caller remembering to wait, only performance does
 * (waiting too soon just gets back today's blocking behavior). */
#ifdef MSX_BOARD_PIZERO
/* See hdmi_frame_buf_pal4's comment — this feature has no meaning on
 * pizero (onboard DVI instead), and msx->hdmi_ready can never become
 * true there, so this is a stable no-op API surface only. */
void msx_render_to_hdmi(msx_state_t *msx) { (void)msx; }
#else
void msx_render_to_hdmi(msx_state_t *msx) {
    if (!msx->hdmi_ready) return;

    spi_inst_t *spi = (spi_inst_t *)msx->spi_inst;
    _spi_dma_wait(spi); /* drain any transfer left in-flight by the LCD or the previous HDMI frame */
    hdmi_apply_spi_settings(msx, spi);

    const uint16_t *fb = msx->framebuf[msx->framebuf_ready_idx];

    uint8_t header[8] = {
        (uint8_t)HDMI_PKT_FRAME, 4 /* bpp */,
        (uint8_t)(MSX_SCREEN_W >> 8), (uint8_t)(MSX_SCREEN_W & 0xFF),
        (uint8_t)(MSX_SCREEN_H >> 8), (uint8_t)(MSX_SCREEN_H & 0xFF),
        hdmi_scale_of(msx), 0 /* reserved */
    };

    /* Build the whole frame first (fast, no bus access) ... */
    for (int row = 0; row < MSX_SCREEN_H; row++) {
        const uint16_t *src = fb + (size_t)row * MSX_SCREEN_W;
        uint8_t *dst = hdmi_frame_buf_pal4 + (size_t)row * (MSX_SCREEN_W / 2);
        for (int x = 0; x < MSX_SCREEN_W; x += 2) {
            uint8_t idx0 = hdmi_find_palette_index(msx, src[x]);
            uint8_t idx1 = hdmi_find_palette_index(msx, src[x + 1]);
            dst[x / 2] = (uint8_t)((idx0 << 4) | (idx1 & 0x0Fu));
        }
    }

    /* ... then send it: header blocking (8 bytes, negligible), payload via
     * DMA left in-flight (24576 bytes, the actual cost this whole change
     * targets). */
    if (msx_dma_chan < 0) {
        msx_dma_chan = dma_claim_unused_channel(true);
    }
    gpio_put(msx->hdmi_cs_pin, 0);
    spi_write_blocking(spi, header, sizeof(header));

    dma_channel_config cfg = dma_channel_get_default_config(msx_dma_chan);
    channel_config_set_transfer_data_size(&cfg, DMA_SIZE_8);
    channel_config_set_read_increment(&cfg, true);
    channel_config_set_write_increment(&cfg, false);
    channel_config_set_dreq(&cfg, spi_get_dreq(spi, true));
    dma_channel_configure(
        msx_dma_chan, &cfg,
        &spi_get_hw(spi)->dr,
        hdmi_frame_buf_pal4,
        sizeof(hdmi_frame_buf_pal4),
        true /* start now */
    );
    /* Deliberately NOT waiting / deasserting CS here — see the function
     * comment above and _spi_dma_wait()'s. */
    dma_active_cs_pin = (int)msx->hdmi_cs_pin;
}
#endif /* MSX_BOARD_PIZERO */

/* RAW332 menu/UI frame path. Used for the menu/UI screens (MenuCanvas in
 * msx_menu.py), which draw directly into the same C framebuf as the
 * game screen but use arbitrary UI colors outside the MSX's fixed
 * 16-color hardware palette (borders, highlights, etc.) —
 * hdmi_find_palette_index() can't represent those, so PAL4 would render
 * everything that isn't an exact palette match as black. The game's own
 * render path (msx_render_to_hdmi() above) never needs this: the VDP
 * only ever writes exact palette565[] values.
 *
 * 2026-09-06: this used to be converted to the same build-full-frame-
 * then-DMA-left-in-flight pattern as msx_render_to_hdmi(), to fix a real
 * "No Signal every menu redraw" bug from the original per-row blocking
 * version below — but leaving the transfer in-flight then needed an
 * explicit msx.wait_display() call added at every single site that
 * draws a menu screen and then immediately touches SD right after (the
 * boot ROM selector, folder navigation, Save/Load State, Audio/Display
 * Settings), and cost a dedicated 49152-byte full-frame buffer.
 *
 * 2026-09-08: reverted to this per-row blocking version instead — same
 * fix for the "No Signal" bug (still fully synchronous end to end,
 * still leaves CS deasserted before returning, so every caller still
 * sees a fully-idle bus the instant this returns), but without the
 * full-frame buffer's cost. Real insight: unlike msx_render_to_hdmi()
 * (called every frame, where overlapping the SPI transfer with the next
 * frame's Z80/VDP emulation is the entire point of leaving it
 * in-flight), menu/UI screens have no FPS target to protect — they sit
 * idle polling the keyboard every 30ms between redraws. 192 separate
 * spi_write_blocking() calls costing more CPU time than one big call
 * doesn't matter here the way it matters for gameplay; the RAM it saves
 * (49152 -> 256 bytes) does. */
#ifndef MSX_BOARD_PIZERO
static uint8_t hdmi_row_buf_raw332[MSX_SCREEN_W];
#endif

#ifdef MSX_BOARD_PIZERO
/* See hdmi_frame_buf_pal4's comment — no-op stub, same rationale as
 * msx_render_to_hdmi() above. */
void msx_render_to_hdmi_raw332(msx_state_t *msx) { (void)msx; }
#else
void msx_render_to_hdmi_raw332(msx_state_t *msx) {
    if (!msx->hdmi_ready) return;

    spi_inst_t *spi = (spi_inst_t *)msx->spi_inst;
    _spi_dma_wait(spi); /* drain any transfer left in-flight by the LCD or a prior HDMI frame */
    hdmi_apply_spi_settings(msx, spi);

    const uint16_t *fb = msx->framebuf[msx->framebuf_ready_idx];

    uint8_t header[8] = {
        (uint8_t)HDMI_PKT_FRAME, 8 /* bpp */,
        (uint8_t)(MSX_SCREEN_W >> 8), (uint8_t)(MSX_SCREEN_W & 0xFF),
        (uint8_t)(MSX_SCREEN_H >> 8), (uint8_t)(MSX_SCREEN_H & 0xFF),
        hdmi_scale_of(msx), 0 /* reserved */
    };
    gpio_put(msx->hdmi_cs_pin, 0);
    spi_write_blocking(spi, header, sizeof(header));
    for (int row = 0; row < MSX_SCREEN_H; row++) {
        const uint16_t *src = fb + (size_t)row * MSX_SCREEN_W;
        for (int x = 0; x < MSX_SCREEN_W; x++) {
            hdmi_row_buf_raw332[x] = hdmi_565be_to_332(src[x]);
        }
        spi_write_blocking(spi, hdmi_row_buf_raw332, sizeof(hdmi_row_buf_raw332));
    }
    gpio_put(msx->hdmi_cs_pin, 1);
}
#endif /* MSX_BOARD_PIZERO */

/* Sends the receiver's dedicated PKT_CLEAR_SCREEN command (header-only,
 * 1 dummy payload byte) so the receiver's screen — which just keeps
 * displaying whatever frame it last received, including one left over
 * from a previous session/emulator — is blanked before this emulator's
 * own first real frame is sent. Intended to be called once right after
 * msx_init_hdmi_output().
 *
 * Deliberately does NOT send an all-black PKT_FRAME (as an earlier
 * version of this function did): the receiver treats PKT_CLEAR_SCREEN
 * specially — a direct memset() of its output framebuffer, plus resetting
 * its per-layer (game/menu/bezel) window-centering max-size tracking —
 * whereas a PKT_FRAME, even an all-black one, would register as a real
 * game-layer frame and pollute that tracking (see hdmi_bridge_receiver's
 * main.c, PKT_CLEAR_SCREEN's comment). That mismatch — plus the ~40ms
 * a full 49KB PKT_FRAME takes to send blocking at typical baud rates,
 * versus this command's ~9 bytes — was also implicated in the receiver
 * intermittently losing HDMI sync ("No Signal") right after this call on
 * real hardware. */
void msx_clear_hdmi(msx_state_t *msx) {
    if (!msx->hdmi_ready) return;

    spi_inst_t *spi = (spi_inst_t *)msx->spi_inst;
    _spi_dma_wait(spi); /* drain any transfer left in-flight by the LCD or a prior HDMI frame */
    hdmi_apply_spi_settings(msx, spi);

    uint8_t header[8] = { (uint8_t)HDMI_PKT_CLEAR_SCREEN, 0, 0, 0, 0, 0, 0, 0 };
    uint8_t dummy = 0;
    gpio_put(msx->hdmi_cs_pin, 0);
    spi_write_blocking(spi, header, sizeof(header));
    spi_write_blocking(spi, &dummy, 1);
    gpio_put(msx->hdmi_cs_pin, 1);
}

#else  /* !HAVE_PICO_SDK — stubs for host builds */

void msx_boost_peri_clock(void) { }
void msx_boost_dma_priority(void) { }

void msx_init_display_hardware(msx_state_t *msx,
                                uint8_t spi_id, uint32_t baudrate,
                                uint8_t mosi_pin, uint8_t sck_pin,
                                uint8_t cs_pin,  uint8_t dc_pin,
                                uint8_t rst_pin, uint8_t bl_pin,
                                uint16_t lcd_w, uint16_t lcd_h,
                                bool rotate_180) {
    (void)msx; (void)spi_id; (void)baudrate; (void)mosi_pin; (void)sck_pin;
    (void)cs_pin; (void)dc_pin; (void)rst_pin; (void)bl_pin;
    (void)lcd_w; (void)lcd_h; (void)rotate_180;
}
void msx_wait_display(msx_state_t *msx)    { (void)msx; }
void msx_set_backlight(msx_state_t *msx, bool on) { (void)msx; (void)on; }
void msx_hdmi_reset_init(uint8_t reset_pin) { (void)reset_pin; }
void msx_hdmi_reset_pulse(void) { }
void msx_render_to_display(msx_state_t *msx) { (void)msx; }
void msx_render_to_display_1to1(msx_state_t *msx) { (void)msx; }
void msx_init_hdmi_output(msx_state_t *msx, uint8_t cs_pin, uint32_t baudrate) {
    (void)msx; (void)cs_pin; (void)baudrate;
}
void msx_send_hdmi_palette(msx_state_t *msx) { (void)msx; }
void msx_render_to_hdmi(msx_state_t *msx) { (void)msx; }
void msx_render_to_hdmi_raw332(msx_state_t *msx) { (void)msx; }
void msx_clear_hdmi(msx_state_t *msx) { (void)msx; }

#endif /* HAVE_PICO_SDK */

void msx_set_hdmi_scale(msx_state_t *msx, uint8_t scale) {
    if (scale < 1) scale = 1;
    if (scale > HDMI_SCALE_MAX) scale = HDMI_SCALE_MAX;
    msx->hdmi_scale = scale;
}

/* -----------------------------------------------------------------------
 * Debug helpers
 * ----------------------------------------------------------------------- */
uint16_t msx_debug_step(msx_state_t *msx, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        z80_step(&msx->cpu);
    }
    return msx->cpu.pc;
}

void msx_debug_get_cpu(const msx_state_t *msx, msx_debug_cpu_t *out) {
    const z80 *cpu = &msx->cpu;
    out->pc = cpu->pc;
    out->sp = cpu->sp;
    out->a  = cpu->a;
    out->f  = (uint8_t)((cpu->sf << 7) | (cpu->zf << 6) | (cpu->yf << 5) |
                        (cpu->hf << 4) | (cpu->xf << 3) | (cpu->pf << 2) |
                        (cpu->nf << 1) |  cpu->cf);
    out->bc = (uint16_t)((cpu->b << 8) | cpu->c);
    out->de = (uint16_t)((cpu->d << 8) | cpu->e);
    out->hl = (uint16_t)((cpu->h << 8) | cpu->l);
    out->ix = cpu->ix;
    out->iy = cpu->iy;
    out->cyc = (uint32_t)cpu->cyc;
    out->halted = (uint8_t)cpu->halted;
    out->iff1   = (uint8_t)cpu->iff1;
    out->int_mode = cpu->interrupt_mode;
}

uint8_t msx_debug_peek(msx_state_t *msx, uint16_t addr) {
    return msx_mem_read(msx, addr);
}

uint32_t msx_debug_get_spi_baud(const msx_state_t *msx) {
    return msx->spi_actual_baudrate;
}

void msx_debug_get_clocks(uint32_t *clk_sys_hz, uint32_t *clk_peri_hz) {
#if HAVE_PICO_SDK
    *clk_sys_hz  = (uint32_t)clock_get_hz(clk_sys);
    *clk_peri_hz = (uint32_t)clock_get_hz(clk_peri);
#else
    *clk_sys_hz  = 0;
    *clk_peri_hz = 0;
#endif
}

void msx_debug_run_line(msx_state_t *msx, uint32_t line,
                         bool do_video, bool do_audio, bool do_int) {
    unsigned long cycles_before = msx->cpu.cyc;
    while ((msx->cpu.cyc - cycles_before) < MSX_TCYCLES_LINE) {
        z80_step(&msx->cpu);
    }

    if (line < MSX_LINES_ACTIVE) {
        if (do_video) {
            vrEmuTms9918ScanLine(msx->vdp, (uint8_t)line, msx->scanline_buf);
            uint16_t *dst = msx->framebuf[msx->framebuf_ready_idx] + line * MSX_SCREEN_W;
            for (int x = 0; x < MSX_SCREEN_W; x++) {
                dst[x] = msx->palette565[msx->scanline_buf[x] & 0x0F];
            }
        }
        if (do_audio) {
            audio_generate_scanline(msx);
        }
    }

    if (do_int && line == MSX_LINES_ACTIVE && vdp_int_enabled(msx)) {
        z80_gen_int(&msx->cpu, 0xFF);
    }
}

void msx_debug_get_psg(const msx_state_t *msx, msx_debug_psg_t *out) {
    const PSG *p = msx->psg;
    out->quality  = p->quality;
    out->clk      = p->clk;
    out->rate     = p->rate;
    out->base_incr = p->base_incr;
    out->realstep = p->realstep;
    out->psgtime  = p->psgtime;
    out->psgstep  = p->psgstep;
    out->freq_limit = p->freq_limit;
    out->env_ptr  = p->env_ptr;
    out->env_pause = p->env_pause;
    out->env_continue = p->env_continue;
    out->env_face = p->env_face;
    out->env_freq = p->env_freq;
    out->env_count = p->env_count;
    out->freq0  = p->freq[0];
    out->count0 = p->count[0];
}

int16_t msx_debug_psg_calc_n(msx_state_t *msx, uint32_t n) {
    int16_t last = 0;
    for (uint32_t i = 0; i < n; i++) {
        last = PSG_calc(msx->psg);
    }
    return last;
}

/* -----------------------------------------------------------------------
 * Keyboard
 * ----------------------------------------------------------------------- */
void msx_set_key_matrix(msx_state_t *msx, uint8_t row, uint8_t col_mask) {
    if (row >= MSX_KEY_ROWS) return;
    msx->key_matrix[row] = col_mask;  /* active-low: 0 = pressed */
}

void msx_clear_keys(msx_state_t *msx) {
    memset(msx->key_matrix, 0xFF, sizeof(msx->key_matrix));
}

/* -----------------------------------------------------------------------
 * msx_destroy
 * ----------------------------------------------------------------------- */
void msx_destroy(msx_state_t *msx) {
    for (int i = 0; i < 2; i++) {
        msx_eject_cart(msx, i);
    }
    if (msx->vdp) { vrEmuTms9918Destroy(msx->vdp); msx->vdp = NULL; }
    if (msx->psg) { PSG_delete(msx->psg); msx->psg = NULL; }
    msx->opll = NULL;   /* static storage (see msx_init()), nothing to free */
    msx->initialized = false;
}

uint8_t *msx_get_vram_ptr(msx_state_t *msx) {
    return msx->vdp ? vrEmuTms9918VramPtr(msx->vdp) : NULL;
}

/* -----------------------------------------------------------------------
 * State save / load
 * ----------------------------------------------------------------------- */

/* Pack Z80 flag bitfields → one byte (S Z Y H X P N C). */
static inline uint8_t _z80_pack_f(const z80 *cpu) {
    return (uint8_t)((cpu->sf << 7) | (cpu->zf << 6) | (cpu->yf << 5) |
                     (cpu->hf << 4) | (cpu->xf << 3) | (cpu->pf << 2) |
                     (cpu->nf << 1) |  cpu->cf);
}

/* Unpack one byte → Z80 flag bitfields. */
static inline void _z80_unpack_f(z80 *cpu, uint8_t f) {
    cpu->sf = (f >> 7) & 1;
    cpu->zf = (f >> 6) & 1;
    cpu->yf = (f >> 5) & 1;
    cpu->hf = (f >> 4) & 1;
    cpu->xf = (f >> 3) & 1;
    cpu->pf = (f >> 2) & 1;
    cpu->nf = (f >> 1) & 1;
    cpu->cf =  f       & 1;
}

void msx_debug_set_cpu(msx_state_t *msx, uint16_t pc, uint16_t sp,
                        uint8_t a, uint8_t f, uint16_t bc, uint16_t de,
                        uint16_t hl, uint16_t ix, uint16_t iy) {
    z80 *cpu = &msx->cpu;
    cpu->pc = pc;
    cpu->sp = sp;
    cpu->a  = a;
    _z80_unpack_f(cpu, f);
    cpu->b = (uint8_t)(bc >> 8); cpu->c = (uint8_t)bc;
    cpu->d = (uint8_t)(de >> 8); cpu->e = (uint8_t)de;
    cpu->h = (uint8_t)(hl >> 8); cpu->l = (uint8_t)hl;
    cpu->ix = ix;
    cpu->iy = iy;
}

size_t msx_save_state_size(void) { return sizeof(msx_save_t); }
size_t msx_save_state_header_size(void) { return MSX_SAVE_HDR_SZ; }

/* Everything in msx_save_t except ram[] — MSX_SAVE_HDR_SZ (64) bytes.
 * Split out so callers can save/load the ~64KB RAM image via a direct,
 * zero-copy view of msx->ram (already-live emulator memory) instead of
 * needing a second ~64KB buffer just for state I/O. */
bool msx_save_state_header(const msx_state_t *msx, void *buf, size_t buf_size) {
    if (!msx->initialized || !msx->bios_loaded) return false;
    if (buf_size < MSX_SAVE_HDR_SZ) return false;

    msx_save_t *s = (msx_save_t *)buf;
    memcpy(s->magic, MSX_SAVE_MAGIC, 8);

    /* Z80 */
    s->pc  = msx->cpu.pc;   s->sp  = msx->cpu.sp;
    s->ix  = msx->cpu.ix;   s->iy  = msx->cpu.iy;
    s->a   = msx->cpu.a;    s->f   = _z80_pack_f(&msx->cpu);
    s->b   = msx->cpu.b;    s->c   = msx->cpu.c;
    s->d   = msx->cpu.d;    s->e   = msx->cpu.e;
    s->h   = msx->cpu.h;    s->l   = msx->cpu.l;
    s->a_  = msx->cpu.a_;   s->f_  = msx->cpu.f_;
    s->b_  = msx->cpu.b_;   s->c_  = msx->cpu.c_;
    s->d_  = msx->cpu.d_;   s->e_  = msx->cpu.e_;
    s->h_  = msx->cpu.h_;   s->l_  = msx->cpu.l_;
    s->i   = msx->cpu.i;    s->r   = msx->cpu.r;
    s->iff1     = (uint8_t)msx->cpu.iff1;
    s->iff2     = (uint8_t)msx->cpu.iff2;
    s->int_mode = msx->cpu.interrupt_mode;
    s->halted   = (uint8_t)msx->cpu.halted;

    /* I/O */
    s->slot_select = msx->slot_select;
    s->psg_reg     = msx->psg_reg;
    s->key_row     = msx->key_row;
    s->ppi_c       = msx->ppi_c;

    /* VDP registers */
    for (int i = 0; i < 8; i++)
        s->vdp_regs[i] = vrEmuTms9918RegValue(msx->vdp, (vrEmuTms9918Register)i);

    /* Mapper banks */
    memcpy(s->cart_bank, msx->cart_bank, sizeof(msx->cart_bank));

    memset(s->_pad, 0, sizeof(s->_pad));
    return true;
}

bool msx_load_state_header(msx_state_t *msx, const void *buf, size_t buf_size) {
    if (buf_size < MSX_SAVE_HDR_SZ) return false;

    const msx_save_t *s = (const msx_save_t *)buf;
    if (memcmp(s->magic, MSX_SAVE_MAGIC, 8) != 0) return false;

    /* Z80 — re-assign callbacks after init */
    z80_init(&msx->cpu);
    msx->cpu.read_byte  = msx_mem_read;
    msx->cpu.write_byte = msx_mem_write;
    msx->cpu.port_in    = msx_port_read;
    msx->cpu.port_out   = msx_port_write;
    msx->cpu.userdata   = msx;

    msx->cpu.pc = s->pc;   msx->cpu.sp = s->sp;
    msx->cpu.ix = s->ix;   msx->cpu.iy = s->iy;
    msx->cpu.a  = s->a;    _z80_unpack_f(&msx->cpu, s->f);
    msx->cpu.b  = s->b;    msx->cpu.c  = s->c;
    msx->cpu.d  = s->d;    msx->cpu.e  = s->e;
    msx->cpu.h  = s->h;    msx->cpu.l  = s->l;
    msx->cpu.a_ = s->a_;   msx->cpu.f_ = s->f_;
    msx->cpu.b_ = s->b_;   msx->cpu.c_ = s->c_;
    msx->cpu.d_ = s->d_;   msx->cpu.e_ = s->e_;
    msx->cpu.h_ = s->h_;   msx->cpu.l_ = s->l_;
    msx->cpu.i  = s->i;    msx->cpu.r  = s->r;
    msx->cpu.iff1           = (bool)s->iff1;
    msx->cpu.iff2           = (bool)s->iff2;
    msx->cpu.interrupt_mode = s->int_mode;
    msx->cpu.halted         = (bool)s->halted;

    /* I/O */
    msx->slot_select = s->slot_select;
    msx->psg_reg     = s->psg_reg;
    msx->key_row     = s->key_row;
    msx->ppi_c       = s->ppi_c;

    /* Mapper banks */
    memcpy(msx->cart_bank, s->cart_bank, sizeof(msx->cart_bank));
    for (uint8_t sl = 0; sl < 2; sl++) cart_refill_all(msx, sl);
    msx_rmap_update(msx);

    /* VDP — soft-reset, then restore R0-R7 via the hardware protocol:
     * send value byte first, then (0x80 | reg_num) to commit.
     * VRAM content is NOT restored (program redraws on next frame). */
    vrEmuTms9918Reset(msx->vdp);
    for (int i = 0; i < 8; i++) {
        vrEmuTms9918WriteAddr(msx->vdp, s->vdp_regs[i]);
        vrEmuTms9918WriteAddr(msx->vdp, (uint8_t)(0x80 | i));
    }

    return true;
}

bool msx_save_state(const msx_state_t *msx, void *buf, size_t buf_size) {
    if (buf_size < sizeof(msx_save_t)) return false;
    if (!msx_save_state_header(msx, buf, buf_size)) return false;
    memcpy(((msx_save_t *)buf)->ram, msx->ram, MSX_RAM_SIZE);
    return true;
}

bool msx_load_state(msx_state_t *msx, const void *buf, size_t buf_size) {
    if (buf_size < sizeof(msx_save_t)) return false;
    if (!msx_load_state_header(msx, buf, buf_size)) return false;
    memcpy(msx->ram, ((const msx_save_t *)buf)->ram, MSX_RAM_SIZE);
    return true;
}
