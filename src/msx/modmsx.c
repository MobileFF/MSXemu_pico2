/*
 * modmsx.c — MicroPython C module for MSX1 emulator
 *
 * Exposes the `msx` module to MicroPython.
 *
 * Usage from Python:
 *   import msx
 *   msx.init()
 *   msx.load_bios(bytes_obj)
 *   msx.load_cart(0, bytes_obj)       # slot 0 = cartridge slot 1
 *   msx.reset()
 *   while True:
 *       n_samples = msx.run_frame()
 *       msx.render_to_display()
 *       fb = msx.get_framebuf()       # memoryview, RGB565 big-endian
 *       audio = msx.get_audio_buf(n_samples)
 */

#include "mpconfigport.h"
#include "py/runtime.h"
#include "py/obj.h"
#include "py/objstr.h"
#include "py/objlist.h"
#include "py/mphal.h"
#include "py/stream.h"

#include "msx_core.h"
#include <stdlib.h>

#ifdef __arm__
#include "hardware/spi.h"
#include "hardware/gpio.h"
#include "hardware/pwm.h"
#include "hardware/clocks.h"
#include "hardware/timer.h"
#include "pico/time.h"
#include <malloc.h>
#define HAVE_PICO_SDK 1
#else
#define HAVE_PICO_SDK 0
#endif

/* -----------------------------------------------------------------------
 * Single global MSX state (one MSX per Pico)
 * ----------------------------------------------------------------------- */
static msx_state_t msx_state;
static bool msx_global_initialized = false;

/* msx_get_state() — direct C-level accessor to the single global
 * msx_state instance, for OTHER C modules in this project (e.g.
 * src/modmsx_ui.c, the 2026-10-16 UI-layer C port) that need to call
 * msx_render_to_display_1to1()/msx_get_vram_ptr()/etc. directly instead
 * of bouncing through this module's Python bindings. msx_state itself
 * stays `static` (this file remains its sole owner/initializer) — this
 * is a deliberate narrow accessor, not a reason to make the global
 * itself extern. */
msx_state_t *msx_get_state(void) {
    return &msx_state;
}

/* Save-state header scratch buffer — MSX_SAVE_HDR_SZ (64) bytes only.
 * The ~64KB RAM portion is NOT duplicated here: msx.get_ram_view() hands
 * out a zero-copy view of msx_state.ram directly (that memory already
 * exists as part of the live emulator state). A one-shot ~64KB
 * *contiguous* allocation from MicroPython's non-compacting GC heap
 * reliably fails with MemoryError once the heap has any scattered live
 * objects in it (measured: failed with 100KB+ nominally free after normal
 * gameplay/menu use) — this design avoids ever needing one. */
static uint8_t g_state_hdr_buf[MSX_SAVE_HDR_SZ];

/* -----------------------------------------------------------------------
 * Mega ROM (SD-backed paged cart) support
 *
 * msx.load_cart_paged() keeps an open Python file object per cart slot
 * so msx_core.c's cart_fetch_cb (cart_fetch_from_pyfile below) can seek +
 * read a fresh 8KB page whenever a bank-switch write needs one not
 * already cached. These are declared as MicroPython GC root pointers —
 * without that, the GC would have no other reference to the file object
 * and could collect it out from under this module's raw mp_obj_t copy. */
MP_REGISTER_ROOT_POINTER(mp_obj_t msx_cart_file0);
MP_REGISTER_ROOT_POINTER(mp_obj_t msx_cart_file1);

/* Virtual FDD (mode=disk, mp/msx_fdd.py) — the mounted .dsk image's open
 * Python file object, held the same way as msx_cart_file0/1 above (a GC
 * root pointer, since this module's own copy is otherwise invisible to
 * the collector) for fdc_sector_io_from_pyfile() (see msx.fdc_mount()
 * below) to seek/read/write against on each WD179x Read/Write Sector
 * command. */
MP_REGISTER_ROOT_POINTER(mp_obj_t msx_fdc_file);

static mp_obj_t *cart_file_slot(uint8_t slot) {
    return (slot == 0) ? &MP_STATE_VM(msx_cart_file0) : &MP_STATE_VM(msx_cart_file1);
}

static bool cart_fetch_from_pyfile(void *userdata, uint8_t slot,
                                     uint32_t byte_offset, uint8_t *dest) {
    (void)userdata;
    mp_obj_t file_obj = *cart_file_slot(slot);
    if (file_obj == MP_OBJ_NULL || file_obj == mp_const_none) return false;

    int errcode = 0;
    mp_off_t pos = mp_stream_seek(file_obj, (mp_off_t)byte_offset, MP_SEEK_SET, &errcode);
    if (errcode != 0 || pos < 0) return false;

    mp_uint_t n = mp_stream_read_exactly(file_obj, dest, MSX_CART_PAGE_SIZE, &errcode);
    return (errcode == 0 && n == MSX_CART_PAGE_SIZE);
}

/* CALL/RST hook table — see its definition further below (near
 * msx.reset()) for the full comment. Forward-declared here so
 * msx_py_init() can re-link it after msx_init() zeroes msx_state.cpu.
 * call_hook, the same way msx_set_cart_fetch_cb() is re-called below. */
static void call_hook_relink(void);

/* PWM audio state */
static uint8_t  audio_pwm_pin   = 0xFF;
static uint8_t  audio_pwm_slice = 0;
static bool     audio_pwm_ready = false;

/* Runtime volume: val = (sample * audio_volume) >> 12. audio_volume=256
 * reproduces the original "sample >> 4" behavior (max ~765/1023, 75% of
 * the PWM range) — adjustable via msx.set_audio_volume() without a
 * firmware rebuild, e.g. to tame passive-piezo-buzzer overdrive/crackle
 * at high amplitude. */
static uint16_t audio_volume = 256;

/* Runtime one-pole IIR low-pass on the raw PSG sample stream, applied
 * BEFORE the volume scale above: state += (sample - state) >> audio_lpf_shift.
 * shift=0 disables it (state tracks sample exactly every tick — identical
 * to the unfiltered original behavior). Higher shift = heavier smoothing
 * (lower cutoff): approx cutoff_hz = (MSX_AUDIO_RATE >> shift) / (2*pi).
 * This can't remove the ~234kHz PWM carrier itself (that's a hardware
 * reconstruction-filter problem — see doc discussion), but it does smooth
 * the actual audio waveform's sample-to-sample jumps, which reduces
 * audible harshness/"stair-stepping" from the 22050 Hz sample-and-hold
 * output — adjustable live via msx.set_audio_filter() without a rebuild. */
static uint8_t audio_lpf_shift = 0;
static int32_t audio_lpf_state = 0;

/* -----------------------------------------------------------------------
 * Audio ring buffer — lock-free single-producer (main) / single-consumer (ISR)
 * Size must be a power of 2 and at least 2× (MSX_AUDIO_RATE / MSX_FPS).
 * ----------------------------------------------------------------------- */
#define AUDIO_RING_SIZE 2048u   /* ~5.6 frames of margin at 22050 Hz, 60 fps */
#define AUDIO_RING_MASK (AUDIO_RING_SIZE - 1u)

static volatile int16_t audio_ring_buf[AUDIO_RING_SIZE];
static volatile uint32_t audio_ring_write = 0; /* written by main loop only */
static volatile uint32_t audio_ring_read  = 0; /* written by ISR only */

#if HAVE_PICO_SDK
/* 2026-09-30 REVERTED: briefly switched this to a raw hardware_alarm_*
 * self-rearming alarm (mirroring usb_host_core.c's
 * pio_usb_sof_alarm_handler()), on the theory that add_repeating_timer_us()/
 * alarm_pool shared the same self-deadlock-prone spinlock pool already
 * root-caused for USB's SOF handler. That theory was WRONG — checked
 * pico-sdk source directly: alarm_pool's own IRQ handler (pico_time/
 * time.c's alarm_pool_irq_handler(), see its own comment) uses ONLY its
 * own per-pool spin_lock for internal bookkeeping and never calls
 * hardware_alarm_set_target() from its hot path, so it was NEVER
 * contending with USB's alarm. The raw hardware_alarm_* API this was
 * changed to, however, DOES take a single shared PICO_SPINLOCK_ID_TIMER
 * spinlock on every hardware_alarm_set_target() call (timer.c:216-264) —
 * calling that every 45us (audio) alongside USB's own 1kHz use of the
 * exact same lock introduced NEW, real contention that didn't exist
 * before, and reproduced as real hardware becoming totally unresponsive
 * to the keyboard (worse than the original Win+F7-only freeze this was
 * meant to fix). Reverted to add_repeating_timer_us()/alarm_pool — the
 * Win+F7 hang's real cause is still open; see MenuCanvas.flush()'s
 * framebuf[ready_idx] race with disp_dvi.c's scanline_callback instead. */
#define AUDIO_PWM_MID 512
/* Samples clamped to the PWM range since boot (2026-11-11 diagnostic:
 * tells digital clipping apart from other distortion). */
static volatile uint32_t audio_clip_count = 0;
static repeating_timer_t audio_rep_timer;
static bool audio_timer_running = false;

/* ISR: fires at 22050 Hz, pops one sample from ring and updates PWM. */
static bool audio_timer_cb(repeating_timer_t *t) {
    (void)t;
    uint32_t r = audio_ring_read;
    uint32_t w = audio_ring_write;
    if (r != w) {
        int16_t sample = audio_ring_buf[r & AUDIO_RING_MASK];
        /* Fence: ensure sample is read before advancing read pointer */
        __sync_synchronize();
        audio_ring_read = r + 1u;
        /* PSG_calc() output is a sum of up to 3 channels, each 0..0xFF0
         * (never negative — see emu2149's mix_output), so max ~0x2FD0
         * (12240). Scale that directly to the 0..1023 (10-bit) PWM duty
         * range (>>4 caps at ~765, comfortably under 1023, no clamp
         * needed). The previous ">>8 + 128" on an 8-bit PWM only used
         * levels 128-175 (18% of the range, and only the upper half),
         * which produced a very quiet, distorted signal — this was the
         * main cause of PSG audio sounding like noise rather than clean
         * tones (along with the PWM carrier frequency bug fixed above). */
        int32_t filtered = sample;
        if (audio_lpf_shift > 0) {
            audio_lpf_state += (sample - audio_lpf_state) >> audio_lpf_shift;
            filtered = audio_lpf_state;
        }
        /* 2026-11-09: samples are now signed and centered on 0 (PSG with
         * its DC removed + the built-in SCC, see msx_core.c's
         * audio_generate_scanline()), so they ride on the PWM midpoint.
         * Same >>4 gain at audio_volume=256 as before: a full-scale PSG
         * swing still spans ~765 counts, now around 512 instead of from 0. */
        int32_t scaled = (filtered * (int32_t)audio_volume) >> 12;
        int32_t val = AUDIO_PWM_MID + scaled;
        if (val < 0)    { val = 0;    audio_clip_count++; }
        if (val > 1023) { val = 1023; audio_clip_count++; }
        pwm_set_gpio_level(audio_pwm_pin, (uint16_t)val);
    }
    /* Ring underrun: hold last PWM level (no pop) */
    return true;
}
#endif /* HAVE_PICO_SDK */

