# `msx` Module Python API Reference

## Overview

`msx` is the MicroPython C user module implemented in `src/msx/modmsx.c` — the sole entry point for controlling the MSX1 emulator's core (`msx_core.c`) from Python.

```python
import msx

msx.init()
with open('/sd/msx/MSX.ROM', 'rb') as f:
    msx.load_bios(f.read())
msx.load_cart(0, cart_bytes)
msx.init_display_hardware(1, 62_500_000, 11, 10, 9, 8, 7, 22, 480, 320)
msx.reset()

while True:
    msx.render_to_display_1to1()
    msx.run_frame()
    msx.wait_display()
```

Emulator state lives as a single global instance inside the module (one MSX system per Pico). Every function operates on that implicit instance.

> **About `msx_ui`**: UI-layer functionality — `MenuCanvas` drawing, save-state I/O, `msx.ini` config I/O, the cartridge-loading control flow — lives in a separate C user module, `msx_ui` (`src/modmsx_ui.c`), and is out of scope for this reference. `mp/msx_menu.py` re-exports it all under the original Python names, so application code keeps calling it as `msx_menu.xxx` (no need to `import msx_ui` directly). See `architecture_en.md`'s "`msx_ui` Module" section for the design rationale, and `src/modmsx_ui.c`'s own comments for per-function detail.

---

## Lifecycle

### `msx.init()`

Initializes (zeroes) the emulator state. Call once, before any other function. Safe to call again later (it automatically frees any previously allocated heap memory and closes any still-open Mega ROM file before re-initializing).

### `msx.reset()`

Resets the Z80 CPU (execution starts from PC=0). Call after loading the BIOS/cartridge.

### `msx.is_ready() -> bool`

Returns whether `msx.init()` has been called.

---

## ROM Management

### `msx.load_bios(data: bytes | bytearray) -> bool`

Loads a 32KB MSX BIOS/BASIC ROM into slot 0. `data`'s size must be within 0x4000-0x8000.

### `msx.load_cart(slot: int, data: bytes | bytearray, mapper: int = 0) -> bool`

Loads a cartridge ROM by copying the whole thing into the heap (full in-RAM mode; for small cartridges, up to roughly 32KB).

- `slot`: 0 = cartridge slot 1, 1 = cartridge slot 2
- `mapper`: `msx.MAPPER_PLAIN` (0, default — auto-detected if the ROM is over 32KB) / `msx.MAPPER_ASCII8` (1) / `msx.MAPPER_ASCII16` (2) / `msx.MAPPER_KONAMI` (3) / `msx.MAPPER_KONAMI_SCC` (4) / `msx.MAPPER_RTYPE` (5) / `msx.MAPPER_FMPAC` (6)

### `msx.load_cart_paged(slot: int, file_obj, size: int, mapper: int) -> bool`

Loads a large cartridge (Mega ROM, roughly 128KB-1MB) in paged mode. The whole ROM is never loaded into RAM; each bank-switch triggers a read of the relevant 8KB page from `file_obj`.

- `file_obj`: an already-open (`open(path, 'rb')`), seekable file object. **This module keeps its own reference to it — the caller must not close it** (`msx.eject_cart()` closes it automatically).
- `mapper`: `msx.MAPPER_PLAIN` is rejected (paging assumes bank switching). The typical pattern is to determine it beforehand with `msx.detect_mapper()`.
- In practice, use `mp/msx_menu.py`'s `load_cart_smart()` instead (it auto-selects the loading strategy by size and handles the onboard-flash cache copy).

### `msx.detect_mapper(data: bytes | bytearray) -> int`

Scans the given byte buffer for known bank-select write patterns (`LD (nn),A` instructions targeting specific address ranges) to guess the mapper type. This is the same heuristic `msx.load_cart()` uses internally for ROMs over 32KB, but it can also be called on just a prefix of a ROM (a few KB is usually enough) ahead of `msx.load_cart_paged()`. Unlike `msx.load_cart()`'s internal use, this does **not** apply the "≤32KB means PLAIN" size shortcut, regardless of how much data you pass in.

Returns: one of `msx.MAPPER_*`.

### `msx.eject_cart(slot: int)`

Ejects the cartridge in the given slot, freeing any allocated memory and file reference, in either full-RAM or paged mode.

### `msx.is_cart_paged(slot: int) -> bool`

Returns whether the cartridge in the given slot was loaded in paged (Mega ROM) mode.

### `msx.get_cart_fetch_stats() -> (bankswitch_count: int, fetch_count: int)`

