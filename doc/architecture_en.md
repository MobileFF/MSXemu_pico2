# MSX1 Emulator Architecture

## Purpose

This document lays out the overall structure of the MSX1 emulator running on a Raspberry Pi Pico 2 (RP2350) + MicroPython, clarifying each module's responsibilities and dependencies.

## Design Principles

- **Performance-critical parts** (CPU/VDP/PSG emulation, memory management, display DMA) are implemented **in C**, exposed to MicroPython as the `msx` C user module.
- **Boot flow, configuration, UI, and input handling** are implemented **in Python (MicroPython)**, taking advantage of fast iteration and easy file handling (SD card, config.txt, etc.).
- The C side represents "the MSX system itself" and is written to be host-agnostic (real Pico 2 hardware vs. a native dev build), isolating Pico-SDK-specific code behind `#ifdef __arm__`. This lets the core logic be built and verified with native gcc without needing real hardware.

---

## Layers

```text
┌─────────────────────────────────────────────┐
│  mp/main.py   boot flow, main loop        │
│  mp/msx_menu.py   thin lazy-import wrapper around         │
│                    select_rom/show_emulator_menu           │
│  mp/msx_keymap.py USB HID -> MSX key-matrix mapping      │
└───────────────────┬───────────────────────────┘
                     │ import msx / msx_ui  (C user modules)
┌───────────────────▼───────────────────────────┐
│  src/msx/modmsx.c     MicroPython <-> C bridge layer          │
│    - holds the global msx_state_t instance                    │
│    - converts between Python objects and C structs            │
│    - Pico-SDK-dependent bits: PWM audio, file I/O (Mega ROM fetch) │
│  src/modmsx_ui.c      the UI layer, in C (msx_ui)              │
│    - MenuCanvas drawing / key input / save-state I/O /        │
│      config I/O / cart-loading control flow, all ported here  │
│    - reaches modmsx.c's msx_state_t directly via               │
│      msx_get_state()/msx_get_scratch_buf() (see below)        │
└───────────────────┬───────────────────────────┘
                     │
┌───────────────────▼───────────────────────────┐
│  src/msx/msx_core.c/h   the MSX system itself (pure C99)      │
│    - slot/memory management, I/O ports                        │
│    - the frame loop (run_frame)                                │
│    - save state                                                │
│    - LCD init and DMA transfer                                 │
├─────────────────────────────────────────────┤
│  src/msx/z80/          Z80 CPU core (superzazu/z80)            │
│  src/msx/tms9918/      VDP core (vrEmuTms9918)                 │
│  src/msx/emu2149/      PSG core (emu2149)                      │
│  src/msx/emu2413/      FM core (emu2413)                       │
└─────────────────────────────────────────────┘
```

---

## C Core (`src/msx/msx_core.c` / `.h`)

### Emulated Hardware