/* -----------------------------------------------------------------------
 * msx.init()
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_init(void) {
    /* Close any cart file object left open by a previous msx.init() call
     * (e.g. re-running the script without a hardware reset in between) —
     * mirrors msx_init()'s own destroy-before-memset fix for the C-heap
     * leak this project hit earlier with the same re-run scenario. */
    for (uint8_t slot = 0; slot < 2; slot++) {
        mp_obj_t *fp = cart_file_slot(slot);
        if (*fp != MP_OBJ_NULL && *fp != mp_const_none) {
            mp_stream_close(*fp);
        }
        *fp = mp_const_none;
    }
    /* Same close-before-memset for a previous msx.fdc_mount()'s file, if
     * any (mode=disk re-init-without-reboot case). */
    if (MP_STATE_VM(msx_fdc_file) != MP_OBJ_NULL && MP_STATE_VM(msx_fdc_file) != mp_const_none) {
        mp_stream_close(MP_STATE_VM(msx_fdc_file));
    }
    MP_STATE_VM(msx_fdc_file) = mp_const_none;

    msx_init(&msx_state);
    /* msx_init() zeroes the whole state including cart_fetch_cb and
     * cpu.call_hook, so both must be re-registered every time (harmless/
     * idempotent otherwise). */
    msx_set_cart_fetch_cb(&msx_state, cart_fetch_from_pyfile, NULL);
    call_hook_relink();
    msx_global_initialized = true;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_init_obj, msx_py_init);

/* -----------------------------------------------------------------------
 * msx.load_bios(data: bytes | bytearray) -> bool
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_load_bios(mp_obj_t data_obj) {
    mp_buffer_info_t buf;
    mp_get_buffer_raise(data_obj, &buf, MP_BUFFER_READ);
    bool ok = msx_load_bios(&msx_state, (const uint8_t *)buf.buf,
                             (uint32_t)buf.len);
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_load_bios_obj, msx_py_load_bios);

/* -----------------------------------------------------------------------
 * msx.get_bios_view() -> bytearray
 * Zero-copy view of the 32KB BIOS buffer (msx->bios) — always available,
 * whether or not a BIOS has been loaded yet. Pair with f.readinto() to
 * load the BIOS straight from a file without a separate ~32KB scratch
 * buffer, then msx.mark_bios_loaded(n) to validate/finalize. See
 * msx_mark_bios_loaded()'s comment in msx_core.c for why this exists.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_bios_view(void) {
    return mp_obj_new_bytearray_by_ref(MSX_BIOS_SIZE, msx_get_bios_ptr(&msx_state));
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_bios_view_obj, msx_py_get_bios_view);

/* -----------------------------------------------------------------------
 * msx.get_scratch_view() -> bytearray
 * Zero-copy view of a 4KB scratch buffer malloc()ed once from the C heap
 * on first call and kept for the rest of the session — backs
 * msx_menu.get_rom_load_buf() (Mega ROM mapper-detection prefix read and
 * flash-cache copy chunks). Real hardware, 2026-10-04: allocating that
 * buffer as a Python bytearray failed ("allocating 4096 bytes") at boot
 * and again at Mega ROM load, with 24-27KB nominally free on a
 * fragmented GC heap, while the C heap still had ~65KB free
 * (msx.c_heap_info()). Raises MemoryError if the C heap is exhausted.
 * ----------------------------------------------------------------------- */
#define MSX_SCRATCH_SIZE 4096
static uint8_t *msx_scratch_buf = NULL;

/* Shared by msx_py_get_scratch_view() below and msx_get_scratch_buf()
 * (src/msx/msx_core.h) — the single lazy-malloc'd 4KB buffer, however
 * it's reached. */
static uint8_t *msx_scratch_buf_ensure(void) {
    if (msx_scratch_buf == NULL) {
        msx_scratch_buf = malloc(MSX_SCRATCH_SIZE);
        if (msx_scratch_buf == NULL) {
            mp_raise_type(&mp_type_MemoryError);
        }
    }
    return msx_scratch_buf;
}

static mp_obj_t msx_py_get_scratch_view(void) {
    return mp_obj_new_bytearray_by_ref(MSX_SCRATCH_SIZE, msx_scratch_buf_ensure());
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_scratch_view_obj, msx_py_get_scratch_view);

/* C-level accessor to the same buffer, for src/modmsx_ui.c's (2026-10-16,
 * phase 3) C port of msx_menu.get_rom_load_buf() — same rationale as
 * msx_get_state() above: one more narrow accessor rather than exposing
 * msx_scratch_buf itself as extern. Size is fixed at MSX_SCRATCH_SIZE
 * (4096) either way, so no separate size getter is needed. */
uint8_t *msx_get_scratch_buf(void) {
    return msx_scratch_buf_ensure();
}

/* -----------------------------------------------------------------------
 * msx.mark_bios_loaded(size: int) -> bool
 * Call after writing the BIOS image directly into msx.get_bios_view()
 * (e.g. via f.readinto()) instead of msx.load_bios()'s own copy.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_mark_bios_loaded(mp_obj_t size_obj) {
    bool ok = msx_mark_bios_loaded(&msx_state, (uint32_t)mp_obj_get_int(size_obj));
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_mark_bios_loaded_obj, msx_py_mark_bios_loaded);

/* -----------------------------------------------------------------------
 * msx.load_cart(slot: int, data: bytes | bytearray, mapper: int = 0) -> bool
 * slot: 0 = cartridge slot 1, 1 = cartridge slot 2
 * mapper: 0=PLAIN/auto-detect, 1=ASCII8, 2=ASCII16, 3=KONAMI, 4=KONAMI_SCC
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_load_cart(size_t n_args, const mp_obj_t *args) {
    uint8_t slot   = (uint8_t)mp_obj_get_int(args[0]);
    mp_buffer_info_t buf;
    mp_get_buffer_raise(args[1], &buf, MP_BUFFER_READ);
    uint8_t mapper = (n_args >= 3) ? (uint8_t)mp_obj_get_int(args[2]) : MSX_MAPPER_PLAIN;
    bool ok = msx_load_cart(&msx_state, slot,
                             (const uint8_t *)buf.buf, (uint32_t)buf.len,
                             mapper);
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_load_cart_obj, 2, 3,
                                            msx_py_load_cart);

/* -----------------------------------------------------------------------
 * msx.cart_alloc(slot: int, size: int) -> bytearray | None
 * Two-phase, zero-copy alternative to msx.load_cart() — see
 * msx_cart_alloc()'s comment in msx_core.c. Mallocs msx->cart[slot] and
 * returns a zero-copy view of it (None on failure) so the caller can
 * f.readinto() the ROM straight into it without a separate scratch
 * buffer; pair with msx.cart_finalize().
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_cart_alloc(mp_obj_t slot_obj, mp_obj_t size_obj) {
    uint8_t slot = (uint8_t)mp_obj_get_int(slot_obj);
    uint32_t size = (uint32_t)mp_obj_get_int(size_obj);
    uint8_t *ptr = msx_cart_alloc(&msx_state, slot, size);
    if (!ptr) return mp_const_none;
    return mp_obj_new_bytearray_by_ref(size, ptr);
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_cart_alloc_obj, msx_py_cart_alloc);

/* -----------------------------------------------------------------------
 * msx.cart_finalize(slot: int, mapper: int = 0) -> bool
 * Call after writing the ROM into msx.cart_alloc()'s returned view —
 * does the mapper-detect/bank-init work msx.load_cart() normally does
 * right after its own copy.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_cart_finalize(size_t n_args, const mp_obj_t *args) {
    uint8_t slot   = (uint8_t)mp_obj_get_int(args[0]);
    uint8_t mapper = (n_args >= 2) ? (uint8_t)mp_obj_get_int(args[1]) : MSX_MAPPER_PLAIN;
    bool ok = msx_cart_finalize(&msx_state, slot, mapper);
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_cart_finalize_obj, 1, 2,
                                            msx_py_cart_finalize);

/* -----------------------------------------------------------------------
 * msx.load_cart_paged(slot: int, file_obj, size: int, mapper: int) -> bool
 *
 * Mega ROM support: load a large (>~64KB) bank-switched cartridge
 * without ever holding the whole ROM in RAM. file_obj must already be
 * open (e.g. open(path, 'rb')) and seekable; this module keeps its own
 * reference to it (rooted against the GC) and reads individual 8KB
 * pages from it on demand as the game bank-switches — only 32KB is ever
 * resident at once, regardless of the ROM's real size. Do not close
 * file_obj yourself; msx.eject_cart() closes it. mapper must be
 * explicit (ASCII8/ASCII16/KONAMI — see msx.detect_mapper()); PLAIN is
 * rejected since paging only makes sense for bank-switched carts.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_load_cart_paged(size_t n_args, const mp_obj_t *args) {
    uint8_t  slot   = (uint8_t)mp_obj_get_int(args[0]);
    mp_obj_t file_obj = args[1];
    uint32_t size   = (uint32_t)mp_obj_get_int(args[2]);
    uint8_t  mapper = (uint8_t)mp_obj_get_int(args[3]);
    (void)n_args;

    if (slot > 1) return mp_obj_new_bool(false);

    /* Store the file reference BEFORE calling msx_load_cart_paged():
     * its initial cache prefill (loading the 4 starting pages) happens
     * synchronously inside that call via the fetch callback, which reads
     * this same reference — setting it afterward left the prefill
     * fetching against no file (silently failing) and the cache holding
     * whatever stale/uninitialized heap bytes happened to be there. */
    *cart_file_slot(slot) = file_obj;

    bool ok = msx_load_cart_paged(&msx_state, slot, size, mapper);
    if (!ok) {
        *cart_file_slot(slot) = mp_const_none;
    }
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_load_cart_paged_obj, 4, 4,
                                            msx_py_load_cart_paged);

/* -----------------------------------------------------------------------
 * msx.detect_mapper(data: bytes | bytearray) -> int
 * Run the mapper-detection heuristic against a caller-supplied buffer
 * (e.g. just the first 64KB of a large ROM, read separately) — lets
 * Python choose the mapper for msx.load_cart_paged() without needing
 * the whole ROM in RAM.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_detect_mapper(mp_obj_t data_obj) {
    mp_buffer_info_t buf;
    mp_get_buffer_raise(data_obj, &buf, MP_BUFFER_READ);
    uint8_t mapper = msx_detect_mapper((const uint8_t *)buf.buf, (uint32_t)buf.len);
    return mp_obj_new_int(mapper);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_detect_mapper_obj, msx_py_detect_mapper);

/* -----------------------------------------------------------------------
 * msx.eject_cart(slot: int)
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_eject_cart(mp_obj_t slot_obj) {
    uint8_t slot = (uint8_t)mp_obj_get_int(slot_obj);
    msx_eject_cart(&msx_state, slot);
    if (slot <= 1) {
        mp_obj_t *fp = cart_file_slot(slot);
        if (*fp != MP_OBJ_NULL && *fp != mp_const_none) {
            mp_stream_close(*fp);
        }
        *fp = mp_const_none;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_eject_cart_obj, msx_py_eject_cart);

/* -----------------------------------------------------------------------
 * msx.is_cart_paged(slot: int) -> bool
 * True if the cart in `slot` is SD-backed/paged (Mega ROM) rather than
 * fully in-RAM. Bank-switch fetches for a paged cart read from SD mid-
 * frame, which conflicts with a concurrent display DMA transfer on the
 * shared SPI1 bus — callers should skip the pipelined
 * render-while-computing-next-frame loop ordering when this is true.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_is_cart_paged(mp_obj_t slot_obj) {
    uint8_t slot = (uint8_t)mp_obj_get_int(slot_obj);
    if (slot > 1) return mp_obj_new_bool(false);
    return mp_obj_new_bool(msx_state.cart_paged[slot]);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_is_cart_paged_obj, msx_py_is_cart_paged);

/* -----------------------------------------------------------------------
 * Virtual FDD (mode=disk, mp/msx_fdd.py) — WD179x-compatible FDC
 * register emulation (src/msx/wd179x.c/.h). Memory-mapped into cart
 * slot 1's page (see msx_core.c's msx_mem_read()/msx_mem_write()) —
 * a real Disk ROM's own low-level driver code talks to these registers
 * directly (confirmed by disassembling one: a BUSY-bit poll against
 * static ROM bytes, since this project previously had no FDC hardware
 * behind that address at all), so DSKIO/DSKCHG/GETDPB-level hooking
 * (this project's original approach) can't intercept it — only emulating
 * the actual chip can. See wd179x.h for the full design rationale.
 *
 * Same "keep a Python file object as a GC root pointer, do the actual
 * seek/read/write in C via mp_stream_*" pattern as cart_fetch_from_pyfile
 * above, just triggered by the FDC's Read/Write Sector commands instead
 * of a Mega ROM bank-switch.
 *
 * 2026-09-14: this fires synchronously from inside msx.run_frame() —
 * same timing as the CALL-hook-based DSKIO this replaced, and the exact
 * same SPI1-bus-contention hazard already well-documented elsewhere in
 * this project for any SD touch that lands right after display activity
 * (msx_wait_display()'s own comment in msx_core.c; msx_menu.py's
 * hdmi_suspend()/lcd_suspend()) — confirmed for real here too: a real-
 * hardware run hit `OSError [Errno 5]` from sdcard.py's readblocks() the
 * first time a Read Sector command actually reached this function.
 * msx_wait_display() only drains an in-flight DMA transfer; it does
 * nothing about the *settling time* a same-peripheral SPI mode switch
 * needs (HDMI's mode 3 -> SD's mode 0) even after that transfer has
 * fully finished — msx_wait_display()'s own comment calls the 20ms
 * Python-side sleep hdmi_suspend() adds for exactly this reason "nowhere
 * near enough" to skip. Applied unconditionally (not just when HDMI is
 * active) rather than trying to thread display-mode awareness down into
 * wd179x.c — matches how hdmi_suspend()/lcd_suspend() already run
 * unconditionally around every other SD-heavy operation in this project,
 * and a sector transfer is already far from a 60fps-sensitive path. */
