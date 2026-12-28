/*
 * MSX1 Emulator Core - Header
 * For Raspberry Pi Pico 2 (RP2350) + MicroPython
 *
 * CPU:  Z80 (superzazu/z80, MIT)
 * VDP:  TMS9918A (visrealm/vrEmuTms9918, MIT)
 * PSG:  AY-3-8910 (digital-sound-antiques/emu2149, MIT)
 * PPI:  i8255 (simplified)
 */
#ifndef MSX_CORE_H
#define MSX_CORE_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "z80/z80.h"
#include "tms9918/vrEmuTms9918.h"
#include "emu2149/emu2149.h"
#include "emu2413/emu2413.h"
#include "wd179x.h"

/* -----------------------------------------------------------------------
 * Timing constants (NTSC)
 * ----------------------------------------------------------------------- */
#define MSX_CLOCK_HZ        3579545u
#define MSX_FPS             60u
#define MSX_LINES_TOTAL     262u
#define MSX_LINES_ACTIVE    192u
/* T-states per frame: 3579545 / 60 = 59659 */
#define MSX_TCYCLES_FRAME   (MSX_CLOCK_HZ / MSX_FPS)
/* T-states per scanline: 59659 / 262 = 227 (rounded down) */
#define MSX_TCYCLES_LINE    (MSX_TCYCLES_FRAME / MSX_LINES_TOTAL)

/* -----------------------------------------------------------------------
 * Display
 * ----------------------------------------------------------------------- */
#define MSX_SCREEN_W        256
#define MSX_SCREEN_H        192

/* ST7796 module (MSP4021) is 480x320 (landscape). Production uses
 * msx_render_to_display_1to1() (native 256x192, centered, no scaling —
 * scaling nearly doubled frame time and made gameplay feel like slow
 * motion, see msx_main.py); the scaled path below fills the panel
 * exactly at 3/2 (1.5x) with zero borders if ever re-enabled, using
 * nearest-neighbor sampling done per output row. */
#define LCD_W               480
#define LCD_H               320
#define MSX_DISP_SCALE_NUM  3
#define MSX_DISP_SCALE_DEN  2
#define MSX_DISP_W          (MSX_SCREEN_W * MSX_DISP_SCALE_NUM / MSX_DISP_SCALE_DEN)  /* 384 */
#define MSX_DISP_H          (MSX_SCREEN_H * MSX_DISP_SCALE_NUM / MSX_DISP_SCALE_DEN)  /* 288 */
#define MSX_DISP_X_OFFSET   ((LCD_W - MSX_DISP_W) / 2)   /* 48 */
#define MSX_DISP_Y_OFFSET   ((LCD_H - MSX_DISP_H) / 2)   /* 16 */

/* Rows are batched per DMA transfer to amortize per-transfer setup
 * overhead (288 single-row transfers measured far slower than the
 * theoretical SPI transfer time). Kept small: the scaled path isn't the
 * active production render (msx_render_to_display_1to1() is), and its
 * double buffer competes with the framebuf double-buffer for scarce
 * MicroPython GC heap — a large batch here caused MemoryError elsewhere. */
#define MSX_DISP_ROW_BATCH  4

/* -----------------------------------------------------------------------
 * Memory layout
 * ----------------------------------------------------------------------- */
#define MSX_BIOS_SIZE       0x8000u   /* 32KB BIOS/BASIC in slot 0 */
#define MSX_RAM_SIZE        0x10000u  /* 64KB RAM in slot 3 */
#define MSX_CART_MAX_SIZE   0x80000u  /* 512KB max cart ROM */
/* Matches msx_menu.py's _CART_INRAM_MAX — the Python side already refuses
 * to route anything bigger than this through msx_cart_alloc() (it goes
 * through the paged Mega ROM path instead), so this is a real, exact
 * upper bound, not a guess. msx_cart_alloc() always mallocs at least this
 * much capacity the first time slot 0 is used, then reuses that same
 * block for every later cart <= this size — see cart_alloc_cap[] above
 * and msx_cart_alloc()'s comment in msx_core.c. */
#define MSX_CART_INRAM_MAX  0x8000u   /* 32KB */
#define MSX_VRAM_SIZE       0x4000u   /* 16KB TMS9918A VRAM (vrEmuTms9918's own buffer) */

/* -----------------------------------------------------------------------
 * Cart ROM mapper types
 * ----------------------------------------------------------------------- */
#define MSX_MAPPER_PLAIN    0   /* linear, no banking (≤48KB) */
#define MSX_MAPPER_ASCII8   1   /* 8KB pages, selectors at 0x6000/0x6800/0x7000/0x7800 */
#define MSX_MAPPER_ASCII16  2   /* 16KB pages, selectors at 0x6000/0x7000 */
#define MSX_MAPPER_KONAMI   3   /* 8KB pages, selectors written to 0x6000/0x8000/0xA000 */
#define MSX_MAPPER_KONAMI_SCC 4 /* 8KB pages, selectors at 0x5000/0x7000/0x9000/0xB000
                                 * (each 0x?000-0x?7FF); SCC (K051649) registers appear at
                                 * 0x9800-0x9FFF while the 0x9000 bank's low 6 bits == 0x3F.
                                 * See 調査用/PicoChiptuneOrchestra連携_SCC_YM2413外部演奏検討.md */
#define MSX_MAPPER_RTYPE    5   /* Irem R-Type: 0x4000-0x7FFF fixed to 16KB block 0x17;
                                 * any write to 0x4000-0x7FFF selects the 16KB block at
                                 * 0x8000-0xBFFF (value & (value&0x10 ? 0x17 : 0x1F)).
                                 * Same scheme as openMSX's RomRType. */
#define MSX_MAPPER_FMPAC    6   /* Panasonic FM-PAC (64KB, "PAC2OPLL" at 0x18): 16KB bank
                                 * at 0x4000-0x7FFF selected by 0x7FF7 (& 3, readable);
                                 * 0x7FF4/0x7FF5 = memory-mapped YM2413 address/data;
                                 * 0x7FF6 = enable (& 0x11, readable); 8KB SRAM at
                                 * 0x4000-0x5FFD while 0x5FFE==0x4D && 0x5FFF==0x69.
                                 * cart_bank[] = {bank, enable, [0x5FFE], [0x5FFF]}.
                                 * Same behavior as openMSX's MSXFmPac. */

/* -----------------------------------------------------------------------
 * SCC (K051649)
 *
 * Writes to the SCC register window are kept in msx_state_t.scc_* (the
 * Z80 can read the waveform RAM back — some titles detect the SCC that
 * way) and synthesized from there in audio_generate_scanline().
 * (2026-11-12: the external PicoChiptuneOrchestra slave output that used
 * to hang off this was removed.)
 * ----------------------------------------------------------------------- */