Returns cumulative counters since boot. `bankswitch_count` is every write to a paged cart's bank-select register (hit or miss); `fetch_count` is the subset that missed the cache and triggered a synchronous read from onboard flash. A low-cost diagnostic for investigating Mega ROM bank-switch frequency / cache hit rate on real hardware (always counted internally; free unless read).

---

## Execution

### `msx.run_frame() -> int`

Runs one full frame's worth (~59659 T-states, 60fps) of Z80 execution, VDP scanline rendering, and PSG sample generation in a single call. Generated audio samples are automatically pushed into the internal ring buffer. Returns the number of samples produced this frame.

---

## Subroutine Hooks

Intercepts the Z80 the instant it's about to reach a specific address, and calls a Python callback instead. Useful for replacing part of the BIOS with a native implementation, tracing calls to a specific routine, and similar uses. Checked at four points (same design as this project's sibling PB-1000 emulator's HD61700 call-hook mechanism):

1. Immediate-target `CALL nn` / conditional `CALL cc,nn` (condition true) / `RST n` — checked right before the return address would be pushed and the jump taken.
2. Immediate-target `JP nn` / conditional `JP cc,nn` (condition true) — checked right before the jump.
3. Immediate-target `JR e` / conditional `JR cc,e` / `DJNZ e` (condition true) — checked right before the relative jump.
4. A generic trap, checked once per instruction right before `z80_step()` fetches/decodes whatever sits at the current PC — catches every other way a hooked address can be reached: an indirect jump (`JP (HL)`/`JP (IX)`/`JP (IY)`), a `RET` landing there, plain fall-through, or an interrupt vector — anything (1)-(3) can't see.

**The callback's return value controls intercept vs. passthrough.** Returning `None` (bare `return`/no return) or any other truthy value intercepts: for (1)-(3), the real `CALL`/`JP`/`JR` (push and/or jump) is skipped entirely; for (4), a return address is popped off the stack instead and execution resumes there (simulates an instant `RET`). That pop-and-jump in (4) requires a real call convention to have pushed a return address before landing at that address — it is never safe to intercept via (4) at a bare `JP`/`JR`/fall-through target with nothing pushed; only use it on genuine subroutine entry points. Returning `False` passes through: the callback runs as a pre-check, then the real `CALL`/`JP`/`JR` (or, for (4), the real instruction) executes normally. After a (1)-(3) passthrough, a flag is set internally so the trap in (4) doesn't immediately re-fire once execution lands on that same, now-unintercepted address.

**Where does control return to after intercepting via (1)-(3)?** The instruction's own opcode and operand bytes have already been read off PC by the time the hook check happens. Since interception skips both the push and the jump entirely, once the Python callback returns, execution just continues from **the instruction immediately after it** — nothing ever touches the stack — exactly as if the real subroutine had run instantly and hit a `RET`. Since the caller was never left waiting on a return address it pushed, there's no need (and no reason) to manipulate `SP` via `msx.debug_set_cpu()` from inside the callback — doing so would just break things. After intercepting via (4), the core already popped and jumped for you (see above), so again there's nothing left for the callback to do with `SP`.