static bool fdc_sector_io_from_pyfile(void *userdata, uint32_t lba_sector,
                                        bool is_write, uint8_t *buf) {
    (void)userdata;
    mp_obj_t file_obj = MP_STATE_VM(msx_fdc_file);
    if (file_obj == MP_OBJ_NULL || file_obj == mp_const_none) return false;

    msx_wait_display(&msx_state);
#if HAVE_PICO_SDK
    sleep_ms(20);
#endif

    int errcode = 0;
    mp_off_t byte_offset = (mp_off_t)lba_sector * (mp_off_t)MSX_FDC_SECTOR_SIZE;
    mp_off_t pos = mp_stream_seek(file_obj, byte_offset, MP_SEEK_SET, &errcode);
    if (errcode != 0 || pos < 0) return false;

    if (is_write) {
        mp_uint_t n = mp_stream_write_exactly(file_obj, buf, MSX_FDC_SECTOR_SIZE, &errcode);
        return (errcode == 0 && n == MSX_FDC_SECTOR_SIZE);
    } else {
        mp_uint_t n = mp_stream_read_exactly(file_obj, buf, MSX_FDC_SECTOR_SIZE, &errcode);
        return (errcode == 0 && n == MSX_FDC_SECTOR_SIZE);
    }
}

/* Unlike msx_set_cart_fetch_cb()/call_hook_relink() elsewhere in this
 * file, there's no "re-link after msx.init()" step needed here:
 * msx.init()'s full memset() also clears msx_state.fdc.enabled itself
 * (there's no separate, outside-msx_state record of "the FDC was
 * enabled with these params" the way call_hook_addrs[]/call_hook_fns[]
 * remember hook registrations independently of msx_state) — so after
 * msx.init(), the FDC is simply disabled again until msx.fdc_mount() is
 * called, exactly like the first boot. mp/msx_fdd.py's register()+
 * mount() re-run as part of any normal reboot (main.py's own top-level
 * flow), including the rare "re-run main.py without a hardware reset"
 * case call_hook_relink()'s own comment describes, so this needs no
 * special handling on the C side.
 *
 * msx.fdc_mount(file_obj, base_addr: int, sectors_per_track: int, num_sides: int)
 * Enables the FDC and points it at an already-open, seekable disk-image
 * file object (e.g. open(path, 'r+b')) — this module keeps its own
 * reference (rooted against the GC, same as load_cart_paged()'s
 * file_obj); do not close file_obj yourself, msx.fdc_unmount() does.
 * base_addr is where register +0 (Status/Command) is memory-mapped
 * within cart slot 1's page (registers +0..+4 follow); sectors_per_track/
 * num_sides come from the image's own boot-sector BPB (mp/msx_fdd.py
 * parses it) — pass 0 for either to fall back to the 9-sectors/2-sides
 * standard-floppy default.
 *
 * file_obj may be None — 2026-09-20 real-hardware finding: booting
 * mode=disk with no disk image selected used to skip this call entirely
 * (see mp/msx_fdd.py's mount()/main.py), leaving fdc.enabled false. A
 * real WD179x chip is still physically present and answers register
 * reads even with no diskette in the drive — only actual sector reads
 * fail — so a Disk ROM's own drive-presence check (the busy-wait loop
 * documented at length in wd179x.h) polling a *disabled* FDC instead
 * falls through to cart_page_ptr()'s static ROM byte at that offset,
 * reproducing the exact "busy-wait against a statically-dumped-as-0xFF
 * byte" bug this whole wd179x.c module was written to fix in the first
 * place — Disk BASIC never comes up. Passing None here still enables the
 * FDC (so drive-presence detection succeeds) but leaves io_cb NULL, so
 * any actual Read/Write Sector attempt correctly reports "not found"
 * (see wd179x.c's exec_command()) instead — the same real-hardware
 * behavior as a drive with no diskette inserted. */
static mp_obj_t msx_py_fdc_mount(size_t n_args, const mp_obj_t *args) {
    (void)n_args;
    mp_obj_t file_obj          = args[0];
    uint16_t base_addr         = (uint16_t)mp_obj_get_int(args[1]);
    uint8_t  sectors_per_track = (uint8_t)mp_obj_get_int(args[2]);
    uint8_t  num_sides         = (uint8_t)mp_obj_get_int(args[3]);
    bool     has_disk          = file_obj != mp_const_none;

    MP_STATE_VM(msx_fdc_file) = has_disk ? file_obj : mp_const_none;
    msx_fdc_enable(&msx_state.fdc, base_addr, sectors_per_track, num_sides);
    msx_rmap_update(&msx_state);
    msx_fdc_set_io_cb(&msx_state.fdc,
                       has_disk ? fdc_sector_io_from_pyfile : NULL, NULL);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_fdc_mount_obj, 4, 4, msx_py_fdc_mount);

/* -----------------------------------------------------------------------
 * msx.fdc_unmount()
 * Disables the FDC and closes/releases the mounted image file, if any.
 * Safe to call even if fdc_mount() was never called.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_fdc_unmount(void) {
    msx_fdc_disable(&msx_state.fdc);
    msx_rmap_update(&msx_state);
    mp_obj_t file_obj = MP_STATE_VM(msx_fdc_file);
    if (file_obj != MP_OBJ_NULL && file_obj != mp_const_none) {
        mp_stream_close(file_obj);
    }
    MP_STATE_VM(msx_fdc_file) = mp_const_none;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_fdc_unmount_obj, msx_py_fdc_unmount);

/* -----------------------------------------------------------------------
 * Subroutine hook table
 *
 * Lets Python register a callback that fires whenever the Z80 reaches a
 * specific address — e.g. to replace a piece of the MSX BIOS with a
 * native implementation, or to observe a routine before it runs. The
 * actual interception points live in z80.c (see z80.h's call_hook
 * comment for the four trigger sites: immediate-target CALL/RST, JP,
 * JR/DJNZ, and a generic per-instruction trap for everything else —
 * indirect jumps, RET landing there, fall-through, interrupt vectors,
 * or a CALL to a different real address that jumps there); this table +
 * dispatcher is the Python-facing half, deliberately kept entirely in
 * this MicroPython binding layer (msx_core.c itself has no notion of
 * hooks, same separation as the rest of this file's C-core/Python-
 * binding split).
 *
 * Same design and return-value contract as the call-hook mechanism this
 * project's sibling PB-1000 emulator has for its HD61700 CPU core:
 * the Python callable's return value controls intercept vs. passthrough
 * — omitting a return (None) or returning any other truthy value
 * intercepts (the real CALL/JP/JR/instruction is skipped, as if the
 * hooked "subroutine" already ran and returned); explicitly returning
 * False passes through (the callable runs first as a pre-check, then
 * the real code executes normally).
 * ----------------------------------------------------------------------- */
#define CALL_HOOK_MAX 16
static uint16_t call_hook_addrs[CALL_HOOK_MAX];
static mp_obj_t  call_hook_fns[CALL_HOOK_MAX];  /* static = scanned by conservative GC */
static bool      call_hook_enabled[CALL_HOOK_MAX];
static int       call_hook_count = 0;

static bool c_call_hook_dispatcher(void *userdata, uint16_t addr) {
    (void)userdata;
    for (int i = 0; i < call_hook_count; i++) {
        if (call_hook_addrs[i] == addr && call_hook_enabled[i]) {
            mp_obj_t result = mp_call_function_0(call_hook_fns[i]);
            /* None (bare `return`/no return) or any other truthy value
             * intercepts; an explicit `return False` passes through —
             * see this table's comment above. */
            return result == mp_const_none || mp_obj_is_true(result);
        }
    }
    return false;
}

/* Re-link msx_state.cpu.call_hook after anything that re-runs z80_init()
 * (msx_init()/msx_reset()) — that zeroes the field (and hook_bitmap)
 * along with the other callback pointers, same reason
 * msx_set_cart_fetch_cb() has to be re-called after msx_init() elsewhere
 * in this file. No-op if no hooks are registered. */
static void call_hook_relink(void) {
    if (call_hook_count > 0) {
        msx_state.cpu.call_hook = c_call_hook_dispatcher;
        for (int i = 0; i < call_hook_count; i++) {
            z80_hook_bitmap_set(&msx_state.cpu, call_hook_addrs[i], call_hook_enabled[i]);
        }
    }
}

/* -----------------------------------------------------------------------
 * msx.set_call_hook(address: int, callable)
 * Registers (or replaces) the hook for `address`. `callable` is invoked
 * with no arguments the moment execution reaches `address` — whether via
 * a CALL/RST, a JP, a JR/DJNZ, or any other way (see the table comment
 * above for the four trigger sites). Returning None or any other truthy
 * value intercepts: the real CALL/JP/JR/instruction is skipped, and the
 * callable is responsible for whatever the replaced subroutine should do
 * (e.g. via msx.get_ram_view(), msx.debug_peek(), msx.debug_set_cpu(),
 * etc.) — including simulating its return, since interception at the
 * generic per-instruction trap (point 4) pops a return address off the
 * stack for you, but interception at a CALL/JP/JR (points 1-3) leaves
 * the stack untouched (there was nothing to pop — the push/jump itself
 * never happened). Returning False passes through: the callable runs as
 * a pre-check, then the real CALL/JP/JR/instruction executes normally.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_call_hook(mp_obj_t addr_obj, mp_obj_t fn_obj) {
    uint16_t addr = (uint16_t)mp_obj_get_int(addr_obj);
    for (int i = 0; i < call_hook_count; i++) {
        if (call_hook_addrs[i] == addr) {
            call_hook_fns[i] = fn_obj;
            call_hook_enabled[i] = true;
            msx_state.cpu.call_hook = c_call_hook_dispatcher;
            z80_hook_bitmap_set(&msx_state.cpu, addr, true);
            return mp_const_none;
        }
    }
    if (call_hook_count >= CALL_HOOK_MAX) {
        mp_raise_ValueError(MP_ERROR_TEXT("too many call hooks"));
    }
    call_hook_addrs[call_hook_count]   = addr;
    call_hook_fns[call_hook_count]     = fn_obj;
    call_hook_enabled[call_hook_count] = true;
    call_hook_count++;
    msx_state.cpu.call_hook = c_call_hook_dispatcher;
    z80_hook_bitmap_set(&msx_state.cpu, addr, true);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_set_call_hook_obj, msx_py_set_call_hook);

/* -----------------------------------------------------------------------
 * msx.clear_call_hook(address: int)
 * Unregisters the hook for `address`, if any.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_clear_call_hook(mp_obj_t addr_obj) {
    uint16_t addr = (uint16_t)mp_obj_get_int(addr_obj);
    for (int i = 0; i < call_hook_count; i++) {
        if (call_hook_addrs[i] == addr) {
            call_hook_count--;
            call_hook_addrs[i]   = call_hook_addrs[call_hook_count];
            call_hook_fns[i]     = call_hook_fns[call_hook_count];
            call_hook_enabled[i] = call_hook_enabled[call_hook_count];
            call_hook_fns[call_hook_count] = MP_OBJ_NULL; /* release GC ref */
            z80_hook_bitmap_set(&msx_state.cpu, addr, false);
            break;
        }
    }
    if (call_hook_count == 0) {
        msx_state.cpu.call_hook = NULL;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_clear_call_hook_obj, msx_py_clear_call_hook);