/* -----------------------------------------------------------------------
 * Mega ROM (SD-backed, lazily-paged) cart support
 *
 * msx_load_cart() copies the whole ROM into a heap buffer — fine for
 * small carts, but Mega ROMs (128KB-1MB, ASCII-8/ASCII-16/KONAMI) don't
 * fit in this board's RAM budget. msx_load_cart_paged() instead keeps
 * only the 4 currently bank-switched-in 8KB windows resident, plus a
 * small shared victim pool (see MSX_CART_VICTIM_SLOTS), and fetches a
 * fresh page on demand — via a caller-registered callback — whenever a
 * mapper write bank-switches a window to a page not already cached. In
 * practice the callback reads from an open file on SD or (for Mega ROM)
 * the Pico's onboard flash.
 *
 * 2026-09-20: real-hardware finding — the original design (exactly one
 * page resident per window, no history at all) measured a 0% cache hit
 * rate on at least one title (see doc/architecture.md), because a window
 * bank-switching between even just two pages in a tight loop (e.g.
 * alternating graphics/music data banks) evicted its only slot on
 * literally every switch. First fix tried: give every window its own
 * 2nd resident page (doubling cart_cache[] to 64KB/slot) — this worked,
 * but that +32KB, taken from MICROPY_C_HEAP_SIZE (bldfrm_msx.sh), came
 * out of the same fixed 512KB SRAM as the GC/Python heap and pushed
 * *unrelated* lazy-module compiles (the runtime menu, see
 * mp/msx_mode_switch.py) into real-hardware MemoryErrors. Replaced with
 * a cheaper design: MSX_CART_VICTIM_SLOTS extra pages *shared* across
 * all 4 windows (not one dedicated 2nd slot per window) — whichever
 * window's page gets evicted moves into this shared pool instead of
 * being discarded, and any window's later cache_page_refill() checks the
 * pool before fetching. Content is identical regardless of which window
 * a page was originally selected in (it's just ROM bytes), so this pools
 * naturally across windows without needing to track which window a
 * victim page "belongs to". One shared slot (+8KB total, vs. +32KB for
 * the per-window-2nd-slot version) already fully resolves the documented
 * 2-page ping-pong case: the evicted page is still there the moment the
 * window switches back to it. See cart_page_refill() in msx_core.c.
 *
 * This does NOT change MSX_CART_PAGE_SIZE (the unit a single fetch
 * transfers) — see cart_page_refill()'s comment for why enlarging the
 * fetch unit itself would be counterproductive (bandwidth-bound, no
 * fetch-target locality guarantee for ASCII8/KONAMI).
 * ----------------------------------------------------------------------- */
#define MSX_CART_PAGE_SIZE     0x2000u  /* 8KB cache granularity (4 windows/slot) */
/* 2026-10-04 real-hardware finding (pizero): with VICTIM_SLOTS=2,
 * cart_cache[]'s malloc() is (4+2)*8KB = 48KB — reproducibly failed on
 * real pizero hardware (msx.test_malloc() on the exact requested size
 * returns False) when switching from a small in-RAM cart to a Mega ROM
 * via Swap Cartridge, specifically because msx_eject_cart() had just
 * free()'d the previous cart's 32KB cart[] buffer (MSX_CART_INRAM_MAX) a
 * moment earlier — classic external fragmentation (same underlying class
 * of problem as the GC heap's non-compacting allocator, just in the C
 * heap this time): a single 32KB free chunk plus ~8KB scattered
 * elsewhere (c_heap_info() showed fordblks=40712, arena=69224/69228,
 * ceiling=81920) is not one contiguous 48KB block. Tried 1 slot (40KB)
 * next on the theory that *some* reduction would fit — still failed
 * (msx.test_malloc(40960) also False), confirming the single largest
 * contiguous free chunk really is that ~32KB hole and nothing bigger:
 * 40KB doesn't fit a 32KB hole any more than 48KB did. 0 — no victim
 * pool at all, cache is exactly 4 pages/32KB, matching that hole's size
 * — needed cart_page_refill() in msx_core.c restructured first (the
 * victim-eviction code assumed >=1 slot and divides by
 * MSX_CART_VICTIM_SLOTS; see that function's #if MSX_CART_VICTIM_SLOTS >
 * 0 / #else split). Trades Mega ROM bank-switch cache-hit rate entirely
 * away for this (every miss re-fetches, no "recently evicted" fast path).
 *
 * 2026-10-08 real-hardware finding (pico2): the exact same failure mode
 * reproduces on pico2 too — originally assumed pizero-only ("no DVI/
 * PIO-USB static RAM pressure" on pico2), but that reasoning was wrong:
 * the trigger isn't DVI/PIO-USB RAM pressure, it's simply "a small
 * in-RAM cart's 32KB cart[] was free()'d immediately before the 48KB
 * cart_cache request" — msx_eject_cart() does that on every board. A
 * fresh boot straight into a Mega ROM (cart= pointing at it directly,
 * no prior small cart) works fine on pico2 even with VICTIM_SLOTS=2,
 * since there's no 32KB hole yet to fragment things — it's specifically
 * Swap Cartridge from a small ROM to a Mega ROM that fails. Since that's
 * a normal, expected use of Swap Cartridge, both boards now use the same
 * value.
 *
 * 2026-10-17: retried at 1 (40KB cart_cache[]) after the GC-heap
 * compile-cost work (doc/memory_usage.md §8/§9 — msx_ui C-port +
 * frozen modules) removed the specific failure mode that made a bigger
 * MICROPY_C_HEAP_SIZE dangerous before (an eager-imported module's
 * compile needing a large contiguous GC-heap block at the same moment
 * the C heap's own ceiling grew). This does NOT by itself fix the
 * external-fragmentation bug above (a bigger cart_cache[] request still
 * can't reuse a same-or-smaller freed hole) — the actual mechanism is
 * that bldfrm_msx.sh's matching MICROPY_C_HEAP_SIZE bump (+8KB, see
 * its own comment) gives the C allocator's arena more room to extend
 * into fresh space when the hole doesn't fit, rather than failing
 * outright (msx.c_heap_info()'s arena/ceiling gap was the diagnostic
 * signal this was worth retrying).
 *
 * 2026-10-17 real-hardware finding: 1 reproduced the *exact same*-
 * LOOKING regression doc/memory_usage.md §3.1 already recorded once
 * before (the 2026-09-20 victim-pool introduction) — Mega ROM load
 * itself was fine, but FPS measurably dropped vs. the pre-victim-pool
 * baseline on a KONAMI-mapper title (NEMESIS.ROM). §3.1's own diagnosis
 * of that first occurrence was single-slot contention between windows,
 * fixed by going to 2 shared slots — tried the same fix here (2), paired
 * with bldfrm_msx.sh's matching +8KB C-heap bump.
 *
 * 2026-10-17 FURTHER real-hardware finding (what actually, fully
 * explains both this and the original §3.1 episode): the 2-slot build
 * ALSO dropped FPS on a completely unrelated, non-paged, flat cart
 * (ANTADV.ROM — cart_page_refill()/the victim pool is never even
 * entered for a non-paged cart, see cart_page_ptr()), which the victim
 * pool cannot possibly cause by itself. A controlled isolation test
 * (victim pool enabled at 1, but bldfrm_msx.sh's C-heap bump reverted to
 * the original 65536 — i.e. only ONE of the two changes at a time) gave
 * the answer in two parts:
 *   (a) ANTADV.ROM stayed at its original ~58-59 FPS with the C heap
 *       reverted, confirming the C-heap/GC-heap-shrink side effect
 *       (not the victim pool) caused the flat-cart regression — a
 *       smaller GC heap most likely makes MicroPython's automatic
 *       gc.collect() trigger more often against the small per-frame
 *       Python allocations the main loop does regardless of cart type
 *       (e.g. poll_keyboard()'s report[2:8] slice in mp/msx_app.py).
 *       This genuinely has nothing to do with MSX_CART_VICTIM_SLOTS —
 *       any MICROPY_C_HEAP_SIZE increase at all pays this same tax.
 *   (b) NEMESIS.ROM, in that SAME isolation build (victim pool at 1,
 *       C heap untouched at the original 65536 — ruling out (a) as a
 *       factor here), still settled at a flat ~45-46 FPS with none of
 *       the 50-59.8 FPS bursts the true victim=0 baseline shows
 *       (confirmed via the pre-today backup firmware, real hardware,
 *       same ROM, same test). So the victim pool itself — not
 *       contention between windows, not the C-heap side effect, just
 *       the pool existing at all, even at 1 slot — measurably hurts
 *       this title vs. no pool. 2 slots (an even bigger scan-and-swap
 *       cost per miss) didn't recover the bursts either (~46-47 FPS,
 *       same ballpark as 1 slot) — more evidence this is a genuine
 *       per-title cost/benefit loss, not an undersized-pool artifact
 *       §3.1's "go to 2" fix doesn't generalize to.
 *
 * Both (a) and (b) independently regress FPS from today's change, on
 * two unrelated axes, on two unrelated cart types. Reverted to 0 — the
 * real pre-2026-10-17 value, NOT a new guess — rather than chasing a
 * slot count further. See bldfrm_msx.sh's matching revert of its C-heap
 * bumps. Re-attempting this needs real evidence a specific slot count
 * actually helps a specific title's measured FPS, not just its cache-hit
 * counters (msx_get_cart_fetch_stats()) — a better hit rate here
 * provably did NOT mean a better frame rate. */