With no hooks registered, the check is a single null-pointer comparison, so per-instruction overhead is effectively zero. Once even one hook exists anywhere (the `/sd/msx/ext/`/`/ext/` extension modules auto-load at boot, so this can happen without you doing anything) — from then on, checking an unrelated address still costs one extra bitmap lookup (measured at a few percent, workload-dependent). To avoid that entirely for a session that uses no hooks at all, set `ext=off` in `msx.ini` to skip extension auto-loading (`mode=disk`'s own DSKCHG hook still registers regardless of this setting). See `config_and_menu_guide_en.md` for details.

### `msx.set_call_hook(address: int, callable)`

Registers `callable` to be invoked (with no arguments) every time Z80 execution reaches `address`, via any of the four paths above (replaces any existing hook at the same address). Up to 16 hooks can be registered at once (`CALL_HOOK_MAX`). Registrations survive `msx.reset()`/`msx.init()` — internally, the hook table lives entirely on the Python-binding side and the C-side callback pointer is automatically re-linked afterward.

### `msx.clear_call_hook(address: int)`

Unregisters the hook at `address`, if any.

### `msx.set_call_hook_enabled(address: int, enabled: bool)`

Temporarily enables or disables a registered hook without unregistering it.

### Auto-loading extension modules (`mp/msx_ext.py`)

Hook-based extensions don't require editing `main.py` — drop a file in `/sd/msx/ext/` or the onboard flash's `/ext/` and it's automatically loaded and activated at boot. Same design as the sibling PB-1000 emulator's `_ext_load_modules()`, just without the extra "RAM profile" priority tier PB-1000 has, since this emulator has no equivalent concept.

At boot (after BIOS/cartridge loading, right before `msx.reset()`), `load_extensions(msx)` scans the following two directories in priority order and `__import__`s any `.py`/`.mpy` file found. If the module defines `register(msx)`, it's called.

| Priority | Directory | Purpose |
| :--- | :--- | :--- |
| 1 (highest) | `/sd/msx/ext/` | Extensions on the SD card |
| 2 | `/ext/` | Extensions on onboard flash |

If the same module name exists in both, the `/sd/msx/ext/` copy is used and the `/ext/` one is ignored.

Writing an extension (`/sd/msx/ext/myext.py`):

```python
CALL_ADDR = 0xC100   # whatever BIOS/game address you want to replace

def register(msx):
    def _hook():
        pc, sp, a, f, bc, de, hl, ix, iy, cyc, halted, iff1, im = msx.debug_cpu()
        # do whatever the replaced subroutine should do
        # write back registers with msx.debug_set_cpu(...) if a caller
        # expects a return value / status flag
    msx.set_call_hook(CALL_ADDR, _hook)
    print("myext: registered")
```

One extension failing to load (import error, or an exception inside `register()`) doesn't stop the others — it prints an error and moves on to the next module. See `mp/msx_ext.py` for the implementation.

### Caveat: hooking an interrupt vector (e.g. `0x0038`)

Discovered during hardware testing. A Z80 IM1 interrupt automatically disables interrupts the moment it's serviced, and only the handler's own trailing `EI` re-arms them for next time. Because this hook mechanism replaces the `CALL`/`RST` entirely (skipping both the push and the jump), hooking an interrupt vector (`0x0038` under IM1) skips the real handler's `EI` along with everything else — after that, interrupts never fire again system-wide, even after `msx.clear_call_hook()` or `msx.set_call_hook_enabled(False)`, since `msx.debug_set_cpu()` deliberately doesn't include `iff1` among the fields it can write, and there's no other way to re-issue `EI` from Python. This isn't a bug in the hook mechanism; it's an unavoidable consequence of fully replacing an interrupt handler under the Z80's own semantics. It does not apply to the normal use case of replacing a BIOS/game subroutine (e.g. swapping out `CHPUT`), unless that particular routine itself manipulates `EI`/`DI`. See `mp/test/test_call_hook_demo.py` for a working example that demonstrates (and explains) this exact behavior.

---

## Clock Tuning

### `msx.boost_peri_clock()`

Makes `clk_peri` (the SPI/UART baud-rate source) track `clk_sys`. This board defaults `clk_peri` to a fixed 48MHz, which severely caps the effective SPI baud rate — this call works around that. **After calling it, `machine.UART` objects must be re-created** (their baud divisor needs recomputing). `usb_host.init()` also resets `clk_peri`, so call this again afterward too.

### `msx.boost_dma_priority()`

Gives DMA the highest bus-fabric priority. Originally added as a suspected fix for display-DMA slowdown while USB host was active, but measured to have no actual effect (the real cause was `usb_host.init()` resetting the clocks). Left in place since it's harmless.

---

## Input

### `msx.set_key_matrix(row: int, col_mask: int)`

Sets one row of the keyboard matrix. `col_mask` is active-low (0=pressed, 1=released). Usually called via `msx_keymap.py`'s `apply_hid_report()`.

### `msx.clear_keys()`

Resets the entire keyboard matrix to "nothing pressed."

### `msx.set_joystick(port: int, state: int)`

Sets joystick state. `port`: 0=JOY1, 1=JOY2. `state` is an active-low bitmask: bit0=Up, bit1=Down, bit2=Left, bit3=Right, bit4=TriggerA, bit5=TriggerB (0=pressed). Meant to be called once per frame with the latest GPIO poll result.

---

## Display

### `msx.init_display_hardware(spi_id, baud, mosi, sck, cs, dc, rst, bl, lcd_w=480, lcd_h=320, rotate_180=False)`

Fully initializes the LCD (ST7796/ILI9341 — identical init sequence for both) from C: GPIO/SPI setup, reset pulse, init command sequence, black-screen clear, and backlight on.

- `spi_id`: 0=spi0, 1=spi1
- `baud`: SPI clock in Hz. 62.5MHz is the confirmed-safe upper bound.
- `mosi`/`sck`/`cs`/`dc`/`rst`/`bl`: the respective GPIO pin numbers
- `lcd_w`/`lcd_h`: panel size (defaults to 480×320 = ST7796). MSX's native 256×192 screen is rendered 1:1, centered on this size.
- `rotate_180`: `True` flips the display 180° (a MADCTL register change only — coordinate math is unaffected)

### `msx.setup_display(spi_id: int, cs_pin: int, dc_pin: int)`

A lightweight variant: use when SPI is already initialized by a Python display driver — just records the hardware handles for `render_to_display()`. Not needed if you use `init_display_hardware()`.

### `msx.render_to_display_1to1()`

Starts a (non-blocking) DMA transfer of MSX's native 256×192 resolution, centered on the panel, unscaled. This is the current production render path.

### `msx.render_to_display()`

The 1.5x-scaled variant (nearest-neighbor scaled to 384×288 before DMA transfer). Currently unused (the extra transfer volume slows things down), but kept as part of the API.

### `msx.wait_display()`

Blocks until the DMA transfer started by the last `render_to_display*()` finishes. Always call this before the next `render_to_display*()` or before touching the SD card (they share the SPI bus).

### `msx.get_framebuf() -> memoryview`

Returns a read-only, zero-copy reference view of the internal framebuffer (RGB565, 256×192×2 bytes, big-endian). Used by e.g. the runtime menu to draw directly via the `framebuf` module.

---

## HDMI Bridge Output

An optional feature that sends frames to a second Pico 2 + PICO-HDMI-PLUS (see `hdmi_bridge/README.md`) over the same SPI1 bus as the LCD/SD (a separate CS pin). LCD and HDMI are mutually exclusive outputs; enabled via `display=hdmi` in `msx.ini` (`display=lcd` is the LCD side — see `mp/main.py`).

### `msx.init_hdmi_output(cs_pin: int, baudrate: int)`

Configures the HDMI bridge output. Must be called **after** `init_display_hardware()` (it reuses that same SPI1 instance). `cs_pin` is a dedicated chip-select GPIO separate from the LCD/SD (GP28). Sends the current 16-color palette once as part of this call (see `send_hdmi_palette()`). All other HDMI functions are no-ops until this has been called.

### `msx.send_hdmi_palette()`

Sends the current 16-color palette (converted to RGB332) to the HDMI bridge. Already called once by `init_hdmi_output()`, so this normally doesn't need to be called manually (MSX1's palette is fixed hardware and never changes).