| Component | Implementation | Notes |
| :--- | :--- | :--- |
| CPU | Z80 @ 3.579545MHz | Uses [superzazu/z80](https://github.com/superzazu/z80) (MIT) |
| VDP | TMS9918A | Uses [vrEmuTms9918](https://github.com/visrealm/vrEmuTms9918) (MIT). Renders 256×192, 16-color palette |
| PSG | AY-3-8910 equivalent | Uses [emu2149](https://github.com/digital-sound-antiques/emu2149) (MIT). Clocked at half the Z80 clock (1.789772MHz), matching real MSX hardware |
| FM | YM2413 (MSX-MUSIC) | Uses [emu2413](https://github.com/digital-sound-antiques/emu2413) (MIT). On Pico 2 it renders on core1 (core0 logs register writes; mixed one frame later). The per-sample path and its tables live in RAM (to avoid fighting over the XIP cache) |
| PPI | Simplified i8255 | Slot select, keyboard matrix readback |
| Memory | 4 slots × 4 pages (16KB each) | Slot 0 = BIOS, 1/2 = cartridge, 3 = RAM |

### Memory Management and Cartridge Mappers

`msx_state_t` (`msx_core.h`) is the single struct holding all emulation state. Cartridges can be loaded two ways:

1. **Full in-RAM load** (`msx_load_cart()`) — the whole ROM is `malloc()`'d and copied into the heap. For non-bank-switched cartridges up to 32KB.
2. **Paged mode** (`msx_load_cart_paged()`) — for large bank-switched cartridges (a.k.a. Mega ROM, 128KB-1MB). The whole ROM is never loaded into RAM; only **the 4 currently bank-switched-in 8KB windows (a fixed 32KB)** are cached. A bank-switch write triggers a fetch of the needed 8KB page via a caller-registered callback (`msx_cart_fetch_fn`). The C core itself is agnostic to where the data actually comes from (SD card, onboard flash, etc.).

3. **XIP mode** (`msx_load_cart_xip()`, since 2026-11-10; PiZero since 2026-12-27) — the whole Mega ROM sits in the free flash between the end of the firmware image and the filesystem (~0.5MB, ~1.5MB on PiZero; `src/msx/cart_xip.c` computes it at run time from `__flash_binary_end` and `MICROPY_HW_FLASH_STORAGE_BASE`, no build setting changed) and is read directly through XIP. Each window has a read pointer (`cart_win[]`), so a bank switch is just a pointer update (no fetch, no RAM cache). A 4KB header (path, size, firmware end at write time) lets a matching ROM skip rewriting. ROMs that don't fit use mode 2 (PiZero refuses them: it has too little RAM for the page cache).

Supported mappers: `MSX_MAPPER_PLAIN` (no banking), `MSX_MAPPER_ASCII8`, `MSX_MAPPER_ASCII16`, `MSX_MAPPER_KONAMI`, `MSX_MAPPER_KONAMI_SCC` (selectors at 0x5000/0x7000/0x9000/0xB000; SCC at 0x9800- while the 0x9000 bank's low 6 bits are 0x3F), `MSX_MAPPER_RTYPE`, `MSX_MAPPER_FMPAC` (detected from `"PAC2OPLL"` at 0x18). The Z80 reads plain ROM/RAM through a per-8KB direct-read map (`msx_rmap_update()`, see `memory_map_en.md`). A simple heuristic (`detect_mapper()`) scans the ROM for known bank-select write patterns to auto-detect the mapper.

See `memory_map_en.md` for the full address map.

### Frame Loop

`msx_run_frame()` runs one full frame's worth (59659 T-states, 60fps) of Z80 execution, VDP scanline rendering, and PSG sample generation in one call. The framebuffer is double-buffered (`framebuf[2]`), so a display DMA transfer can run concurrently with the next frame's emulation (see the pipelining discussion below).

### Display Output

`msx_render_to_display_1to1()` DMA-transfers MSX's native 256×192 resolution centered on the panel, unscaled — this is the production render path. A 1.5x-scaled path (`msx_render_to_display()`) still exists in the code but is currently unused, since the extra transfer volume roughly doubled frame time and made gameplay feel like slow motion.

---

## MicroPython Bridge Layer (`src/msx/modmsx.c`)

Exposes `msx_core.c`'s functionality to Python as a C user module named `msx`. Its main responsibilities:

- Holding the single global `static msx_state_t msx_state` instance (one MSX system per Pico)
- Marshalling between Python `bytes`/`bytearray`/file objects and C-side buffers (zero-copy is the default policy — see below)
- PWM audio output (`hardware/pwm.h`; audio samples (PSG + built-in SCC + FM) generated per-frame into a ring buffer are consumed by a ~22222Hz (45µs) timer interrupt that updates the PWM duty cycle)
- The Mega ROM paging fetch callback (`cart_fetch_from_pyfile()`) — a Python-opened file object is held as a MicroPython GC root pointer (`MP_REGISTER_ROOT_POINTER`) and read directly via `mp_stream_seek()`/`mp_stream_read_exactly()`
- A set of debug APIs (`debug_step`/`debug_cpu`/`debug_peek`/`debug_psg`, etc.)

See `extension_api_en.md` for the complete function list.

### The `msx_ui` Module (`src/modmsx_ui.c`)

Unlike the other menu-related modules (`msx_rom_browser.py`/`msx_runtime_menu.py`, etc.), `mp/msx_menu.py` is imported eagerly by `main.py` on every single boot, so its compile cost was always paid up front. That turned out to be the main driver of a chronic GC-heap squeeze (see `doc/memory_usage.md` §8), so between 2026-10-16 and 2026-10-17 most of `msx_menu.py`'s implementation was ported, in three phases, into a separate C user module, `msx_ui` (`src/modmsx_ui.c`). `msx_menu.py` itself shrank from 929 to 165 lines, with zero change to how any caller (`main.py`, `msx_rom_browser.py`, etc.) invokes it.

- **Phase 1**: the `MenuCanvas` drawing core (bypasses `framebuf`, reusing `msx_core.c`'s own RGB565 byte-swap logic directly), color/HID constants, display-suspend state, USB keyboard polling, message display
- **Phase 2**: save-state I/O (`save_state_to`/`load_state_from`), and the chunked file-I/O helpers (`readinto_chunked`/`write_chunked`) tuned against real-hardware SD-card reliability (preserving the exact "at most 4096 bytes and one stream call per chunk" behavior)
- **Phase 3**: `msx.ini` config I/O (`load_config`/`save_config`), and the cartridge-loading control flow (`load_cart_smart`, the Mega ROM onboard-flash cache validate/copy, mapper auto-detection with its KONAMI fallback)

Implementation notes:

- It reaches `modmsx.c`'s global `msx_state_t` instance and scratch buffer directly via `msx_get_state()`/`msx_get_scratch_buf()` (declared in `msx_core.h`, defined in `modmsx.c`), bypassing the Python bindings entirely.
- The one deliberate exception is `msx.load_cart_paged()` itself (a complex state machine that holds the paging file as a GC root pointer) — rather than reimplementing it, `msx_ui` delegates that one call to the existing, already-proven `modmsx.c` implementation via a generic `mp_load_method`/`mp_call_method_n_kw`-based method-call helper (`ui_call_method_n()`). This avoids re-deriving genuinely complex, real-hardware-validated machinery for a part that was never the actual target of this effort.
- The subroutine (CALL/RST) hook mechanism (§6) is unrelated to this work and remains a Python-only facility, unchanged.

### Committing to Zero-Copy

MicroPython's GC heap is **non-compacting** — even when the *total* free space is plenty, a single large contiguous allocation can fail (`MemoryError`) with high probability once the heap has any scattered live objects. Learning this the hard way drove a strict zero-copy policy (referencing existing C-side memory directly, e.g. via `bytearray_by_ref`, instead of allocating and copying):

- `msx.get_ram_view()` — a direct view of `msx_state.ram` (64KB)
- `msx.get_vram_view()` — a direct view of the VDP core's internal VRAM (16KB)
- `msx.get_framebuf()` — a direct view of the display framebuffer
- Save states — a tiny 64-byte header (CPU/VDP registers, etc.) is read/written separately from RAM/VRAM, so no 80KB+ temporary buffer is ever allocated

---

## Python Layer (`mp/`)

### `main.py` / `msx_app.py` — Boot Flow and Main Loop

2026-10-17: `main.py` was this project's single largest always-eager-imported file (~1300 lines), so — following the same "eliminate the GC-heap compile cost" goal as `msx_ui` — its body was split out into `msx_app.py` and frozen into the firmware (see `doc/memory_usage.md` §9). `main.py` itself shrank to a thin launcher (`from msx_app import run` + `if __name__ == '__main__': run()`); the documented REPL dev shortcut (`import main; main.run()`) keeps working unchanged since `run` is re-exported. Everything below is now implemented in `msx_app.py`.

Responsibilities:

- Hardware init (clock tuning, UART, SD mount, LCD init, USB host, PWM audio)
- Reading and applying `config.txt` (BIOS/cart paths, LCD panel model, rotation, volume/filter)
- Loading the BIOS and cartridge (delegated to `msx_menu.load_cart_smart()`)
- Polling the USB keyboard and joystick
- The main loop (below)

The main loop uses **pipelining**: frame N's display DMA transfer runs concurrently with frame N+1's Z80/VDP emulation (safe thanks to the double-buffered framebuffer). This measured roughly a 1.5x FPS improvement over naive sequential execution.

> **Note**: if Mega ROM bank-switch fetches were to read from the SD card (which shares the SPI1 bus with the LCD), they would collide with this pipelining and cause `I/O error`s during an in-flight display DMA transfer. The current implementation avoids this entirely by only ever fetching Mega ROM pages from the Pico 2's onboard flash (a separate QSPI bus, independent of SPI1), keeping pipelining safe. See the Mega ROM section in `usage_guide_en.md` for details.

### `msx_menu.py` — a Thin Wrapper Around ROM Selection / the Runtime Menu

As noted above, the following are now implemented in `msx_ui` (`src/modmsx_ui.c`); `msx_menu.py` just re-exports them under their original names via `from msx_ui import ...`, so every caller still sees them as `msx_menu.xxx`:

- `load_cart_smart()` — automatically chooses full in-RAM loading vs. Mega ROM paging based on file size. For Mega ROMs, the file is copied once from SD to the Pico's onboard flash (`/megarom_cache.rom`) and read from there thereafter
- `save_state_to()` / `load_state_from()` — the zero-copy save-state implementation
- `load_config()` / `save_config()` — reading and writing `config.txt`

What's left defined directly in `msx_menu.py` (both still lazy-imported wrappers, kept deliberately thin since, unlike the modules they wrap, `msx_menu.py` itself is always compiled):

- `select_rom()` — a thin lazy-import wrapper around `msx_rom_browser.py` (a UI for picking a `.ROM` file from the SD card, keyboard-driven, with a timeout-based auto-select)
- `show_emulator_menu()` — a thin lazy-import wrapper around `msx_runtime_menu.py` (the GUI+F7 runtime menu: swap cartridge, save/load state, adjust volume/filter, reset)
- `log_mem()` — the heap diagnostics helper (see `doc/memory_usage.md` §4.1)

### `msx_keymap.py` — Keyboard Mapping

Converts USB HID keycodes (a modifier byte plus up to 6 simultaneous keys) into MSX's keyboard matrix (11 rows × 8 bits, active-low). As on real hardware, which character a given key actually produces depends on the BIOS ROM's regional layout (Japanese vs. English).

---

## Dependency Direction

```text
main.py
  -> msx (C module, import msx)
  -> msx_keymap.py
  -> msx_menu.py

msx_menu.py
  -> msx_ui (C module, most of the logic now lives here)
  -> msx_rom_browser.py / msx_runtime_menu.py (lazy import)

msx_ui (modmsx_ui.c)
  -> msx_state_t, reached directly via msx_core.h
     (msx_get_state()/msx_get_scratch_buf())
  -> msx (C module; only load_cart_paged() is delegated via a method call)

msx (modmsx.c)
  -> msx_core.c/h
  -> hardware/pwm.h, hardware/spi.h, etc. (Pico SDK, guarded by #ifdef __arm__)

msx_core.c
  -> z80/z80.c   (Z80 core)
  -> tms9918/vrEmuTms9918.c  (VDP core)
  -> emu2149/emu2149.c       (PSG core)
  -> emu2413/emu2413.c       (FM core)
```

---

## Boot Sequence (Runtime Flow)

1. `main.py`'s `run()` is invoked (typically `import main; main.run()` from `boot.py` during development, or auto-started as `main.py` in production)
2. `msx.init()` — zero-initializes the C-side state, registers the fetch callback
3. `msx.boost_peri_clock()` — makes `clk_peri` track `clk_sys`, lifting the SPI/UART baud-rate ceiling
4. USB host init (`usb_host.init()` — this resets `clk_sys` to 240MHz, so `boost_peri_clock()` must be called again afterward)
5. Mount the SD card
6. Read `config.txt`
7. Initialize the LCD (`msx.init_display_hardware()`, applying panel model/rotation settings)
8. Load the BIOS ROM (`msx.load_bios()`)
9. Load the cartridge (`config.txt`'s `cart=` if set → otherwise an interactive selector menu → otherwise boot straight to MSX BASIC)
10. Set up PWM audio and apply volume/filter settings
11. `msx.reset()` resets the Z80, and the main loop begins
12. Main loop: start display DMA → compute the next frame (pipelined) → poll keyboard/joystick → wait for DMA to finish — repeat forever

---

## Future Extension Points

- Auto-boot deployment as `main.py` (currently run manually via `import main; main.run()` for testing)
- Real-hardware verification of multi-slot cartridges (cart slot 2) and the ASCII-8/ASCII-16 mappers (only the KONAMI mapper has been verified on real hardware so far)
- SCC+ / deformation register support, saving the FM-PAC SRAM to the SD card