#define MSX_CART_VICTIM_SLOTS  0

/* byte_offset/dest are always MSX_CART_PAGE_SIZE-aligned/sized. Return
 * true on success (dest fully filled); false leaves dest untouched
 * (stale cache content persists — a visible/audible glitch, not a
 * crash) and the fetch will be retried next time this bank is selected. */
typedef bool (*msx_cart_fetch_fn)(void *userdata, uint8_t slot,
                                    uint32_t byte_offset, uint8_t *dest);

/* -----------------------------------------------------------------------
 * Keyboard
 * ----------------------------------------------------------------------- */
#define MSX_KEY_ROWS        11

/* Row indices (matches standard MSX keyboard matrix) */
#define MSX_KEY_ROW_DIGIT   0   /* 0-7: digit row */
#define MSX_KEY_ROW_MISC    1   /* ; ] [ \ = - 9 8 */
#define MSX_KEY_ROW_ALPHA1  2   /* B A ~ ` / . , M */
#define MSX_KEY_ROW_ALPHA2  3   /* J I H G F E D C */
#define MSX_KEY_ROW_ALPHA3  4   /* R Q P O N M L K */
#define MSX_KEY_ROW_ALPHA4  5   /* Z Y X W V U T S */
#define MSX_KEY_ROW_CTRL    6   /* F3 F2 F1 CODE CAPS GRAPH CTRL SHIFT */
#define MSX_KEY_ROW_FUNC    7   /* RET SEL BS STOP TAB ESC F5 F4 */
#define MSX_KEY_ROW_ARROW   8   /* RIGHT DOWN UP LEFT DEL INS HOME SPACE */
#define MSX_KEY_ROW_NUM1    9   /* NUM4 NUM3 NUM2 NUM1 NUM0 / + * */
#define MSX_KEY_ROW_NUM2    10  /* . , - 9 8 7 6 5 (numpad) */

/* -----------------------------------------------------------------------
 * Audio
 * ----------------------------------------------------------------------- */
/* 2026-11-11: 22222 (was 22050) = the rate the PWM ISR actually consumes
 * samples at (modmsx.c: add_repeating_timer_us(-45) -> 1e6/45 Hz).
 * PSG/SCC are synthesized at this rate and audio_generate_scanline()
 * produces exactly MSX_AUDIO_RATE/MSX_FPS samples per emulated frame, so
 * at 60 FPS production == consumption: no ring overflow drops (heard as
 * a 60Hz roughness once Mega ROMs reached 60 FPS) and no pitch offset
 * from synthesizing at one rate while playing at another. */
#define MSX_AUDIO_RATE      22222u
/* samples per frame = 22222 / 60 = ~370.4; buffer with margin */
#define MSX_AUDIO_BUF_SIZE  384u   /* one frame: at most ceil(22222/60) = 371 */

/* -----------------------------------------------------------------------
 * MSX system state
 * ----------------------------------------------------------------------- */