/* -----------------------------------------------------------------------
 * msx.set_call_hook_enabled(address: int, enabled: bool)
 * Enables or disables a registered hook without unregistering it.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_call_hook_enabled(mp_obj_t addr_obj, mp_obj_t enabled_obj) {
    uint16_t addr = (uint16_t)mp_obj_get_int(addr_obj);
    bool enabled = mp_obj_is_true(enabled_obj);
    for (int i = 0; i < call_hook_count; i++) {
        if (call_hook_addrs[i] == addr) {
            call_hook_enabled[i] = enabled;
            z80_hook_bitmap_set(&msx_state.cpu, addr, enabled);
            break;
        }
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_set_call_hook_enabled_obj, msx_py_set_call_hook_enabled);

/* -----------------------------------------------------------------------
 * msx.reset()
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_reset(void) {
    msx_reset(&msx_state);
    call_hook_relink();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_reset_obj, msx_py_reset);

/* -----------------------------------------------------------------------
 * msx.run_frame() -> int
 * Executes one MSX frame (~59659 Z80 T-states), renders VDP to framebuf,
 * generates PSG audio samples, and pushes them to the audio ring buffer.
 * Returns: number of audio samples pushed this frame.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_run_frame(void) {
    uint32_t n = msx_run_frame(&msx_state);

#if HAVE_PICO_SDK
    /* Push audio samples into ring buffer (non-blocking, drop if full) */
    for (uint32_t i = 0; i < n; i++) {
        uint32_t w = audio_ring_write;
        /* Ring is full when (w - r) >= AUDIO_RING_SIZE */
        if ((w - audio_ring_read) < AUDIO_RING_SIZE) {
            audio_ring_buf[w & AUDIO_RING_MASK] = msx_state.audio_buf[i];
            __sync_synchronize();       /* ensure data visible before pointer */
            audio_ring_write = w + 1u;
        }
        /* If full, silently drop — prevents lag if display is slow */
    }
#endif

    return mp_obj_new_int((mp_int_t)n);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_run_frame_obj, msx_py_run_frame);

/* -----------------------------------------------------------------------
 * msx.boost_peri_clock()
 * Reconfigures clk_peri to track clk_sys (see msx_core.h for why). Call
 * once at startup, then re-create any machine.UART objects so their baud
 * divisor is recalculated against the new clk_peri.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_boost_peri_clock(void) {
    msx_boost_peri_clock();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_boost_peri_clock_obj, msx_py_boost_peri_clock);

/* -----------------------------------------------------------------------
 * msx.boost_dma_priority()
 * Gives DMA top priority on the bus fabric over the processors — fixes
 * display DMA slowdown caused by usb_host.init() (see msx_core.h).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_boost_dma_priority(void) {
    msx_boost_dma_priority();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_boost_dma_priority_obj, msx_py_boost_dma_priority);

/* -----------------------------------------------------------------------
 * msx.set_joystick(port, state)
 * port: 0=JOY1, 1=JOY2. state: active-low bitmask — bit0 Up, bit1 Down,
 * bit2 Left, bit3 Right, bit4 TriggerA, bit5 TriggerB (0=pressed).
 * Call once per frame from the Python GPIO poll.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_joystick(mp_obj_t port_obj, mp_obj_t state_obj) {
    uint8_t port  = (uint8_t)mp_obj_get_int(port_obj);
    uint8_t state = (uint8_t)mp_obj_get_int(state_obj);
    msx_set_joystick(&msx_state, port, state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_set_joystick_obj, msx_py_set_joystick);

/* -----------------------------------------------------------------------
 * msx.init_display_hardware(spi_id, baud, mosi, sck, cs, dc, rst, bl,
 *                            lcd_w=480, lcd_h=320, rotate_180=False)
 * Full ILI9341/ST7796 initialization from C. Call once at startup instead
 * of using a Python display driver. lcd_w/lcd_h select the panel: 480,320
 * for ST7796 (MSP4021) or 320,240 for ILI9341 (MSP2402) — both share the
 * same init sequence/wiring on this board, this is just the size used to
 * center the native 256x192 image. Defaults to the ST7796 size if omitted.
 * rotate_180: flip the panel 180° (MADCTL variant), for upside-down
 * mounting. Defaults to False.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_init_display_hardware(size_t n_args,
                                               const mp_obj_t *args) {
    uint8_t  spi_id  = (uint8_t)mp_obj_get_int(args[0]);
    uint32_t baud    = (uint32_t)mp_obj_get_int(args[1]);
    uint8_t  mosi    = (uint8_t)mp_obj_get_int(args[2]);
    uint8_t  sck     = (uint8_t)mp_obj_get_int(args[3]);
    uint8_t  cs      = (uint8_t)mp_obj_get_int(args[4]);
    uint8_t  dc      = (uint8_t)mp_obj_get_int(args[5]);
    uint8_t  rst     = (uint8_t)mp_obj_get_int(args[6]);
    uint8_t  bl      = (uint8_t)mp_obj_get_int(args[7]);
    uint16_t lcd_w   = (n_args >= 9)  ? (uint16_t)mp_obj_get_int(args[8]) : LCD_W;
    uint16_t lcd_h   = (n_args >= 10) ? (uint16_t)mp_obj_get_int(args[9]) : LCD_H;
    bool     rotate_180 = (n_args >= 11) ? mp_obj_is_true(args[10]) : false;
    msx_init_display_hardware(&msx_state,
                               spi_id, baud, mosi, sck, cs, dc, rst, bl,
                               lcd_w, lcd_h, rotate_180);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_init_display_hardware_obj,
                                            8, 11,
                                            msx_py_init_display_hardware);

/* -----------------------------------------------------------------------
 * msx.setup_display(spi_id: int, cs_pin: int, dc_pin: int)
 * Lightweight variant: SPI already initialized by Python display driver.
 * Just stores the hardware handles so render_to_display() can use them.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_setup_display(mp_obj_t spi_id_obj,
                                      mp_obj_t cs_pin_obj,
                                      mp_obj_t dc_pin_obj) {
#if HAVE_PICO_SDK
    uint8_t spi_id = (uint8_t)mp_obj_get_int(spi_id_obj);
    uint8_t cs_pin = (uint8_t)mp_obj_get_int(cs_pin_obj);
    uint8_t dc_pin = (uint8_t)mp_obj_get_int(dc_pin_obj);
    spi_inst_t *spi = (spi_id == 0) ? spi0 : spi1;
    msx_setup_display(&msx_state, spi, cs_pin, dc_pin);
    msx_state.spi_baudrate = 40000000u;  /* default */
#else
    (void)spi_id_obj; (void)cs_pin_obj; (void)dc_pin_obj;
#endif
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(msx_py_setup_display_obj,
                                   msx_py_setup_display);

/* -----------------------------------------------------------------------
 * msx.render_to_display()
 * Starts DMA transfer of framebuf → ST7796 (non-blocking).
 * Call msx.wait_display() before the next render or SD card access.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_render_to_display(void) {
    msx_render_to_display(&msx_state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_render_to_display_obj,
                                   msx_py_render_to_display);

/* -----------------------------------------------------------------------
 * msx.render_to_display_1to1()
 * Native 256x192, centered, no scaling — for A/B speed comparison.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_render_to_display_1to1(void) {
    msx_render_to_display_1to1(&msx_state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_render_to_display_1to1_obj,
                                   msx_py_render_to_display_1to1);

/* -----------------------------------------------------------------------
 * msx.get_board_type() -> str  ("pico2" or "pizero")
 * 2026-09-20, phase 2/3 of the RP2350-PiZero port (調査用/
 * RP2350-PiZero_HDMI出力適用調査.md §7). Compiled to a fixed return value
 * (MSX_BOARD_PIZERO is set per-target by micropython_msx.cmake, not
 * read at runtime) — mp/board_config.py probes for this function's very
 * existence with getattr(msx, "get_board_type", lambda: "pico2")(), so
 * older firmware without it still behaves as a plain Pico 2 build.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_board_type(void) {
#ifdef MSX_BOARD_PIZERO
    return MP_OBJ_NEW_QSTR(MP_QSTR_pizero);
#else
    return MP_OBJ_NEW_QSTR(MP_QSTR_pico2);
#endif
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_board_type_obj, msx_py_get_board_type);

#ifdef MSX_BOARD_PIZERO
/* -----------------------------------------------------------------------
 * msx.init_display_hardware_dvi()
 * Waveshare RP2350-PiZero only — brings up onboard DVI and launches core1
 * as a dedicated DVI driver. See src/msx/display/disp_dvi.c. Takes no
 * arguments (unlike init_display_hardware()): there is no pin choice —
 * the DVI connector's GPIO32-39 wiring is fixed by the board.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_init_display_hardware_dvi(void) {
    bool ok = msx_init_display_hardware_dvi(&msx_state);
    return ok ? mp_const_true : mp_const_false;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_init_display_hardware_dvi_obj,
                                   msx_py_init_display_hardware_dvi);

/* -----------------------------------------------------------------------
 * msx.render_to_display_dvi()
 * Waveshare RP2350-PiZero only — composes the just-completed frame into
 * the DVI driver's framebuffer. Synchronous (no wait_display() call
 * needed afterward — see msx_render_to_display_dvi()'s own comment).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_render_to_display_dvi(void) {
    msx_render_to_display_dvi(&msx_state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_render_to_display_dvi_obj,
                                   msx_py_render_to_display_dvi);

/* -----------------------------------------------------------------------
 * msx.dvi_debug()
 * Waveshare RP2350-PiZero only — real-hardware bring-up diagnostic aid,
 * see disp_dvi.c's msx_dvi_debug_info() comment. Returns
 * (heartbeat, late_scanline_ctr, core1 microseconds spent encoding rows,
 * cumulative); call twice with a delay between to see
 * whether core1's DMA IRQ is still advancing.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_dvi_debug(void) {
    uint32_t heartbeat, late_ctr, pump_us;
    msx_dvi_debug_info(&heartbeat, &late_ctr, &pump_us);
    mp_obj_t items[3] = {
        mp_obj_new_int_from_uint(heartbeat),
        mp_obj_new_int_from_uint(late_ctr),
        mp_obj_new_int_from_uint(pump_us),
    };
    return mp_obj_new_tuple(3, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_dvi_debug_obj, msx_py_dvi_debug);
#endif /* MSX_BOARD_PIZERO */