### `msx.render_to_hdmi()`

Converts the framebuffer to 4-bit palette indices (2 pixels/byte) and sends it to the HDMI bridge (blocking). Only call while the LCD/SD SPI1 bus is idle (after `wait_display()`, not concurrently with SD access). Only correct for the game screen, which is guaranteed to use only the 16 palette colors — use `render_to_hdmi_raw332()` for menu/UI screens.

### `msx.render_to_hdmi_raw332()`

Same as `render_to_hdmi()`, but sends full RGB332 (1 byte/pixel, no palette lookup). For menu/UI screens (`msx_menu.py`'s `MenuCanvas`), which use colors outside the MSX's 16-color hardware palette. Twice the bytes of `render_to_hdmi()`.

### `msx.clear_hdmi()`

Sends one all-black frame to the HDMI bridge, independent of the current framebuffer content. Intended to be called once right after `init_hdmi_output()`, to blank whatever frame the receiver was previously displaying — including one left over from a different emulator/session — before this emulator's own first real frame is sent.

---

## Audio

### `msx.setup_audio_pwm(pin: int) -> bool`

Sets up PWM audio output on the given GPIO pin. 10-bit PWM (wrap=1023), a fixed ~234kHz carrier (derived from `clk_sys`), and a ~22222Hz (45µs) repeating-timer interrupt that consumes samples and updates the PWM duty cycle.

### `msx.set_audio_volume(level: int)` / `msx.get_audio_volume() -> int`

Sets/gets the volume. `level` ranges 0-256 (256 = default, the original full-scale amplitude). Takes effect immediately.

### `msx.set_audio_filter(shift: int)` / `msx.get_audio_filter() -> int`

Sets/gets the strength of a one-pole IIR low-pass filter applied to PSG samples. `shift`: 0 (default, disabled) to 15 — higher values give heavier, more muffled smoothing (cutoff frequency ≈ `(22222 >> shift) / (2π)` Hz). Intended to reduce a passive buzzer's harsh high-frequency content. Note this cannot remove the PWM carrier itself (~234kHz) — that requires a hardware filter.

### `msx.set_psg_volume(gain: int)`

Sets the PSG level: 0-1024, 256 = unchanged, 0 = mute. Matches `msx.ini`'s `psg_volume=`.

### `msx.set_scc_internal(enable: bool, gain: int = 256)`

Enables/disables the built-in SCC synthesis and sets its level relative to the PSG (256 = 1:1, 0-1024). Matches `msx.ini`'s `scc=` / `scc_volume=`.

### `msx.set_fm(enable: bool, gain: int = 256)`

Enables/disables the built-in FM sound (YM2413) and sets its level (256 = default, 0-1024). Matches `msx.ini`'s `fm=` / `fm_volume=`.

### `msx.get_fm() -> (bool, int)`

Returns the on/off state and level set with `msx.set_fm()`.

### `msx.set_fm_id(enable: bool)`

Whether an empty slot 2 answers the `"APRLOPLL"` ID (default False). Matches `msx.ini`'s `fm_id=`. There is no BIOS behind it; for software that calls the FM-BIOS use `msx_ui.load_fm_rom(path)` (`fm_rom=`: loads the 16KB FM-BIOS into slot 2 and returns the mapper name).

### `msx.fm_sync()` / `msx.fm_stats() -> (wait_us, render_us, log_overflow)`

Waits until core1 has finished rendering FM audio (call it before writing flash, for example). `fm_stats()` returns the time core0 waited for core1 and core1's render time (both cumulative µs), plus the register-write log overflow count. On PiZero the render time includes DVI interrupts that ran meanwhile.

### `msx.get_audio_clip_count() -> int`

Number of samples clamped to the PWM range (0-1023) since boot — for diagnosing distortion.

### `msx.get_audio_ring_level() -> int`

Returns the number of samples currently queued in the audio ring buffer — useful for diagnosing lag.

### `msx.get_audio_buf(n: int) -> memoryview`

Returns a zero-copy view of this frame's first `n` audio samples (int16).

---

## Save State

### `msx.get_ram_view() -> memoryview`

Returns a zero-copy, readable/writable view of MSX RAM (64KB) — a direct reference to `msx_state.ram`.

### `msx.get_vram_view() -> memoryview`

Returns a zero-copy, readable/writable view of VDP VRAM (16KB).

### `msx.get_state_header() -> bytearray` / `msx.set_state_header(data: bytes) -> bool`

Gets/sets the fixed 64-byte header bundling CPU registers, VDP registers, mapper banks, and I/O state. See `memory_map_en.md` for the exact field layout. RAM/VRAM are *not* part of this header — read/write them separately via `get_ram_view()`/`get_vram_view()`.

**Example save-state implementation** (see `save_state_to()`/`load_state_from()` in `mp/msx_menu.py`):

```python
def save_state_to(path):
    with open(path, 'wb') as f:
        f.write(msx.get_state_header())
        f.write(msx.get_ram_view())
        f.write(msx.get_vram_view())

def load_state_from(path):
    with open(path, 'rb') as f:
        msx.set_state_header(f.read(64))
        f.readinto(msx.get_ram_view())
        f.readinto(msx.get_vram_view())
```

The key design point is that this never allocates a large temporary buffer (see `dev_guide_en.md`).

The runtime menu's actual save (`save_state_to()` in `src/modmsx_ui.c`) also appends the SCC state (149 bytes, starting with `"SCC1"`) and the FM registers (69 bytes, starting with `"OPL1"`) after the VRAM image. When loading a save without them (an older save), the SCC/FM start silent.

---

## Debug API

None of these are needed for normal gameplay, but they're valuable for logic verification and real-hardware troubleshooting.

### `msx.get_vdp_reg(reg: int) -> int`

Reads a VDP register (R0-R7).

### `msx.debug_step(n: int) -> int`

Executes `n` raw Z80 instructions with no VDP/audio/frame timing considered at all. Returns the resulting PC.

### `msx.debug_cpu() -> tuple`

Returns `(pc, sp, a, f, bc, de, hl, ix, iy, cyc, halted, iff1, int_mode)`. `cyc` is the T-state count elapsed in the current frame. The first 9 fields (`pc` through `iy`) are in the same order as `msx.debug_set_cpu()`'s arguments, so you can read, tweak a few, and write the whole thing straight back.

### `msx.debug_set_cpu(pc, sp, a, f, bc, de, hl, ix, iy)`

Writes registers back into the live CPU. A `msx.set_call_hook()` callback is invoked like any ordinary Python function — no arguments — so `msx.debug_cpu()` is the only way to see what registers the intercepted `CALL`/`RST` would have used, and this is the write-back counterpart: use it to leave behind whatever state the replaced subroutine should have (e.g. a return value in `HL`, a status flag in `F`). Typical pattern: read with `debug_cpu()`, change what you need, write the result back with `debug_set_cpu()`. `cyc`/`halted`/`iff1`/`int_mode` aren't settable here — see the interrupt-vector caveat above; poking `iff1` through an API like this wouldn't fix that anyway.

### `msx.debug_peek(addr: int) -> int`

Reads one byte of the Z80 address space as currently mapped by `slot_select` (i.e. goes through slot mapping).

### `msx.debug_poke(addr: int, value: int)`

The write counterpart to `debug_peek()`. Writes one byte through the current `slot_select` mapping — the same path a real Z80 write instruction takes. Silently ignored if the mapped-in slot at that page is ROM (cartridge/BIOS), same as real hardware. Combine with `debug_peek()` to plant a small machine-code snippet directly into MSX RAM from a test script.

### `msx.debug_get_slot() -> int` / `msx.debug_set_slot(value: int)`

Direct read/write access to the slot-select register (the PPI port A equivalent): 2 bits per 16KB page, page 0 = bits 0-1 through page 3 = bits 6-7, and in this emulator value 3 means RAM. Right after `msx.reset()` this is 0 — every page mapped to BIOS ROM, matching real MSX cold-boot state. Normally the BIOS itself remaps page 3 to RAM during its own startup; a test script that drives the CPU directly via `msx.debug_set_cpu()`/`msx.debug_step()` without going through a real boot needs to set this itself before RAM (via `debug_poke`/`get_ram_view()`) is executable as code.

### `msx.debug_run_line(line: int, do_video: bool, do_audio: bool, do_int: bool)`

Runs one scanline's worth of processing, with video/audio/interrupt generation individually toggleable — useful for isolating which subsystem is causing a hang.

### `msx.debug_spi_baud() -> int`

Returns the actual SPI baud rate (Hz) achieved by the last `render_to_display*()` call.

### `msx.debug_clocks() -> (clk_sys_hz, clk_peri_hz)`

Returns the measured current `clk_sys`/`clk_peri` values — useful for detecting a clock reset caused by e.g. USB host init.

### `msx.debug_psg() -> tuple`

Returns `(quality, clk, rate, base_incr, realstep, psgtime, psgstep, freq_limit, env_ptr, env_pause, env_continue, env_face, env_freq, env_count, freq0, count0)` — the emu2149 core's internal state.

### `msx.debug_psg_calc(n: int)`

Calls `PSG_calc()` directly `n` times (for verifying audio-generation timing).

---

## Module Constants

| Constant | Value | Meaning |
| :--- | :--- | :--- |
| `msx.MAPPER_PLAIN` | 0 | No bank switching |
| `msx.MAPPER_ASCII8` | 1 | ASCII-8 (8KB pages, 4 windows) |
| `msx.MAPPER_ASCII16` | 2 | ASCII-16 (16KB pages, 2 windows) |
| `msx.MAPPER_KONAMI` | 3 | KONAMI (no SCC; 8KB pages, 3 switchable windows) |
| `msx.MAPPER_KONAMI_SCC` | 4 | KONAMI SCC (8KB pages, 4 switchable windows, with SCC) |
| `msx.MAPPER_RTYPE` | 5 | R-Type (0x4000- fixed to 16KB block 0x17, 0x8000- switchable) |
| `msx.MAPPER_FMPAC` | 6 | FM-PAC (16KB bank, OPLL, 8KB SRAM) |
| `msx.SCREEN_W` | 256 | MSX native screen width |
| `msx.SCREEN_H` | 192 | MSX native screen height |
| `msx.KEY_ROWS` | 11 | Number of keyboard matrix rows |
| `msx.AUDIO_RATE` | 22222 | Audio sample rate (Hz), matched to the playback timer (45µs period) |
| `msx.RAM_SIZE` | 65536 | RAM size (bytes) |
| `msx.VRAM_SIZE` | 16384 | VRAM size (bytes) |

---

## Related Source Files

- `src/msx/modmsx.c` — this API's implementation
- `src/msx/msx_core.h` — the corresponding C API declarations and comments
- `mp/main.py` / `mp/msx_menu.py` — real usage examples