typedef struct {
    /* Z80 CPU */
    z80  cpu;

    /* VDP: TMS9918A */
    VrEmuTms9918 *vdp;

    /* PSG: AY-3-8910 */
    PSG *psg;

    /* Memory */
    uint8_t  bios[MSX_BIOS_SIZE];        /* slot 0 (32KB) */
    uint8_t  ram[MSX_RAM_SIZE];          /* slot 3 (64KB) */
    uint8_t *cart[2];                    /* slot 1, slot 2 (heap-allocated, full-ROM mode) */
    /* 2026-08-31: capacity currently malloc'd at cart[slot] (>= cart_size
     * below) — msx_cart_alloc() keeps reusing this block across cart
     * swaps within the same slot rather than free()ing and re-malloc()ing
     * every time (msx_eject_cart() leaves it in place). Repeated
     * malloc()/free() cycles on the small (64KB) MICROPY_C_HEAP_SIZE heap
     * were observed on real hardware to fail a 32KB allocation with
     * plenty of nominal free space, because nothing else on that heap
     * ever moves to defragment it (same non-compacting-allocator lesson
     * this project already hit on the separate MicroPython GC heap for
     * BIOS/cart loading — see msx_cart_alloc()'s comment in msx_core.c
     * for why a *static* buffer, tried first, isn't the fix either: it
     * grows msx_state_t's static footprint, which starves the GC heap
     * the exact same way a bigger C heap reservation did). */
    uint32_t cart_alloc_cap[2];
    uint32_t cart_size[2];
    uint8_t  cart_type[2];               /* MSX_MAPPER_* */
    uint8_t  cart_bank[2][4];            /* active 8KB-page per window (ASCII8/Konami) */

    /* Mega ROM (SD-backed, lazily-paged) mode — see MSX_CART_PAGE_SIZE
     * above. cart_size[]/cart_type[]/cart_bank[] above are shared with
     * the full-ROM path; these are additional. */
    bool      cart_paged[2];             /* true = paged mode (cart[]/malloc unused) */
    uint8_t  *cart_cache[2];             /* (4 + MSX_CART_VICTIM_SLOTS) * MSX_CART_PAGE_SIZE,
                                          * malloc'd when paged — the first 4 pages are the
                                          * windows themselves (fixed position, same layout
                                          * as before victim slots existed), the rest are the
                                          * shared victim pool. Fixed size regardless of the
                                          * loaded ROM, so msx_load_cart_paged() keeps this
                                          * block allocated and reuses it across same-mode
                                          * (paged-to-paged) swaps rather than free()ing and
                                          * malloc()ing the identical size back every time —
                                          * see its comment for the real-hardware C-heap-
                                          * fragmentation failure this avoids (same lesson as
                                          * cart_alloc_cap[] below, just for this field). Only
                                          * msx_eject_cart()/msx_load_cart() (leaving paged
                                          * mode entirely) actually free it. */
    int32_t   cart_cache_page[2][4];     /* ROM page (8KB units) resident per window, -1=none */
    int32_t   cart_victim_page[2][MSX_CART_VICTIM_SLOTS]; /* ROM page resident in each shared
                                          * victim slot, -1=none — see cart_page_refill() */
    uint8_t   cart_victim_next[2];       /* round-robin index: which victim slot the next
                                          * eviction writes into */
    /* SCC register shadow (MSX_MAPPER_KONAMI_SCC carts only — see the
     * SCC external output block above). One shared copy: a second SCC
     * cart in the other slot is not a real-world case worth 2x the RAM. */
    uint8_t   scc_wave[0x80];            /* 0x9800-0x987F (ch3/ch4 share 0x60-0x7F) */
    uint8_t   scc_reg[0x10];             /* 0x9880-0x988F: freq x10, vol x5, keyon */
    uint8_t   scc_deform;                /* 0x98E0-0x98FF test/deformation register */
    /* Built-in SCC synthesis (2026-11-09, 調査用/SCC内蔵音源_実現可能性検討.md) —
     * rendered from the shadow above in audio_generate_scanline(). */
    uint32_t  scc_step[5];               /* 16.16 phase advance per output sample */
    uint32_t  scc_phase[5];              /* 16.16 read position into the 32-pt wave */
    bool      scc_internal;              /* render SCC into audio_buf (default true) */
    uint16_t  scc_gain;                  /* SCC level vs PSG, 256 = 1:1 (default) */
    uint32_t  audio_acc;                 /* sample-rate accumulator, see audio_generate_scanline() */
    /* Built-in YM2413 / MSX-MUSIC (2026-11-12, emu2413). I/O ports 0x7C
     * (address) / 0x7D (data); "APRLOPLL" at 0x4018 of an otherwise empty
     * cart slot 2 so software detects it. Rendered only once the Z80 has
     * written to it (fm_active), so non-FM titles pay nothing. */
    OPLL     *opll;                      /* NULL if the C-heap allocation failed */
    bool      fm_enabled;                /* msx.ini fm=on|off (default on) */
    bool      fm_active;                 /* set by the first 0x7D write after reset */
    bool      fm_id;                     /* msx.ini fm_id=on: empty slot 2 answers
                                          * "APRLOPLL" (default off, 2026-11-12 — it has
                                          * no FM-BIOS behind it, and titles that then call
                                          * the BIOS, e.g. R-Type at 0x4113, crash) */
    uint8_t   fm_addr;                   /* last 0x7C value */
    uint16_t  fm_gain;                   /* 256 = default level */
    uint8_t  *fmpac_sram;                /* FM-PAC 8KB SRAM (C heap, allocated while an
                                          * MSX_MAPPER_FMPAC cart is loaded; NULL otherwise
                                          * or if malloc failed -> reads 0xFF). RAM only,
                                          * not persisted to SD (2026-11-12). */
    uint16_t  psg_gain;                  /* PSG level, 256 = unchanged (default), 0 = mute */
    int32_t   psg_dc;                    /* PSG DC-blocker state, Q8 */
    /* 2026-11-10: per-window read pointers for paged carts (RAM cache
     * pages, or XIP flash when cart_xip[] is set) — see cart_page_ptr(). */
    const uint8_t *cart_win[2][4];
    const uint8_t *cart_xip[2];          /* whole ROM, memory-mapped flash; NULL = not XIP */
    msx_cart_fetch_fn cart_fetch_cb;     /* set once via msx_set_cart_fetch_cb() */
    void     *cart_fetch_userdata;

    /* WD1793/WD2793-compatible FDC register emulation (see wd179x.h) —
     * mode=disk virtual FDD support (mp/msx_fdd.py). Always checked
     * against cart slot 1 (index 0) specifically in msx_mem_read()/
     * msx_mem_write() below, since that's the only slot a Disk ROM is
     * ever loaded into (see main.py's mode=disk handling) — not a
     * per-slot array like cart[]/cart_size[] above. */
    msx_fdc_t fdc;

    /* I/O chip state */
    uint8_t  slot_select;                /* PPI port A: slot select per 16KB page */
    uint8_t  key_matrix[MSX_KEY_ROWS];  /* keyboard rows, active-low */
    uint8_t  key_row;                    /* currently selected matrix row (PPI port C[3:0]) */
    uint8_t  ppi_c;                      /* PPI port C mirror */
    uint8_t  psg_reg;                    /* PSG selected register index */

    /* Framebuffer: RGB565, 256 × 192 (stored big-endian for ILI9341 DMA).
     * Double-buffered so a display render (DMA) can run concurrently with
     * the next msx_run_frame() call. msx_run_frame() always writes into
     * the buffer NOT indexed by framebuf_ready_idx, then flips the index
     * at the end; the display/render functions always read
     * framebuf[framebuf_ready_idx] (the most recently completed frame). */
    uint16_t framebuf[2][MSX_SCREEN_W * MSX_SCREEN_H] __attribute__((aligned(4)));
    uint8_t  framebuf_ready_idx;

    /* Pre-computed TMS9918 palette → RGB565 (big-endian) */
    uint16_t palette565[16];

    /* Per-scanline pixel row buffer (reused each scanline) */
    uint8_t  scanline_buf[MSX_SCREEN_W];

#ifndef MSX_BOARD_PIZERO   /* LCD only; ~6.9KB PiZero needs for its GC heap */
    /* Scaled (1.5x) output staging buffers, MSX_DISP_ROW_BATCH rows each —
     * double-buffered so the CPU can build the next batch while DMA sends
     * the current one. */
    uint16_t disp_row_buf[2][MSX_DISP_ROW_BATCH * MSX_DISP_W];

    /* Precomputed output-column -> source-column mapping for display
     * scaling (avoids a division per pixel in the hot render path). */
    uint16_t disp_col_src[MSX_DISP_W];
#endif

    /* Timing */
    uint32_t frame_tcycles;              /* T-states elapsed in current frame */
    uint8_t  current_line;              /* scanline counter (0–261) */

    /* Audio sample ring buffer (int16_t, one channel) */
    int16_t  audio_buf[MSX_AUDIO_BUF_SIZE];
    uint32_t audio_write_pos;           /* producer index */
    uint32_t audio_samples_per_frame;   /* pre-computed: MSX_AUDIO_RATE / MSX_FPS */

    /* SPI display hardware (set by msx_setup_display / msx_init_display_hardware) */
    void    *spi_inst;
    uint8_t  spi_cs_pin;
    uint8_t  spi_dc_pin;
    uint8_t  spi_rst_pin;
    uint8_t  spi_bl_pin;
    uint32_t spi_baudrate;
    uint32_t spi_actual_baudrate;   /* actual Hz reported by spi_set_baudrate() */
    bool     display_ready;

    /* Actual panel size in use (set by msx_init_display_hardware(); e.g.
     * 480x320 for the ST7796/MSP4021 or 320x240 for the ILI9341/MSP2402).
     * msx_render_to_display_1to1() centers the native 256x192 image
     * within this at runtime — LCD_W/LCD_H (msx_core.h) are only the
     * compile-time default/max, used to size the black-screen-clear
     * buffer and the (currently unused) scaled display path. */
    uint16_t lcd_w, lcd_h;
    bool     rotate_180;    /* MADCTL variant: false=0x28, true=0xE8 */

    /* HDMI bridge output (set by msx_init_hdmi_output()) — sends the native
     * 256x192 framebuf, converted to RGB332, over the same SPI1 bus as the
     * LCD/SD (shared MOSI/SCK) to a dedicated CS pin, for a second Pico 2 +
     * PICO-HDMI-PLUS running the shared ../../../hdmi_bridge_receiver
     * firmware (sibling project — see its README.md; originally developed
     * here as hdmi_bridge/phase2_receiver, later split out since the
     * protocol became fully self-describing and receiver-side generic).
     * See also hdmi_bridge/README.md for this project's own HDMI addon
     * background/history. Disabled (hdmi_ready=false) unless explicitly
     * initialized — must not affect users without the HDMI addon. */
    uint8_t  hdmi_cs_pin;
    uint32_t hdmi_baudrate;
    bool     hdmi_ready;
    /* Receiver upscale factor sent in every PKT_FRAME header (set by
     * msx_set_hdmi_scale(); msx.ini: hdmi_scale=). 0 (msx_init()'s
     * memset) is treated as 1. */
    uint8_t  hdmi_scale;

    /* Joystick (PSG I/O Port A/B, register 14/15): joy_state[0]=JOY1,
     * [1]=JOY2, active-low bitmask (bit0 Up,1 Down,2 Left,3 Right,
     * 4 TriggerA,5 TriggerB, bits 6-7 unused=1). joy_select tracks the
     * port last selected via a register-15 write (bit 6). */
    uint8_t  joy_state[2];
    uint8_t  joy_select;

    /* Flags */
    bool     bios_loaded;
    bool     initialized;
} msx_state_t;