/* -----------------------------------------------------------------------
 * msx.c_heap_info() -> (uordblks, fordblks, arena, ceiling)
 * 2026-10-04 real-hardware diagnostic: MICROPY_C_HEAP_SIZE (bldfrm_msx.sh)
 * is a fixed-size linker-reserved region (memmap_mp_rp2350.ld:
 * __StackLimit = __bss_end__ + __micropy_c_heap_size__) that malloc()/
 * free() (msx_core.c's cart_cache, VDP/PSG buffers, etc.) draw from —
 * there is no existing runtime introspection for it (unlike the GC heap's
 * gc.mem_free()/gc.mem_alloc()). mallinfo() (newlib) reports the
 * allocator's own live bookkeeping for exactly this heap:
 *   uordblks — bytes currently allocated (in use)
 *   fordblks — bytes free WITHIN THE ARENA newlib has already sbrk()'d
 *              (i.e. actually available to satisfy the next malloc()
 *              without growing the arena further — the number that
 *              actually predicts "will the next malloc() fail", unlike
 *              a derived "ceiling - uordblks", which assumes the arena
 *              can always still grow all the way to the ceiling and
 *              turned out to overstate real availability on real
 *              hardware — see this comment's earlier revision, kept
 *              below via (c) for context)
 *   arena    — total bytes newlib has obtained from the system so far
 *              (may be less than the full ceiling if it hasn't needed
 *              to grow that far, OR if something prevented it from
 *              growing further — e.g. fragmentation elsewhere in RAM)
 *   ceiling  — the full configured C heap size (__StackLimit -
 *              __bss_end__, see below for why this isn't a C macro)
 *
 * The ceiling is NOT a C preprocessor macro — MICROPY_C_HEAP_SIZE is only
 * ever passed to the LINKER (`-Wl,--defsym=__micropy_c_heap_size__=...`,
 * ports/rp2/CMakeLists.txt), never as a `target_compile_definitions()`
 * reaching this file. An earlier version of this function assumed
 * otherwise (#ifndef MICROPY_C_HEAP_SIZE / #define ... 0 silently always
 * won), making every "free" reading 0 — real-hardware finding, caught
 * because 0 was suspiciously exact rather than just small. Reading
 * __StackLimit/__bss_end__ (both already defined by the same linker
 * script) directly instead gives the true configured size regardless of
 * how the build happened to pass the number in.
 * ----------------------------------------------------------------------- */