/* -----------------------------------------------------------------------
 * Save-state layout (binary blob, ~64 KB)
 *
 * Captures: Z80 registers, RAM, mapper bank registers, I/O state, VDP regs.
 * VRAM is NOT saved (programs redraw every frame; this keeps the blob small).
 * ----------------------------------------------------------------------- */
#define MSX_SAVE_MAGIC   "MSX1SAV1"   /* 8 bytes, last byte = version */
#define MSX_SAVE_HDR_SZ  64u          /* fixed header, padded to 64 bytes */

typedef struct __attribute__((packed)) {
    char     magic[8];          /* "MSX1SAV1"                           */
    /* Z80 main registers */
    uint16_t pc, sp, ix, iy;
    uint8_t  a,  f;             /* f = packed flags (S Z Y H X P N C)  */
    uint8_t  b,  c, d, e, h, l;
    /* Z80 alternate registers */
    uint8_t  a_, f_, b_, c_, d_, e_, h_, l_;
    /* Z80 special */
    uint8_t  i,  r;
    uint8_t  iff1, iff2;
    uint8_t  int_mode;
    uint8_t  halted;
    /* I/O */
    uint8_t  slot_select;
    uint8_t  psg_reg;
    uint8_t  key_row;
    uint8_t  ppi_c;
    /* VDP registers (R0–R7) */
    uint8_t  vdp_regs[8];
    /* Mapper bank registers: [slot 0..1][page 0..3] */
    uint8_t  cart_bank[2][4];
    /* Reserved / padding to 80 bytes */
    uint8_t  _pad[6];
    /* RAM image (64 KB) */
    uint8_t  ram[MSX_RAM_SIZE];
} msx_save_t;

/* -----------------------------------------------------------------------
 * Public API
 * ----------------------------------------------------------------------- */

/* Initialize MSX state (does not start emulation). */
void msx_init(msx_state_t *msx);

/* Direct C-level accessor to the single global msx_state instance owned
 * by modmsx.c (static there) — for other C modules in this project
 * (e.g. modmsx_ui.c) that want to call msx_render_*()/msx_get_vram_ptr()/
 * etc. directly instead of going through modmsx.c's Python bindings.
 * Defined in modmsx.c. */
msx_state_t *msx_get_state(void);

/* Direct C-level accessor to modmsx.c's lazily-malloc'd 4KB scratch
 * buffer (MSX_SCRATCH_SIZE there) — same buffer msx.get_scratch_view()
 * hands out to Python, just reached without a Python call. Raises
 * MemoryError (via mp_raise_type()) if the C heap is exhausted, same as
 * msx.get_scratch_view(). Defined in modmsx.c. */
uint8_t *msx_get_scratch_buf(void);

/* Load 32KB MSX BIOS/BASIC ROM into slot 0. */
bool msx_load_bios(msx_state_t *msx, const uint8_t *data, uint32_t size);

/* Direct pointer to the 32KB BIOS buffer (msx->bios) plus a matching
 * "mark loaded" call, for zero-copy loading (e.g. reading straight from
 * SD into this buffer instead of a separate ~32KB scratch buffer) — see
 * msx_mark_bios_loaded()'s comment in msx_core.c. Always valid once
 * msx_init() has run. */
uint8_t *msx_get_bios_ptr(msx_state_t *msx);
bool msx_mark_bios_loaded(msx_state_t *msx, uint32_t size);

/* Load cartridge ROM into slot (0=slot1, 1=slot2).
 * data must remain valid for the lifetime of the emulator.
 * mapper: MSX_MAPPER_* (use MSX_MAPPER_PLAIN for auto-detect). */
bool msx_load_cart(msx_state_t *msx, uint8_t slot, const uint8_t *data,
                   uint32_t size, uint8_t mapper);

/* Two-phase, zero-copy alternative to msx_load_cart() — see
 * msx_cart_finalize()'s comment in msx_core.c. msx_cart_alloc() mallocs
 * msx->cart[slot] and returns it (NULL on failure) so the caller can
 * write the ROM directly into that memory; msx_cart_finalize() then does
 * the mapper-detect/bank-init work msx_load_cart() normally does right
 * after its memcpy. */
uint8_t *msx_cart_alloc(msx_state_t *msx, uint8_t slot, uint32_t size);
/* Like msx_cart_alloc(), but mallocs exactly `size` (no rounding up to
 * MSX_CART_INRAM_MAX, no reuse) — for the 16KB FM-BIOS ROM kept in slot 2
 * (msx.ini fm_rom=). Follow with msx_cart_finalize(). */
uint8_t *msx_cart_alloc_exact(msx_state_t *msx, uint8_t slot, uint32_t size);
bool msx_set_cart_rom(msx_state_t *msx, uint8_t slot, const uint8_t *rom, uint32_t size);
bool msx_cart_finalize(msx_state_t *msx, uint8_t slot, uint8_t mapper);

/* Register the callback used to fetch an 8KB page from backing storage
 * for paged/Mega-ROM carts (see msx_load_cart_paged()). One callback
 * serves both cart slots; it receives the slot number on each call.
 * Call once at startup (idempotent — safe to call again after msx_init()
 * re-zeroes the state, since that wipes this pointer too). */
void msx_set_cart_fetch_cb(msx_state_t *msx, msx_cart_fetch_fn cb, void *userdata);

/* Cumulative counts since boot, for measuring megarom bank-switch/cache-miss
 * frequency on real hardware: bankswitch_count is every bank-select
 * register write for a paged cart (hit or miss); fetch_count is the
 * subset that missed the cache and paid a synchronous backing-storage
 * read. Either output pointer may be NULL to skip it. */
void msx_get_cart_fetch_stats(msx_state_t *msx, uint32_t *bankswitch_count,
                               uint32_t *fetch_count);

/* Load a cartridge in "paged" mode: the ROM stays in backing storage and
 * only the 4 currently bank-switched-in 8KB windows are kept resident
 * (32KB total, regardless of the ROM's real size) — see the Mega ROM
 * comment block above. Requires msx_set_cart_fetch_cb() to have been
 * called first. mapper must be an explicit MSX_MAPPER_* (ASCII-8/
 * ASCII-16/KONAMI — MSX_MAPPER_PLAIN is rejected, paging only makes
 * sense for bank-switched carts). Use msx_detect_mapper() beforehand to
 * choose it from a prefix of the ROM without loading the whole thing. */
bool msx_load_cart_paged(msx_state_t *msx, uint8_t slot, uint32_t total_size,
                          uint8_t mapper);

/* 2026-11-10: load a Mega ROM that already sits, whole, in memory-mapped
 * (XIP) flash — see src/cart_xip.c. Bank switches then just repoint the
 * windows into it: no RAM cache, no fetch callback. rom must stay valid
 * (and unmodified) until the cart is ejected. mapper as for
 * msx_load_cart_paged(). */
bool msx_load_cart_xip(msx_state_t *msx, uint8_t slot, const uint8_t *rom,
                       uint32_t total_size, uint8_t mapper);

/* 2026-11-12: mapper detection for a ROM whose whole image is readable
 * (e.g. XIP flash): recognizes layouts the 4KB-prefix write-pattern scan
 * can't (R-Type: no "AB" header in block 0, one at 16KB block 0x17),
 * then falls back to msx_detect_mapper() on the first prefix_len bytes.
 * Returns MSX_MAPPER_PLAIN if nothing matched. */
uint8_t msx_detect_mapper_full(const uint8_t *rom, uint32_t size, uint32_t prefix_len);

/* Run the same mapper-detection heuristic msx_load_cart() uses
 * internally against a caller-supplied buffer (e.g. just the first 64KB
 * of a large ROM) — lets the caller pick a mapper for
 * msx_load_cart_paged() without needing the whole ROM in RAM. */
uint8_t msx_detect_mapper(const uint8_t *data, uint32_t size);

/* Built-in SCC synthesis on/off (default on) and its level relative to
 * PSG (256 = 1:1, 0 = silent). */
void msx_set_scc_internal(msx_state_t *msx, bool enable, uint16_t gain);

/* PSG level in the mix (256 = unchanged, 0 = muted) — e.g. to listen to
 * the SCC alone. */
void msx_set_psg_gain(msx_state_t *msx, uint16_t gain);

/* Built-in YM2413 on/off (default on) and level (256 = default, 0-1024).
 * Off = ports ignored and no "APRLOPLL" signature, so software falls
 * back to PSG/SCC music. */
void msx_set_fm(msx_state_t *msx, bool enable, uint16_t gain);
void msx_set_fm_id(msx_state_t *msx, bool enable);

/* Rebuild the Z80 direct-read map (z80.h rmap[]) from the current slot
 * select / cart state. Called internally on every change; also call it
 * after poking slot_select or other memory-map state from outside. */
void msx_rmap_update(msx_state_t *msx);

/* YM2413 is rendered on core1: wait until core1 has finished the
 * frame it is rendering and is idling in RAM. Call before anything that
 * may write flash from Python (e.g. the runtime menu). No-op elsewhere. */
void msx_fm_sync(void);
/* Renders the pending YM2413 frame; core1 only (PiZero: disp_dvi.c calls it
 * from its idle loop, after msx_fm_core1_ready() on core0). */
void msx_fm_core1_poll(void);
void msx_fm_core1_ready(void);
/* Register writes dropped because one frame logged more than the
 * per-frame limit (diagnostic; 0 on boards without the core1 path). */
uint32_t msx_fm_log_overflow(void);
/* Cumulative microseconds: core0 waiting for core1 at frame end, and
 * core1 rendering FM (diagnostics; both 0 without the core1 path). */
void msx_fm_stats(uint32_t *wait_us, uint32_t *render_us);

/* Save-state trailer for the YM2413 (written after the SCC one): magic +
 * address latch + the 64 registers, replayed on load. */
#define MSX_FM_STATE_MAGIC "OPL1"
#define MSX_FM_STATE_SZ    (4u + 1u + 0x40u)
void msx_fm_state_save(const msx_state_t *msx, uint8_t *buf);
void msx_fm_state_load(msx_state_t *msx, const uint8_t *buf, uint32_t len);

/* Save-state trailer carrying the SCC shadow, written after the VRAM
 * image by the save/load code (modmsx_ui.c). Old saves without it still
 * load — msx_scc_state_load() then just resets the SCC to silence. */
#define MSX_SCC_STATE_MAGIC "SCC1"
#define MSX_SCC_STATE_SZ    (4u + 0x80u + 0x10u + 1u)
void msx_scc_state_save(const msx_state_t *msx, uint8_t *buf);
/* buf may be NULL / len short (no trailer) -> SCC reset. */
void msx_scc_state_load(msx_state_t *msx, const uint8_t *buf, uint32_t len);

/* Eject cartridge. */
void msx_eject_cart(msx_state_t *msx, uint8_t slot);

/* Virtual FDD (mode=disk, mp/msx_fdd.py): msx->fdc (wd179x.h) is a plain
 * struct member, not wrapped in msx_core-level functions — callers (i.e.
 * modmsx.c) use wd179x.h's own msx_fdc_enable()/msx_fdc_disable()/
 * msx_fdc_set_io_cb()/msx_fdc_reset() directly against &msx->fdc. Call
 * msx_fdc_set_io_cb() again after every msx_init() (full-state memset,
 * same requirement as msx_set_cart_fetch_cb() above). */

/* Hard reset (re-runs BIOS boot sequence). */
void msx_reset(msx_state_t *msx);

/* Reconfigure clk_peri to track clk_sys directly (bypassing its divider).
 * clk_peri feeds the SPI/UART baud-rate dividers; on this board it defaults
 * to a fixed 48MHz regardless of machine.freq(), silently capping SPI baud
 * well below what's requested. Call once at startup, then re-create any
 * machine.UART objects afterward so their baud divisor is recalculated
 * against the new clk_peri. */
void msx_boost_peri_clock(void);

/* Give DMA (read+write) top priority on the bus fabric over the
 * processors. Measured fix for: msx.render_to_display_1to1() +
 * msx.wait_display() dropping from ~15ms to ~39ms per frame purely from
 * calling usb_host.init() (USB host mode contends with our SPI DMA
 * channel for bus arbitration; unrelated to audio or cart content —
 * verified empirically). Call once at startup, any time. */
void msx_boost_dma_priority(void);

/* Set joystick port state. port: 0=JOY1, 1=JOY2. state: active-low
 * bitmask — bit0 Up, bit1 Down, bit2 Left, bit3 Right, bit4 TriggerA,
 * bit5 TriggerB (0=pressed, 1=released); bits 6-7 ignored (forced to 1).
 * Call once per frame (or on change) from the Python GPIO poll. */
void msx_set_joystick(msx_state_t *msx, uint8_t port, uint8_t state);

/* Full ILI9341/ST7796 hardware initialization: configures GPIO, SPI,
 * reset sequence, and sends the init command sequence (identical for
 * both panels — same MADCTL etc.). Call once at boot.
 * spi_id: 0=spi0, 1=spi1. baudrate: SPI clock in Hz (e.g. 62500000).
 * mosi_pin, sck_pin: SPI function GPIO pins.
 * cs_pin, dc_pin, rst_pin, bl_pin: control GPIO pins.
 * lcd_w, lcd_h: panel size — 480,320 for ST7796 (MSP4021) or 320,240 for
 * ILI9341 (MSP2402). msx_render_to_display_1to1() centers the native
 * 256x192 image within this at runtime.
 * rotate_180: false=normal orientation (MADCTL 0x28), true=180°-flipped
 * (MADCTL 0xE8, i.e. MX/MY bits inverted vs 0x28 — same MV/BGR bits, so
 * the panel stays in landscape and the CASET/PASET window math in
 * msx_render_to_display_1to1() is unaffected). Only these two values are
 * meaningful (a bool, not an angle) — true 90°/270° would need portrait
 * MADCTL mode plus actually rotating the 256x192 image content, not just
 * a register bit; not implemented. This is LCD-only: msx_render_to_hdmi()
 * never reads it and always sends the framebuf non-rotated, independent
 * of whatever this was set to. */
void msx_init_display_hardware(msx_state_t *msx,
                                uint8_t spi_id, uint32_t baudrate,
                                uint8_t mosi_pin, uint8_t sck_pin,
                                uint8_t cs_pin,  uint8_t dc_pin,
                                uint8_t rst_pin, uint8_t bl_pin,
                                uint16_t lcd_w, uint16_t lcd_h,
                                bool rotate_180);