#if HAVE_PICO_SDK
extern char __bss_end__;
extern char __StackLimit;
#endif
static mp_obj_t msx_py_c_heap_info(void) {
    struct mallinfo mi = mallinfo();
#if HAVE_PICO_SDK
    uint32_t ceiling = (uint32_t)(&__StackLimit - &__bss_end__);
#else
    uint32_t ceiling = 0;
#endif
    mp_obj_t items[4] = {
        mp_obj_new_int_from_uint((uint32_t)mi.uordblks),
        mp_obj_new_int_from_uint((uint32_t)mi.fordblks),
        mp_obj_new_int_from_uint((uint32_t)mi.arena),
        mp_obj_new_int_from_uint(ceiling),
    };
    return mp_obj_new_tuple(4, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_c_heap_info_obj, msx_py_c_heap_info);

/* -----------------------------------------------------------------------
 * msx.test_malloc(n: int) -> bool
 * 2026-10-04 DIAGNOSTIC ONLY: attempts a single malloc(n)/free(n) against
 * the exact same C heap msx_core.c's cart_cache uses, under whatever
 * fragmentation state exists right now — bypasses msx_load_cart_paged()
 * entirely (no eject_cart()/cart state touched) to test malloc() itself
 * in isolation, since c_heap_info()'s fordblks/arena/ceiling numbers
 * looked like they should permit a 49152-byte allocation (arena has
 * ~12.7KB of room left to grow via sbrk() before the ceiling) yet the
 * real load_cart_paged() call still failed. Root cause (2026-11-20):
 * dlmalloc's heap extension asks sbrk() for the whole request without
 * counting the free top chunk — see cheap_malloc() in msx_core.c. This
 * raw malloc() deliberately has no trim/retry, so it still shows that.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_test_malloc(mp_obj_t n_obj) {
    size_t n = (size_t)mp_obj_get_int(n_obj);
    void *p = malloc(n);
    bool ok = (p != NULL);
    free(p);
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_test_malloc_obj, msx_py_test_malloc);

/* -----------------------------------------------------------------------
 * msx.build_info() -> str
 * 2026-09-30: __DATE__/__TIME__ expand to the actual compiler invocation
 * time of THIS translation unit, not any file's mtime — printed by
 * main.py at boot so a real-hardware log unambiguously shows whether the
 * .uf2 actually on the device is the one just rebuilt (this project has
 * been bitten more than once by testing against a stale firmware/mp file
 * without realizing it — see log/rp2350-pizero-bringup-2026-09-29.md §4).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_build_info(void) {
    return mp_obj_new_str(__DATE__ " " __TIME__, sizeof(__DATE__ " " __TIME__) - 1);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_build_info_obj, msx_py_build_info);

/* -----------------------------------------------------------------------
 * msx.wait_display()
 * Wait for the DMA display transfer to finish (blocking).
 * Must be called before SD card access or next render.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_wait_display(void) {
    msx_wait_display(&msx_state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_wait_display_obj, msx_py_wait_display);

/* -----------------------------------------------------------------------
 * msx.set_backlight(on) — LCD backlight on/off. No-op if the LCD was
 * never initialized. See msx_core.c's msx_set_backlight() comment.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_backlight(mp_obj_t on_obj) {
    msx_set_backlight(&msx_state, mp_obj_is_true(on_obj));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_set_backlight_obj, msx_py_set_backlight);

/* -----------------------------------------------------------------------
 * msx.hdmi_reset_init(reset_pin) / msx.hdmi_reset_pulse()
 * HDMI receiver hardware-reset line. See msx_core.c's msx_hdmi_reset_init()
 * comment and hdmi_bridge_receiver's notes/sender_reset_line.md.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_hdmi_reset_init(mp_obj_t reset_pin_obj) {
    msx_hdmi_reset_init((uint8_t)mp_obj_get_int(reset_pin_obj));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_hdmi_reset_init_obj, msx_py_hdmi_reset_init);

static mp_obj_t msx_py_hdmi_reset_pulse(void) {
    msx_hdmi_reset_pulse();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_hdmi_reset_pulse_obj, msx_py_hdmi_reset_pulse);

/* -----------------------------------------------------------------------
 * msx.init_hdmi_output(cs_pin, baudrate)
 * Configure the HDMI bridge output (hdmi_bridge/README.md). Call once at
 * startup, after msx.init_display_hardware(). Reuses the LCD/SD's SPI1
 * instance — cs_pin is a new, dedicated chip-select GPIO (GP28). Also
 * sends the current 16-color palette once (see msx.send_hdmi_palette()).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_init_hdmi_output(mp_obj_t cs_pin_obj, mp_obj_t baud_obj) {
    uint8_t  cs_pin = (uint8_t)mp_obj_get_int(cs_pin_obj);
    uint32_t baud   = (uint32_t)mp_obj_get_int(baud_obj);
    msx_init_hdmi_output(&msx_state, cs_pin, baud);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_init_hdmi_output_obj,
                                   msx_py_init_hdmi_output);

/* -----------------------------------------------------------------------
 * msx.send_hdmi_palette()
 * Send the current 16-color palette to the HDMI bridge (blocking). Already
 * called once by msx.init_hdmi_output(); exposed separately only in case
 * the palette ever needs to be resent manually. No-op unless
 * msx.init_hdmi_output() was called first.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_send_hdmi_palette(void) {
    msx_send_hdmi_palette(&msx_state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_send_hdmi_palette_obj,
                                   msx_py_send_hdmi_palette);

/* -----------------------------------------------------------------------
 * msx.render_to_hdmi()
 * Convert framebuf to 4-bit palette indices (2px/byte) and send it to the
 * HDMI bridge Pico 2 (blocking). Only call when the LCD/SD SPI1 bus is
 * idle (i.e. after msx.wait_display(), not concurrently with SD access).
 * No-op unless msx.init_hdmi_output() was called first. Only correct for
 * the game screen (guaranteed 16 palette colors) — menus should use
 * msx.render_to_hdmi_raw332() instead.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_render_to_hdmi(void) {
    msx_render_to_hdmi(&msx_state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_render_to_hdmi_obj,
                                   msx_py_render_to_hdmi);

/* -----------------------------------------------------------------------
 * msx.set_hdmi_scale(n)
 * Receiver-side integer upscale factor for HDMI bridge frames (game and
 * menu). Clamped to 1..4; the receiver steps it down to fit 640x480, so
 * 2 (512x384) is the effective maximum for MSX's 256x192. See
 * msx_set_hdmi_scale() in msx_core.h.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_hdmi_scale(mp_obj_t scale_obj) {
    mp_int_t scale = mp_obj_get_int(scale_obj);
    if (scale < 1) scale = 1;
    if (scale > HDMI_SCALE_MAX) scale = HDMI_SCALE_MAX;
    msx_set_hdmi_scale(&msx_state, (uint8_t)scale);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_set_hdmi_scale_obj,
                                   msx_py_set_hdmi_scale);

/* -----------------------------------------------------------------------
 * msx.render_to_hdmi_raw332()
 * Same as msx.render_to_hdmi(), but sends full RGB332 (no palette lookup).
 * Use for menu/UI screens, which use colors outside the MSX's 16-color
 * palette (msx.render_to_hdmi() would render those as black).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_render_to_hdmi_raw332(void) {
    msx_render_to_hdmi_raw332(&msx_state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_render_to_hdmi_raw332_obj,
                                   msx_py_render_to_hdmi_raw332);

/*
 * msx.clear_hdmi()
 * Sends one all-black frame to the HDMI receiver, independent of the
 * current framebuf. Call once right after msx.init_hdmi_output() to blank
 * whatever the receiver was previously displaying (e.g. left over from a
 * different emulator/session) before this emulator's own first real frame.
 */
static mp_obj_t msx_py_clear_hdmi(void) {
    msx_clear_hdmi(&msx_state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_clear_hdmi_obj,
                                   msx_py_clear_hdmi);

/* -----------------------------------------------------------------------
 * msx.get_framebuf() -> memoryview
 * Returns a read-only view of the internal RGB565 framebuffer (256×192×2 bytes).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_framebuf(void) {
    return mp_obj_new_bytearray_by_ref(
        MSX_SCREEN_W * MSX_SCREEN_H * sizeof(uint16_t),
        msx_state.framebuf[msx_state.framebuf_ready_idx]);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_framebuf_obj, msx_py_get_framebuf);

/* -----------------------------------------------------------------------
 * msx.get_framebuf_back() -> bytearray (by ref)
 * 2026-09-30: the NOT-currently-ready half of the double buffer — i.e.
 * the same side msx_run_frame() itself writes into (msx_core.c:903,
 * `framebuf[1 - framebuf_ready_idx]`) while the other half is being
 * displayed. get_framebuf() always returns the READY half, which is fine
 * for LCD/HDMI (menus there draw-then-immediately-push over SPI, with
 * gameplay paused — nothing else touches that buffer meanwhile). On
 * pizero/DVI there is no push: disp_dvi.c's scanline_callback (core1, IRQ-
 * driven) reads framebuf[framebuf_ready_idx] continuously in the
 * background regardless of what Python is doing, so a menu drawing
 * straight into get_framebuf()'s buffer races that live reader — root-
 * caused as the real-hardware Win+F7 freeze (this project's own past
 * DVI-plus-shared-resource self-deadlocks are exactly this class of bug).
 * Pair with msx.publish_framebuf() once a frame drawn here is complete —
 * see MenuCanvas.flush()/clear() in msx_menu.py.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_framebuf_back(void) {
    return mp_obj_new_bytearray_by_ref(
        MSX_SCREEN_W * MSX_SCREEN_H * sizeof(uint16_t),
        msx_state.framebuf[1 - msx_state.framebuf_ready_idx]);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_framebuf_back_obj, msx_py_get_framebuf_back);

/* -----------------------------------------------------------------------
 * msx.publish_framebuf()
 * Flips framebuf_ready_idx, the same "publish this frame" step
 * msx_run_frame() does for itself (msx_core.c:930) — makes the buffer
 * just drawn into via get_framebuf_back() the new ready/displayed side.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_publish_framebuf(void) {
    msx_state.framebuf_ready_idx = 1 - msx_state.framebuf_ready_idx;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_publish_framebuf_obj, msx_py_publish_framebuf);

/* -----------------------------------------------------------------------
 * msx.get_audio_buf(n: int) -> memoryview
 * Returns a view of the first n audio samples (int16_t) from this frame.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_audio_buf(mp_obj_t n_obj) {
    uint32_t n = (uint32_t)mp_obj_get_int(n_obj);
    if (n > MSX_AUDIO_BUF_SIZE) n = MSX_AUDIO_BUF_SIZE;
    return mp_obj_new_bytearray_by_ref(n * sizeof(int16_t),
                                        msx_state.audio_buf);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_get_audio_buf_obj, msx_py_get_audio_buf);

/* -----------------------------------------------------------------------
 * msx.set_key_matrix(row: int, col_mask: int)
 * Set one row of the MSX keyboard matrix.
 * col_mask is active-low: 0 = key pressed, 1 = key released (per bit).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_key_matrix(mp_obj_t row_obj, mp_obj_t mask_obj) {
    uint8_t row  = (uint8_t)mp_obj_get_int(row_obj);
    uint8_t mask = (uint8_t)mp_obj_get_int(mask_obj);
    msx_set_key_matrix(&msx_state, row, mask);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_set_key_matrix_obj,
                                   msx_py_set_key_matrix);

/* -----------------------------------------------------------------------
 * msx.clear_keys()
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_clear_keys(void) {
    msx_clear_keys(&msx_state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_clear_keys_obj, msx_py_clear_keys);

/* -----------------------------------------------------------------------
 * msx.setup_audio_pwm(pin: int) -> bool
 * Configure GPIO for 10-bit PWM audio and start the repeating timer that
 * feeds samples from the ring buffer at 22050 Hz.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_setup_audio_pwm(mp_obj_t pin_obj) {
#if HAVE_PICO_SDK
    uint8_t pin = (uint8_t)mp_obj_get_int(pin_obj);
    audio_pwm_pin   = pin;
    audio_pwm_slice = pwm_gpio_to_slice_num(pin);

    gpio_set_function(pin, GPIO_FUNC_PWM);

    /* 10-bit PWM: wrap = 1023, divider at its minimum (1.0) — the PWM
     * *carrier* must run far above the audio sample-update rate (22050 Hz,
     * governed separately by the repeating timer below) or its own
     * switching frequency is itself audible as a buzz/whine. This was
     * previously set to target ~22050 Hz for the carrier too, which is
     * exactly why PSG audio sounded like noise instead of clean tones.
     * At div16=16 (divider=1.0): carrier = sys_hz/1024, e.g. ~244 kHz at
     * 250 MHz or ~141 kHz at 144 MHz (clk_sys drops when USB host is
     * active) — both far above the audible range. */
    uint32_t div16 = 16u;  /* minimum divider = 1.0 -> fastest, quietest carrier */

    pwm_config cfg = pwm_get_default_config();
    pwm_config_set_clkdiv_int_frac(&cfg,
                                    (uint8_t)(div16 >> 4),
                                    (uint8_t)(div16 & 0x0F));
    pwm_config_set_wrap(&cfg, 1023);
    pwm_init(audio_pwm_slice, &cfg, true);
    pwm_set_gpio_level(pin, AUDIO_PWM_MID);  /* idle = midpoint of the signed sample scale */

    audio_pwm_ready = true;

    /* Start repeating timer at 22050 Hz (negative = restart after callback) */
    if (!audio_timer_running) {
        add_repeating_timer_us(-45, audio_timer_cb, NULL, &audio_rep_timer);
        audio_timer_running = true;
    }

    return mp_obj_new_bool(true);
#else
    (void)pin_obj;
    return mp_obj_new_bool(false);
#endif
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_setup_audio_pwm_obj,
                                   msx_py_setup_audio_pwm);

/* msx.set_fm(enable: bool, gain: int = 256) — built-in YM2413 (MSX-MUSIC)
 * on/off and level (256 = default, 0-1024). */
static mp_obj_t msx_py_set_fm(size_t n_args, const mp_obj_t *args) {
    mp_int_t gain = (n_args >= 2) ? mp_obj_get_int(args[1]) : 256;
    if (gain < 0) gain = 0;
    if (gain > 1024) gain = 1024;
    msx_set_fm(&msx_state, mp_obj_is_true(args[0]), (uint16_t)gain);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_set_fm_obj, 1, 2, msx_py_set_fm);

/* msx.get_fm() -> (enable: bool, gain: int), as set by set_fm(). */
static mp_obj_t msx_py_get_fm(void) {
    mp_obj_t t[2] = { mp_obj_new_bool(msx_state.fm_enabled),
                      MP_OBJ_NEW_SMALL_INT(msx_state.fm_gain) };
    return mp_obj_new_tuple(2, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_fm_obj, msx_py_get_fm);

/* msx.set_fm_id(enable: bool) — empty slot 2 answers "APRLOPLL" so
 * software detects MSX-MUSIC (default off: there is no FM-BIOS behind it;
 * msx.ini fm_rom= provides a real one instead). */
static mp_obj_t msx_py_set_fm_id(mp_obj_t en_obj) {
    msx_set_fm_id(&msx_state, mp_obj_is_true(en_obj));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_set_fm_id_obj, msx_py_set_fm_id);

/* msx.fm_sync() — wait for core1's YM2413 render of the last
 * frame to finish (core1 then idles in RAM). Call before anything that
 * may write flash from Python. */
static mp_obj_t msx_py_fm_sync(void) {
    msx_fm_sync();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_fm_sync_obj, msx_py_fm_sync);

/* msx.fm_stats() -> (wait_us, render_us, log_overflow), cumulative. */
static mp_obj_t msx_py_fm_stats(void) {
    uint32_t w, r;
    msx_fm_stats(&w, &r);
    mp_obj_t t[3] = { mp_obj_new_int_from_uint(w), mp_obj_new_int_from_uint(r),
                      mp_obj_new_int_from_uint(msx_fm_log_overflow()) };
    return mp_obj_new_tuple(3, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_fm_stats_obj, msx_py_fm_stats);

/* msx.set_psg_volume(gain: int) — PSG level, 256 = unchanged, 0 = mute. */
static mp_obj_t msx_py_set_psg_volume(mp_obj_t gain_obj) {
    mp_int_t gain = mp_obj_get_int(gain_obj);
    if (gain < 0) gain = 0;
    if (gain > 1024) gain = 1024;
    msx_set_psg_gain(&msx_state, (uint16_t)gain);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_set_psg_volume_obj, msx_py_set_psg_volume);

/* msx.get_audio_clip_count() -> int — samples clamped to the PWM range
 * since boot. */
static mp_obj_t msx_py_get_audio_clip_count(void) {
#if HAVE_PICO_SDK
    return mp_obj_new_int_from_uint(audio_clip_count);
#else
    return mp_obj_new_int(0);
#endif
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_audio_clip_count_obj, msx_py_get_audio_clip_count);

/* msx.set_scc_internal(enable: bool, gain: int = 256)
 * Built-in SCC synthesis on/off and its level vs PSG (256 = 1:1). */
static mp_obj_t msx_py_set_scc_internal(size_t n_args, const mp_obj_t *args) {
    mp_int_t gain = (n_args >= 2) ? mp_obj_get_int(args[1]) : 256;
    if (gain < 0) gain = 0;
    if (gain > 1024) gain = 1024;
    msx_set_scc_internal(&msx_state, mp_obj_is_true(args[0]), (uint16_t)gain);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_set_scc_internal_obj, 1, 2,
                                           msx_py_set_scc_internal);

/* -----------------------------------------------------------------------
 * msx.set_audio_volume(level: int)
 * level: 0-256+ (256 = original/default amplitude, ~75% PWM duty max;
 * lower values reduce amplitude — try e.g. 128 or 96 to tame a passive
 * piezo buzzer's mechanical overdrive/crackle on loud passages). Values
 * above 256 are allowed but will clip (hard-limited to the 10-bit PWM
 * range in the ISR). Takes effect immediately, no reinit needed.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_audio_volume(mp_obj_t level_obj) {
    mp_int_t level = mp_obj_get_int(level_obj);
    if (level < 0) level = 0;
    if (level > 0xFFFF) level = 0xFFFF;
    audio_volume = (uint16_t)level;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_set_audio_volume_obj,
                                   msx_py_set_audio_volume);

/* -----------------------------------------------------------------------
 * msx.set_audio_filter(shift: int)
 * shift: 0 disables the low-pass (default, original unfiltered sound).
 * 1-6 apply progressively heavier one-pole IIR smoothing on the raw PSG
 * sample stream (approx cutoff_hz = (22050 >> shift) / (2*pi) — e.g.
 * shift=2 -> ~877Hz, shift=1 -> ~1755Hz). Smooths sample-to-sample jumps
 * to reduce harshness/crackle on a passive piezo buzzer; trades away some
 * high-frequency clarity. Takes effect immediately, no reinit needed.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_audio_filter(mp_obj_t shift_obj) {
    mp_int_t shift = mp_obj_get_int(shift_obj);
    if (shift < 0) shift = 0;
    if (shift > 15) shift = 15;
    audio_lpf_shift = (uint8_t)shift;
    audio_lpf_state = 0;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_set_audio_filter_obj,
                                   msx_py_set_audio_filter);

/* -----------------------------------------------------------------------
 * msx.get_audio_volume() -> int / msx.get_audio_filter() -> int
 * Read back the current runtime audio settings (e.g. for a settings menu
 * to display current values before adjusting them).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_audio_volume(void) {
    return mp_obj_new_int(audio_volume);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_audio_volume_obj,
                                   msx_py_get_audio_volume);

static mp_obj_t msx_py_get_audio_filter(void) {
    return mp_obj_new_int(audio_lpf_shift);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_audio_filter_obj,
                                   msx_py_get_audio_filter);

/* -----------------------------------------------------------------------
 * msx.get_audio_ring_level() -> int
 * Returns: number of samples currently queued in the audio ring buffer.
 * Useful for monitoring lag / underrun from Python.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_audio_ring_level(void) {
    uint32_t level = audio_ring_write - audio_ring_read;
    return mp_obj_new_int((mp_int_t)level);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_audio_ring_level_obj,
                                   msx_py_get_audio_ring_level);

/* -----------------------------------------------------------------------
 * msx.get_cart_fetch_stats() -> (bankswitch_count, fetch_count)
 * Cumulative since boot — see msx_get_cart_fetch_stats()'s comment.
 * bankswitch_count: every bank-select register write for a paged
 * (megarom) cart. fetch_count: the subset that missed the 32KB resident
 * cache and paid a synchronous flash-file read, stalling that frame.
 * Sample the delta over a known interval (e.g. every N frames) to get a
 * fetches/sec figure comparable against the FPS drop on megarom titles.
 * Always (0, 0) for non-paged (plain ROM) carts.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_cart_fetch_stats(void) {
    uint32_t bankswitch_count, fetch_count;
    msx_get_cart_fetch_stats(&msx_state, &bankswitch_count, &fetch_count);
    mp_obj_t items[2] = {
        mp_obj_new_int_from_uint(bankswitch_count),
        mp_obj_new_int_from_uint(fetch_count),
    };
    return mp_obj_new_tuple(2, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_cart_fetch_stats_obj,
                                   msx_py_get_cart_fetch_stats);

/* -----------------------------------------------------------------------
 * msx.is_ready() -> bool
 * Returns True if init() and load_bios() have been called.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_is_ready(void) {
    return mp_obj_new_bool(msx_global_initialized && msx_state.bios_loaded);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_is_ready_obj, msx_py_is_ready);

/* -----------------------------------------------------------------------
 * msx.get_vdp_reg(reg: int) -> int
 * Read a TMS9918A register value (0–7) for debugging.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_vdp_reg(mp_obj_t reg_obj) {
    uint8_t reg = (uint8_t)mp_obj_get_int(reg_obj);
    if (!msx_state.vdp || reg >= TMS_NUM_REGISTERS) return mp_obj_new_int(0);
    return mp_obj_new_int(vrEmuTms9918RegValue(msx_state.vdp,
                                                (vrEmuTms9918Register)reg));
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_get_vdp_reg_obj, msx_py_get_vdp_reg);

/* -----------------------------------------------------------------------
 * msx.get_ram_view() -> bytearray
 * Zero-copy view of the live 64KB MSX RAM (msx_state.ram) — for
 * save-state, f.write() this directly; for load-state, f.readinto() this
 * directly. No allocation at all: this is memory the emulator already
 * has, whether or not save-state is ever used.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_ram_view(void) {
    return mp_obj_new_bytearray_by_ref(MSX_RAM_SIZE, msx_state.ram);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_ram_view_obj, msx_py_get_ram_view);

/* -----------------------------------------------------------------------
 * msx.get_vram_view() -> bytearray
 * Zero-copy view of the live 16KB VDP VRAM (pattern/name/color tables,
 * sprites) — same rationale as get_ram_view(). Save/restoring this too
 * (in addition to RAM + registers) means the screen is correct
 * immediately after loading a save-state instead of looking corrupted
 * until the game's own code next redraws it.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_vram_view(void) {
    uint8_t *vram = msx_get_vram_ptr(&msx_state);
    if (!vram) return mp_const_false;
    return mp_obj_new_bytearray_by_ref(MSX_VRAM_SIZE, vram);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_vram_view_obj, msx_py_get_vram_view);

/* -----------------------------------------------------------------------
 * msx.get_state_header() -> bytearray
 * Serializes everything BUT ram[] (CPU/VDP/mapper registers etc, 64
 * bytes total — see MSX_SAVE_HDR_SZ) into a small static buffer and
 * returns a zero-copy view of it. Pair with get_ram_view() for the full
 * save-state; splitting it this way means save/load never needs a large
 * (~64KB) contiguous allocation (see g_state_hdr_buf's comment for why
 * that reliably fails with MemoryError under normal use).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_state_header(void) {
    if (!msx_save_state_header(&msx_state, g_state_hdr_buf, sizeof(g_state_hdr_buf))) {
        return mp_const_false;
    }
    return mp_obj_new_bytearray_by_ref(sizeof(g_state_hdr_buf), g_state_hdr_buf);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_state_header_obj, msx_py_get_state_header);

/* -----------------------------------------------------------------------
 * msx.set_state_header(data: bytes | bytearray) -> bool
 * Applies a header previously returned by get_state_header() (CPU/VDP/
 * mapper registers). Call this, then f.readinto(msx.get_ram_view()), to
 * fully restore a save-state.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_state_header(mp_obj_t data_obj) {
    mp_buffer_info_t buf;
    mp_get_buffer_raise(data_obj, &buf, MP_BUFFER_READ);
    bool ok = msx_load_state_header(&msx_state, buf.buf, buf.len);
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_set_state_header_obj, msx_py_set_state_header);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_step(n) -> pc
 * Executes exactly n raw Z80 instructions (no VDP/audio/frame timing).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_step(mp_obj_t n_obj) {
    uint32_t n = (uint32_t)mp_obj_get_int(n_obj);
    uint16_t pc = msx_debug_step(&msx_state, n);
    return mp_obj_new_int(pc);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_debug_step_obj, msx_py_debug_step);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_cpu() ->
 *   (pc, sp, a, f, bc, de, hl, ix, iy, cyc, halted, iff1, int_mode)
 * The first 9 fields are exactly msx.debug_set_cpu()'s argument list, in
 * the same order — read, tweak what you need, write back.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_cpu(void) {
    msx_debug_cpu_t c;
    msx_debug_get_cpu(&msx_state, &c);
    mp_obj_t items[13] = {
        mp_obj_new_int(c.pc),
        mp_obj_new_int(c.sp),
        mp_obj_new_int(c.a),
        mp_obj_new_int(c.f),
        mp_obj_new_int(c.bc),
        mp_obj_new_int(c.de),
        mp_obj_new_int(c.hl),
        mp_obj_new_int(c.ix),
        mp_obj_new_int(c.iy),
        mp_obj_new_int(c.cyc),
        mp_obj_new_bool(c.halted),
        mp_obj_new_bool(c.iff1),
        mp_obj_new_int(c.int_mode),
    };
    return mp_obj_new_tuple(13, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_debug_cpu_obj, msx_py_debug_cpu);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_set_cpu(pc, sp, a, f, bc, de, hl, ix, iy)
 * Writes registers back into the live CPU. Meant to be called from
 * inside a msx.set_call_hook() callback (which otherwise has no way to
 * see or affect the registers of the CALL/RST it just replaced) to leave
 * behind whatever result the real subroutine would have — e.g. a return
 * value in HL, a status flag in F. cyc/halted/iff1/int_mode are not
 * settable here; see the interrupt-vector caveat in doc/extension_api.md.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_set_cpu(size_t n_args, const mp_obj_t *args) {
    (void)n_args; /* fixed at 9 via MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN below */
    msx_debug_set_cpu(&msx_state,
        (uint16_t)mp_obj_get_int(args[0]),  /* pc */
        (uint16_t)mp_obj_get_int(args[1]),  /* sp */
        (uint8_t) mp_obj_get_int(args[2]),  /* a  */
        (uint8_t) mp_obj_get_int(args[3]),  /* f  */
        (uint16_t)mp_obj_get_int(args[4]),  /* bc */
        (uint16_t)mp_obj_get_int(args[5]),  /* de */
        (uint16_t)mp_obj_get_int(args[6]),  /* hl */
        (uint16_t)mp_obj_get_int(args[7]),  /* ix */
        (uint16_t)mp_obj_get_int(args[8])); /* iy */
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_debug_set_cpu_obj, 9, 9,
                                            msx_py_debug_set_cpu);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_peek(addr) -> byte
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_peek(mp_obj_t addr_obj) {
    uint16_t addr = (uint16_t)mp_obj_get_int(addr_obj);
    return mp_obj_new_int(msx_debug_peek(&msx_state, addr));
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_debug_peek_obj, msx_py_debug_peek);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_poke(addr, value) — writes one byte through the
 * current slot mapping (same path as a Z80 write instruction). No-op if
 * the mapped-in slot at that page is ROM (cartridge/BIOS), same as real
 * hardware. Pairs with msx.debug_peek(); together they let a test script
 * plant a tiny machine-code snippet directly into MSX RAM.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_poke(mp_obj_t addr_obj, mp_obj_t value_obj) {
    uint16_t addr = (uint16_t)mp_obj_get_int(addr_obj);
    uint8_t value = (uint8_t)mp_obj_get_int(value_obj);
    msx_mem_write(&msx_state, addr, value);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_debug_poke_obj, msx_py_debug_poke);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_get_slot() -> int / msx.debug_set_slot(value: int)
 * Direct access to the PPI port A slot-select register (2 bits per 16KB
 * page, page 0 = bits 0-1 .. page 3 = bits 6-7; 3 = RAM in this emulator,
 * see MSX_RAM_SIZE's comment in msx_core.h). Right after msx.reset() this
 * is 0 (every page mapped to BIOS ROM, matching real MSX cold-boot
 * state) — BIOS itself maps RAM into page 3 during its own startup, but
 * a test script driving the CPU directly via msx.debug_set_cpu()/
 * msx.debug_step() without going through a real boot needs to do that
 * itself before RAM (via debug_poke/get_ram_view) is reachable as code.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_get_slot(void) {
    return mp_obj_new_int(msx_state.slot_select);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_debug_get_slot_obj, msx_py_debug_get_slot);

static mp_obj_t msx_py_debug_set_slot(mp_obj_t value_obj) {
    msx_state.slot_select = (uint8_t)mp_obj_get_int(value_obj);
    msx_rmap_update(&msx_state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_debug_set_slot_obj, msx_py_debug_set_slot);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_spi_baud() -> actual Hz achieved by the last render
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_spi_baud(void) {
    return mp_obj_new_int_from_uint(msx_debug_get_spi_baud(&msx_state));
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_debug_spi_baud_obj, msx_py_debug_spi_baud);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_clocks() -> (clk_sys_hz, clk_peri_hz)
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_clocks(void) {
    uint32_t sys_hz, peri_hz;
    msx_debug_get_clocks(&sys_hz, &peri_hz);
    mp_obj_t items[2] = {
        mp_obj_new_int_from_uint(sys_hz),
        mp_obj_new_int_from_uint(peri_hz),
    };
    return mp_obj_new_tuple(2, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_debug_clocks_obj, msx_py_debug_clocks);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_run_line(line, do_video, do_audio, do_int)
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_run_line(size_t n_args, const mp_obj_t *args) {
    uint32_t line     = (uint32_t)mp_obj_get_int(args[0]);
    bool do_video = mp_obj_is_true(args[1]);
    bool do_audio = mp_obj_is_true(args[2]);
    bool do_int   = mp_obj_is_true(args[3]);
    msx_debug_run_line(&msx_state, line, do_video, do_audio, do_int);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_debug_run_line_obj, 4, 4,
                                            msx_py_debug_run_line);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_psg() -> (quality, clk, rate, base_incr, realstep,
 *                             psgtime, psgstep, freq_limit, env_ptr,
 *                             env_pause, env_continue, env_face,
 *                             env_freq, env_count, freq0, count0)
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_psg(void) {
    msx_debug_psg_t p;
    msx_debug_get_psg(&msx_state, &p);
    mp_obj_t items[16] = {
        mp_obj_new_int(p.quality),
        mp_obj_new_int(p.clk),
        mp_obj_new_int(p.rate),
        mp_obj_new_int(p.base_incr),
        mp_obj_new_int(p.realstep),
        mp_obj_new_int(p.psgtime),
        mp_obj_new_int(p.psgstep),
        mp_obj_new_int(p.freq_limit),
        mp_obj_new_int(p.env_ptr),
        mp_obj_new_int(p.env_pause),
        mp_obj_new_int(p.env_continue),
        mp_obj_new_int(p.env_face),
        mp_obj_new_int(p.env_freq),
        mp_obj_new_int(p.env_count),
        mp_obj_new_int(p.freq0),
        mp_obj_new_int(p.count0),
    };
    return mp_obj_new_tuple(16, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_debug_psg_obj, msx_py_debug_psg);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_psg_calc(n) -> last sample
 * Calls PSG_calc() exactly n times; used to bisect audio-path hangs.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_psg_calc(mp_obj_t n_obj) {
    uint32_t n = (uint32_t)mp_obj_get_int(n_obj);
    int16_t last = msx_debug_psg_calc_n(&msx_state, n);
    return mp_obj_new_int(last);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_debug_psg_calc_obj, msx_py_debug_psg_calc);

/* -----------------------------------------------------------------------
 * Module table
 * ----------------------------------------------------------------------- */
static const mp_rom_map_elem_t msx_module_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__),               MP_ROM_QSTR(MP_QSTR_msx) },
    /* Lifecycle */
    { MP_ROM_QSTR(MP_QSTR_init),                   MP_ROM_PTR(&msx_py_init_obj) },
    { MP_ROM_QSTR(MP_QSTR_reset),                  MP_ROM_PTR(&msx_py_reset_obj) },
    { MP_ROM_QSTR(MP_QSTR_is_ready),               MP_ROM_PTR(&msx_py_is_ready_obj) },
    { MP_ROM_QSTR(MP_QSTR_build_info),             MP_ROM_PTR(&msx_py_build_info_obj) },
    /* CALL/RST hooks */
    { MP_ROM_QSTR(MP_QSTR_set_call_hook),          MP_ROM_PTR(&msx_py_set_call_hook_obj) },
    { MP_ROM_QSTR(MP_QSTR_clear_call_hook),        MP_ROM_PTR(&msx_py_clear_call_hook_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_call_hook_enabled),  MP_ROM_PTR(&msx_py_set_call_hook_enabled_obj) },
    /* ROM management */
    { MP_ROM_QSTR(MP_QSTR_load_bios),              MP_ROM_PTR(&msx_py_load_bios_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_bios_view),          MP_ROM_PTR(&msx_py_get_bios_view_obj) },
    { MP_ROM_QSTR(MP_QSTR_mark_bios_loaded),       MP_ROM_PTR(&msx_py_mark_bios_loaded_obj) },
    { MP_ROM_QSTR(MP_QSTR_load_cart),              MP_ROM_PTR(&msx_py_load_cart_obj) },
    { MP_ROM_QSTR(MP_QSTR_cart_alloc),             MP_ROM_PTR(&msx_py_cart_alloc_obj) },
    { MP_ROM_QSTR(MP_QSTR_cart_finalize),          MP_ROM_PTR(&msx_py_cart_finalize_obj) },
    { MP_ROM_QSTR(MP_QSTR_load_cart_paged),        MP_ROM_PTR(&msx_py_load_cart_paged_obj) },
    { MP_ROM_QSTR(MP_QSTR_detect_mapper),          MP_ROM_PTR(&msx_py_detect_mapper_obj) },
    { MP_ROM_QSTR(MP_QSTR_eject_cart),             MP_ROM_PTR(&msx_py_eject_cart_obj) },
    { MP_ROM_QSTR(MP_QSTR_is_cart_paged),          MP_ROM_PTR(&msx_py_is_cart_paged_obj) },
    /* Virtual FDD (mode=disk) */
    { MP_ROM_QSTR(MP_QSTR_fdc_mount),              MP_ROM_PTR(&msx_py_fdc_mount_obj) },
    { MP_ROM_QSTR(MP_QSTR_fdc_unmount),            MP_ROM_PTR(&msx_py_fdc_unmount_obj) },
    /* Emulation */
    { MP_ROM_QSTR(MP_QSTR_run_frame),              MP_ROM_PTR(&msx_py_run_frame_obj) },
    { MP_ROM_QSTR(MP_QSTR_boost_peri_clock),       MP_ROM_PTR(&msx_py_boost_peri_clock_obj) },
    { MP_ROM_QSTR(MP_QSTR_boost_dma_priority),     MP_ROM_PTR(&msx_py_boost_dma_priority_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_joystick),           MP_ROM_PTR(&msx_py_set_joystick_obj) },
    /* Display — full init (C manages SPI + RST + BL) */
    { MP_ROM_QSTR(MP_QSTR_init_display_hardware),  MP_ROM_PTR(&msx_py_init_display_hardware_obj) },
    /* Display — lightweight (Python already initialized SPI) */
    { MP_ROM_QSTR(MP_QSTR_setup_display),          MP_ROM_PTR(&msx_py_setup_display_obj) },
    { MP_ROM_QSTR(MP_QSTR_render_to_display),      MP_ROM_PTR(&msx_py_render_to_display_obj) },
    { MP_ROM_QSTR(MP_QSTR_render_to_display_1to1), MP_ROM_PTR(&msx_py_render_to_display_1to1_obj) },
    { MP_ROM_QSTR(MP_QSTR_wait_display),           MP_ROM_PTR(&msx_py_wait_display_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_board_type),         MP_ROM_PTR(&msx_py_get_board_type_obj) },
#ifdef MSX_BOARD_PIZERO
    /* Display — onboard DVI (Waveshare RP2350-PiZero only) */
    { MP_ROM_QSTR(MP_QSTR_init_display_hardware_dvi), MP_ROM_PTR(&msx_py_init_display_hardware_dvi_obj) },
    { MP_ROM_QSTR(MP_QSTR_render_to_display_dvi),      MP_ROM_PTR(&msx_py_render_to_display_dvi_obj) },
    { MP_ROM_QSTR(MP_QSTR_dvi_debug),                  MP_ROM_PTR(&msx_py_dvi_debug_obj) },
#endif
    { MP_ROM_QSTR(MP_QSTR_c_heap_info),            MP_ROM_PTR(&msx_py_c_heap_info_obj) },
    { MP_ROM_QSTR(MP_QSTR_test_malloc),            MP_ROM_PTR(&msx_py_test_malloc_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_backlight),          MP_ROM_PTR(&msx_py_set_backlight_obj) },
    { MP_ROM_QSTR(MP_QSTR_hdmi_reset_init),        MP_ROM_PTR(&msx_py_hdmi_reset_init_obj) },
    { MP_ROM_QSTR(MP_QSTR_hdmi_reset_pulse),       MP_ROM_PTR(&msx_py_hdmi_reset_pulse_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_framebuf),           MP_ROM_PTR(&msx_py_get_framebuf_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_framebuf_back),      MP_ROM_PTR(&msx_py_get_framebuf_back_obj) },
    { MP_ROM_QSTR(MP_QSTR_publish_framebuf),       MP_ROM_PTR(&msx_py_publish_framebuf_obj) },
    /* Display — HDMI bridge (hdmi_bridge/README.md), opt-in via config.txt */
    { MP_ROM_QSTR(MP_QSTR_init_hdmi_output),       MP_ROM_PTR(&msx_py_init_hdmi_output_obj) },
    { MP_ROM_QSTR(MP_QSTR_send_hdmi_palette),      MP_ROM_PTR(&msx_py_send_hdmi_palette_obj) },
    { MP_ROM_QSTR(MP_QSTR_render_to_hdmi),         MP_ROM_PTR(&msx_py_render_to_hdmi_obj) },
    { MP_ROM_QSTR(MP_QSTR_render_to_hdmi_raw332),  MP_ROM_PTR(&msx_py_render_to_hdmi_raw332_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_hdmi_scale),         MP_ROM_PTR(&msx_py_set_hdmi_scale_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_scratch_view),       MP_ROM_PTR(&msx_py_get_scratch_view_obj) },
    { MP_ROM_QSTR(MP_QSTR_clear_hdmi),             MP_ROM_PTR(&msx_py_clear_hdmi_obj) },
    /* Keyboard */
    { MP_ROM_QSTR(MP_QSTR_set_key_matrix),         MP_ROM_PTR(&msx_py_set_key_matrix_obj) },
    { MP_ROM_QSTR(MP_QSTR_clear_keys),             MP_ROM_PTR(&msx_py_clear_keys_obj) },
    /* Audio — ring buffer + timer (no Python involvement needed) */
    { MP_ROM_QSTR(MP_QSTR_setup_audio_pwm),        MP_ROM_PTR(&msx_py_setup_audio_pwm_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_audio_volume),       MP_ROM_PTR(&msx_py_set_audio_volume_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_scc_internal),       MP_ROM_PTR(&msx_py_set_scc_internal_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_psg_volume),         MP_ROM_PTR(&msx_py_set_psg_volume_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_fm),                 MP_ROM_PTR(&msx_py_set_fm_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_fm),                 MP_ROM_PTR(&msx_py_get_fm_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_fm_id),              MP_ROM_PTR(&msx_py_set_fm_id_obj) },
    { MP_ROM_QSTR(MP_QSTR_fm_sync),                MP_ROM_PTR(&msx_py_fm_sync_obj) },
    { MP_ROM_QSTR(MP_QSTR_fm_stats),               MP_ROM_PTR(&msx_py_fm_stats_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_audio_clip_count),   MP_ROM_PTR(&msx_py_get_audio_clip_count_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_audio_filter),       MP_ROM_PTR(&msx_py_set_audio_filter_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_audio_volume),       MP_ROM_PTR(&msx_py_get_audio_volume_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_audio_filter),       MP_ROM_PTR(&msx_py_get_audio_filter_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_audio_ring_level),   MP_ROM_PTR(&msx_py_get_audio_ring_level_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_cart_fetch_stats),   MP_ROM_PTR(&msx_py_get_cart_fetch_stats_obj) },
    /* State save / load */
    { MP_ROM_QSTR(MP_QSTR_get_ram_view),           MP_ROM_PTR(&msx_py_get_ram_view_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_vram_view),          MP_ROM_PTR(&msx_py_get_vram_view_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_state_header),       MP_ROM_PTR(&msx_py_get_state_header_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_state_header),       MP_ROM_PTR(&msx_py_set_state_header_obj) },
    /* Debug */
    { MP_ROM_QSTR(MP_QSTR_get_audio_buf),          MP_ROM_PTR(&msx_py_get_audio_buf_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_vdp_reg),            MP_ROM_PTR(&msx_py_get_vdp_reg_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_step),             MP_ROM_PTR(&msx_py_debug_step_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_cpu),              MP_ROM_PTR(&msx_py_debug_cpu_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_set_cpu),          MP_ROM_PTR(&msx_py_debug_set_cpu_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_peek),             MP_ROM_PTR(&msx_py_debug_peek_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_poke),             MP_ROM_PTR(&msx_py_debug_poke_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_get_slot),         MP_ROM_PTR(&msx_py_debug_get_slot_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_set_slot),         MP_ROM_PTR(&msx_py_debug_set_slot_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_run_line),         MP_ROM_PTR(&msx_py_debug_run_line_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_spi_baud),         MP_ROM_PTR(&msx_py_debug_spi_baud_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_clocks),           MP_ROM_PTR(&msx_py_debug_clocks_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_psg),              MP_ROM_PTR(&msx_py_debug_psg_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_psg_calc),         MP_ROM_PTR(&msx_py_debug_psg_calc_obj) },
    /* Constants */
    { MP_ROM_QSTR(MP_QSTR_MAPPER_PLAIN),           MP_ROM_INT(MSX_MAPPER_PLAIN) },
    { MP_ROM_QSTR(MP_QSTR_MAPPER_ASCII8),          MP_ROM_INT(MSX_MAPPER_ASCII8) },
    { MP_ROM_QSTR(MP_QSTR_MAPPER_ASCII16),         MP_ROM_INT(MSX_MAPPER_ASCII16) },
    { MP_ROM_QSTR(MP_QSTR_MAPPER_KONAMI),          MP_ROM_INT(MSX_MAPPER_KONAMI) },
    { MP_ROM_QSTR(MP_QSTR_MAPPER_KONAMI_SCC),      MP_ROM_INT(MSX_MAPPER_KONAMI_SCC) },
    { MP_ROM_QSTR(MP_QSTR_MAPPER_RTYPE),           MP_ROM_INT(MSX_MAPPER_RTYPE) },
    { MP_ROM_QSTR(MP_QSTR_MAPPER_FMPAC),           MP_ROM_INT(MSX_MAPPER_FMPAC) },
    { MP_ROM_QSTR(MP_QSTR_SCREEN_W),               MP_ROM_INT(MSX_SCREEN_W) },
    { MP_ROM_QSTR(MP_QSTR_SCREEN_H),               MP_ROM_INT(MSX_SCREEN_H) },
    { MP_ROM_QSTR(MP_QSTR_KEY_ROWS),               MP_ROM_INT(MSX_KEY_ROWS) },
    { MP_ROM_QSTR(MP_QSTR_AUDIO_RATE),             MP_ROM_INT(MSX_AUDIO_RATE) },
    { MP_ROM_QSTR(MP_QSTR_RAM_SIZE),               MP_ROM_INT(MSX_RAM_SIZE) },
    { MP_ROM_QSTR(MP_QSTR_VRAM_SIZE),              MP_ROM_INT(MSX_VRAM_SIZE) },
};
static MP_DEFINE_CONST_DICT(msx_module_globals, msx_module_globals_table);

const mp_obj_module_t msx_user_cmodule = {
    .base    = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&msx_module_globals,
};

MP_REGISTER_MODULE(MP_QSTR_msx, msx_user_cmodule);