/* Store SPI config for use by msx_render_to_display (when SPI is
 * already initialized by Python display driver). */
void msx_setup_display(msx_state_t *msx, void *spi_inst,
                       uint8_t cs_pin, uint8_t dc_pin);

/* Execute one full video frame (~59659 T-states).
 * Renders 192 VDP scanlines into framebuf and generates audio samples.
 * Returns the number of audio samples written to audio_buf this frame. */
uint32_t msx_run_frame(msx_state_t *msx);

/* Start DMA transfer of framebuf → ST7796 (non-blocking).
 * Call msx_wait_display() before the next call to msx_render_to_display(). */
void msx_render_to_display(msx_state_t *msx);

/* Same as msx_render_to_display(), but sends the native 256x192 framebuf
 * 1:1 (no 1.5x scaling), centered on the panel, in a single DMA transfer.
 * Sends ~2.25x less data — for comparing perceived speed/FPS against the
 * scaled path. Also non-blocking; call msx_wait_display() afterward. */
void msx_render_to_display_1to1(msx_state_t *msx);

/* Wait for the DMA display transfer to complete (blocking). */
void msx_wait_display(msx_state_t *msx);

/* -----------------------------------------------------------------------
 * Onboard DVI output (Waveshare RP2350-PiZero only) — see
 * src/msx/display/disp_dvi.c and 調査用/RP2350-PiZero_HDMI出力適用調査.md.
 * These are only declared (and disp_dvi.c only built) when the board's
 * micropython_msx.cmake branch defines MSX_BOARD_PIZERO — a Pico 2 build
 * never sees or links this API, so main.py/modmsx.c must probe for it
 * with getattr(msx, "init_display_hardware_dvi", None) the same way
 * board_config.py already probes for msx.get_board_type(). NOT YET REAL-
 * HARDWARE VERIFIED (2026-09-20, phase 3 first draft) — this is new,
 * unexercised code; see disp_dvi.c's header comment for the open
 * questions real hardware bring-up needs to resolve.
 * ----------------------------------------------------------------------- */
#ifdef MSX_BOARD_PIZERO
/* Brings up onboard DVI (PIO-driven TMDS on GPIO32-39, 640x480p60,
 * DVI_VERTICAL_REPEAT=2 scanned out from a 320x240 source buffer) and
 * launches core1 as a dedicated, self-contained DVI driver (both the
 * scanline producer, via dvi_inst's scanline_callback hook, and the
 * dvi_scanbuf_main_16bpp() TMDS encoder run there) — core0 is left free
 * for Z80/VDP/PSG emulation + the MicroPython VM, never touches DVI
 * again after this call. Allocates a single (not double-buffered —
 * ~150KB is already a large fraction of the RP2350's 520KB SRAM; see
 * disp_dvi.c) persistent 320x240 RGB565 framebuffer from the C heap. */
/* Returns false (no C-heap for the ~150KB framebuffer, or PIO/DVI init
 * failed) or true (DVI signal actually started). 2026-09-22: this used
 * to return void and silently do nothing on failure — real-hardware
 * bring-up found MICROPY_C_HEAP_SIZE too small to ever satisfy this
 * allocation, and the failure was invisible (no print, no exception)
 * until traced down separately. modmsx.c's binding surfaces this. */
bool msx_init_display_hardware_dvi(msx_state_t *msx);

/* Composes the just-completed framebuf[framebuf_ready_idx] (native
 * 256x192) into the DVI driver's persistent 320x240 buffer, centered
 * (32px left/right, 24px top/bottom border, filled black once at init
 * and never touched again). Call once per completed MSX frame, analogous
 * to msx_render_to_display_1to1() — but unlike that function this is
 * synchronous/blocking (a few hundred us; no DMA handoff — core1 reads
 * the buffer directly and continuously, there is nothing to wait for). */
void msx_render_to_display_dvi(msx_state_t *msx);

/* 2026-09-26 real-hardware bring-up diagnostic aid — see disp_dvi.c's own
 * comment above msx_dvi_debug_info(). modmsx.c exposes this as
 * msx.dvi_debug() -> (heartbeat, late_scanline_ctr). */
void msx_dvi_debug_info(uint32_t *heartbeat, uint32_t *late_ctr, uint32_t *pump_us);
#endif

/* 2026-09-05: LCD backlight on/off (spi_bl_pin GPIO only, no bus access).
 * No-op if the LCD was never initialized (msx->display_ready false —
 * e.g. a display=hdmi boot skipped it entirely). See msx_core.c's
 * comment. */
void msx_set_backlight(msx_state_t *msx, bool on);

/* 2026-09-05: HDMI receiver hardware-reset line (see
 * hdmi_bridge_receiver's notes/sender_reset_line.md and msx_core.c's
 * comment). msx_hdmi_reset_init(reset_pin) configures a spare GPIO wired
 * to the receiver's RUN pin (idle Hi-Z); msx_hdmi_reset_pulse() briefly
 * drives it low to force a hardware reset, then releases it back to
 * Hi-Z. Not tied to msx_state_t — independent of display/HDMI-ready
 * state, since its whole purpose is recovering a receiver that never
 * came up correctly in the first place. */
void msx_hdmi_reset_init(uint8_t reset_pin);
void msx_hdmi_reset_pulse(void);

/* Configure the HDMI bridge output (see hdmi_bridge/README.md). Reuses the
 * same SPI instance already set up for the LCD/SD (msx->spi_inst) — must
 * be called AFTER msx_init_display_hardware(). cs_pin is a new, dedicated
 * chip-select GPIO (GP28) so the bus can be shared without touching the
 * existing LCD/SD wiring. Does nothing (hdmi_ready stays false) unless
 * called — safe no-op for users without the addon. Also sends the current
 * 16-color palette (see msx_send_hdmi_palette()) once, since MSX1's
 * palette is fixed and this is the natural one-time setup point. */
void msx_init_hdmi_output(msx_state_t *msx, uint8_t cs_pin, uint32_t baudrate);

/* Send the current 16-color palette (msx->palette565, converted to RGB332)
 * to the HDMI bridge as a PKT_PALETTE packet (blocking). Already called
 * once by msx_init_hdmi_output(); only needs to be called again manually
 * if the palette were ever to change at runtime (it doesn't on MSX1
 * hardware, but the wire protocol supports it). No-op if
 * msx_init_hdmi_output() was never called. */
void msx_send_hdmi_palette(msx_state_t *msx);

/* Convert framebuf (RGB565) to 4-bit palette indices (2 pixels/byte) and
 * send it to the HDMI bridge Pico 2 over SPI1 as a PKT_FRAME packet
 * (bpp=4, blocking) — half the bytes of sending RGB332 directly, since
 * MSX1 only ever uses 16 colors (see msx_send_hdmi_palette()). Must only
 * be called when the LCD/SD SPI1 bus is idle — i.e. after
 * msx_wait_display() and not concurrently with SD card access — to avoid
 * the bus contention that previously crashed megarom bank-switch loads
 * sharing this same bus. No-op if msx_init_hdmi_output() was never
 * called. Only correct for the actual MSX game screen (guaranteed to use
 * only the 16 palette colors) — for the menu/UI screens, which draw
 * arbitrary colors into the same framebuf, use
 * msx_render_to_hdmi_raw332() instead.
 *
 * The packet header self-describes width/height/bpp/scale (see
 * ../../../hdmi_bridge_receiver/main.c's protocol comment for the
 * shared spec), so the same receiver firmware also serves the PB-1000
 * emulator's sender without reflashing. */
void msx_render_to_hdmi(msx_state_t *msx);

/* Same as msx_render_to_hdmi(), but sends full RGB332 (1 byte/pixel, no
 * palette lookup) as a PKT_FRAME packet with bpp=8. Use this for the
 * menu/UI screens (msx_menu.py's MenuCanvas), which draw arbitrary colors
 * outside the MSX's 16-color hardware palette directly into the same
 * framebuf — msx_render_to_hdmi()'s palette reverse-lookup would render
 * any non-matching color as black. Twice the bytes of msx_render_to_hdmi(),
 * but menu screens are drawn far less often than game frames so this
 * doesn't matter for overall performance. */
void msx_render_to_hdmi_raw332(msx_state_t *msx);

/* Sends one all-black PKT_FRAME (RAW332) to the HDMI receiver, independent
 * of the current framebuf content. Call once right after
 * msx_init_hdmi_output() to blank whatever frame the receiver was
 * previously displaying (e.g. left over from a different emulator/session)
 * before this emulator's own first real frame is sent. No-op if
 * msx_init_hdmi_output() was never called. */
void msx_clear_hdmi(msx_state_t *msx);

/* Sets the receiver-side integer upscale factor carried in each PKT_FRAME
 * header (game and menu frames alike). Clamped to 1..HDMI_SCALE_MAX (the
 * receiver's own MAX_SCALE); the receiver further steps it down until the
 * scaled frame fits its 640x480 output, so for MSX's 256x192 anything
 * above 2 behaves as 2. No SPI traffic — takes effect from the next frame
 * sent. Safe to call before msx_init_hdmi_output(). */
#define HDMI_SCALE_DEFAULT 1u /* receiver upscale factor when msx.ini has no hdmi_scale= */
#define HDMI_SCALE_MAX     4u /* matches the receiver's MAX_SCALE */
void msx_set_hdmi_scale(msx_state_t *msx, uint8_t scale);

/* Set a keyboard matrix row value (active-low: 0 = key pressed).
 * row: 0–10, col_mask: bit per column (bit 0 = col 0). */
void msx_set_key_matrix(msx_state_t *msx, uint8_t row, uint8_t col_mask);

/* Clear all keys (release everything). */
void msx_clear_keys(msx_state_t *msx);

/* Free heap resources (cart ROM buffers, VDP, PSG). */
void msx_destroy(msx_state_t *msx);

/* Direct pointer to the VDP's 16KB VRAM buffer (MSX_VRAM_SIZE), for
 * zero-copy save-state read/write. NULL if the VDP isn't initialized. */
uint8_t *msx_get_vram_ptr(msx_state_t *msx);

/* Save/restore emulator state.
 * buf must be at least sizeof(msx_save_t) bytes.
 * msx_save_state_size() returns that exact size. */
size_t msx_save_state_size(void);
bool   msx_save_state(const msx_state_t *msx, void *buf, size_t buf_size);
bool   msx_load_state(msx_state_t *msx, const void *buf, size_t buf_size);

/* Header-only (everything but the 64KB ram[]) variants — MSX_SAVE_HDR_SZ
 * (64) bytes, small enough to never risk a GC/heap allocation failure.
 * Pair with a direct, zero-copy view of msx->ram for the RAM portion
 * (see modmsx.c's msx.get_ram_view()) instead of a second ~64KB buffer. */
size_t msx_save_state_header_size(void);
bool   msx_save_state_header(const msx_state_t *msx, void *buf, size_t buf_size);
bool   msx_load_state_header(msx_state_t *msx, const void *buf, size_t buf_size);

/* -----------------------------------------------------------------------
 * Internal helpers (used by modmsx.c)
 * ----------------------------------------------------------------------- */
uint8_t msx_mem_read(void *userdata, uint16_t addr);
void    msx_mem_write(void *userdata, uint16_t addr, uint8_t data);
uint8_t msx_port_read(z80 *cpu, uint8_t port);
void    msx_port_write(z80 *cpu, uint8_t port, uint8_t data);

/* -----------------------------------------------------------------------
 * Debug helpers (bisecting hangs / desyncs between host and target builds)
 * ----------------------------------------------------------------------- */
/* Execute exactly n raw Z80 instructions (no VDP/audio/timing). Returns the
 * PC after the last instruction executed. */
uint16_t msx_debug_step(msx_state_t *msx, uint32_t n);

/* Snapshot of CPU state for debug printing from Python. */
typedef struct {
    uint16_t pc, sp;
    uint8_t  a, f;
    uint16_t bc, de, hl, ix, iy;
    uint32_t cyc;
    uint8_t  halted;
    uint8_t  iff1;
    uint8_t  int_mode;
} msx_debug_cpu_t;
void msx_debug_get_cpu(const msx_state_t *msx, msx_debug_cpu_t *out);

/* Writes pc/sp/a/f/bc/de/hl/ix/iy back into the live CPU — lets a
 * msx.set_call_hook() callback (which runs with no arguments and no
 * access to the interrupted instruction's registers otherwise) leave the
 * machine in whatever state the replaced subroutine should have left it
 * in, e.g. a return value in HL or a status flag in F. cyc/halted/iff1/
 * int_mode are deliberately not settable here — see set_call_hook's
 * interrupt-vector caveat in doc/extension_api.md for why fiddling with
 * interrupt state this way doesn't do what you'd want anyway. */
void msx_debug_set_cpu(msx_state_t *msx, uint16_t pc, uint16_t sp,
                        uint8_t a, uint8_t f, uint16_t bc, uint16_t de,
                        uint16_t hl, uint16_t ix, uint16_t iy);

/* Read one byte of Z80 address space (through the current slot mapping). */
uint8_t msx_debug_peek(msx_state_t *msx, uint16_t addr);

/* Actual SPI baud rate (Hz) last achieved by msx_render_to_display(),
 * as reported by the hardware (may differ from the requested rate due to
 * clock-divider granularity). 0 if never rendered. */
uint32_t msx_debug_get_spi_baud(const msx_state_t *msx);

/* clk_sys and clk_peri frequencies (Hz) as currently configured.
 * clk_peri feeds the SPI baud-rate divider — if it's lower than expected,
 * the requested SPI baud can silently be clamped much lower. */
void msx_debug_get_clocks(uint32_t *clk_sys_hz, uint32_t *clk_peri_hz);

/* Run exactly one scanline's worth of T-states (like msx_run_frame's inner
 * loop for one line), with video/audio/interrupt sub-steps individually
 * toggleable, to bisect hangs between subsystems.
 * line: 0-261 (matches MSX_LINES_TOTAL); used for video active-line test
 * and interrupt-line check, but does NOT persist any frame state. */
void msx_debug_run_line(msx_state_t *msx, uint32_t line,
                         bool do_video, bool do_audio, bool do_int);

/* PSG internal state snapshot, for bisecting audio-path hangs. */
typedef struct {
    uint8_t  quality;
    uint32_t clk, rate, base_incr;
    uint32_t realstep, psgtime, psgstep, freq_limit;
    uint8_t  env_ptr, env_pause, env_continue, env_face;
    uint16_t env_freq;
    uint32_t env_count;
    uint16_t freq0, count0;
} msx_debug_psg_t;
void msx_debug_get_psg(const msx_state_t *msx, msx_debug_psg_t *out);

/* Call PSG_calc() exactly n times in a row; returns the last sample.
 * Used to bisect exactly which call hangs. */
int16_t msx_debug_psg_calc_n(msx_state_t *msx, uint32_t n);

#endif /* MSX_CORE_H */
