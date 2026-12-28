# Runtime Menu, Hotkey, and Config Key Reference

> **Note**: this emulator does not have the PB-1000 version's "hook a subroutine from a BASIC `CALL`" extension mechanism. This MSX emulator's customization points are consolidated into three things: the runtime menu (GUI+F7), hotkeys, and the `msx.ini` file. This document is the detailed reference for all three. For programmatic extension (adding new APIs or mapper types), see `dev_guide_en.md`.

---

## 1. Runtime Menu (GUI+F7)

Pressing **either GUI key (Windows/Command key) + F7** together on a USB keyboard pauses gameplay and opens an on-screen menu (`show_emulator_menu()` in `mp/msx_menu.py` — the actual implementation is `show()` in `mp/msx_runtime_menu.py`, lazily imported the first time GUI+F7 is pressed).

Controls: **Up/Down** to move between items, **ENTER** to select, **ESC** to close the menu and resume gameplay.

| Menu item | Behavior |
| :--- | :--- |
| **Swap Cartridge** | (`cart` mode) Pick a `.ROM` file from the SD card to replace the current cartridge with (opens in the current cartridge's own folder; subfolders browsable). Automatically calls `msx.reset()`. ROMs over 32KB are automatically loaded in Mega ROM (paged) mode |
| **Swap Disk** | (`mode=disk`) Pick a `.DSK` file from the SD card to replace the mounted disk image with. The DSKCHG hook (`mp/msx_fdd.py`) lets MSX-DOS/Disk BASIC notice on its own, so this does **not** reset |
| **Switch to Disk Mode** | (shown only in `cart` mode) Pick a Disk ROM (reuses `diskrom=` from `msx.ini` if already set, otherwise shows a `.ROM` picker) → confirmation screen (ENTER to proceed, ESC to cancel) → writes `mode=disk` and `diskrom=` to `msx.ini`, then **reboots the MCU itself**. Doesn't mount a disk image itself — pick one after boot via "Swap Disk" or `msx.ini`'s `disk=` |
| **Switch to Cart Mode** | (shown only in `mode=disk`) Pick a cartridge ROM → confirmation screen → writes `cart=` (and clears `mode=`) to `msx.ini`, then **reboots the MCU itself** |
| **Save State** | Saves the current CPU/VDP/RAM/VRAM state to the SD card (takes ~2 seconds, shows a "Saving…" message). Rotates per-cartridge, next to the ROM itself, keeping up to 10 generations (e.g. `ANTADV.ROM` → `ANTADV.0.sav`, `ANTADV.1.sav`, ...) |
| **Load State** | Pick a generation from the saved list and restore it |
| **Audio Settings** | Opens a sub-screen for adjusting volume, the audio filter and the FM volume (see below) |
| **Display Settings** | Opens a sub-screen for switching between LCD/HDMI output, frame skip, LCD panel model, rotation, and HDMI baud (see below). Not shown on PiZero |
| **Bluetooth** | (Pico 2 W firmware `pico2w` only) Opens the screen for pairing and forgetting Bluetooth keyboards. See [bluetooth_keyboard_en.md](bluetooth_keyboard_en.md) |
| **Reset MSX** | Resets the Z80 (does not change the loaded cartridge) |
| **Resume** | Closes the menu and resumes gameplay (same as ESC) |

### Audio Settings Sub-Screen

| Control | Behavior |
| :--- | :--- |
| Up/Down | Switch between the Volume / Filter / FM Volume fields |
| Left/Right | Adjust the selected field's value (the game is paused in the menu, so the change is heard once the menu is closed) |
| ENTER | Writes the current Volume/Filter/FM Volume values to `msx.ini` and closes the screen |
| ESC | Closes the screen without saving (the values stay changed for the current session either way) |

Volume ranges 0-256 (in steps of 16); Filter ranges 0-8 (in steps of 1); FM Volume ranges 0-1024 (in steps of 32, default 256).

### Display Settings Sub-Screen

LCD and HDMI are mutually exclusive (no simultaneous output). Fields, top to bottom: `Display` (`LCD`/`HDMI`, live), `Frame Skip` (HDMI send throttling, live), `LCD Panel` (restart-only), `Rotate` (0/180, restart-only), `HDMI Baud` (restart-only), and `Reinit Display now` (reinitializes both LCD and HDMI in place, so after a broken HDMI picture you can switch to the LCD with GUI+P and reset HDMI from the LCD screen; LCD only on boards without an HDMI bridge. The **GUI+ESC** hotkey, by contrast, reinitializes only the currently active side, without opening any menu).

| Control | Behavior |
| :--- | :--- |
| Up/Down | Switch fields |
| Left/Right | Adjust the selected field's value (`Display`/`Frame Skip` take effect immediately) |
| ENTER | With the cursor on `Reinit Display now`, performs the reinit in place (the screen stays open). On any other field, writes the current values to `msx.ini` and closes the screen |
| ESC | Closes the screen without saving |

---

## 2. Hotkeys (During Gameplay)

| Key | Action |
| :--- | :--- |
| **GUI + F7** | Opens the runtime menu (above) |
| **GUI + P** | Toggles the LCD/HDMI display live, without opening a menu |
| **GUI + ESC** | Reinitializes the currently active display (LCD/HDMI) in place, without opening a menu — recovers from "No Signal" during long `display=hdmi` sessions |

All of these are edge-triggered (fire once per physical key press), so holding them down does not repeatedly trigger the action.

Save/Load are done from the runtime menu's `Save State` / `Load State` (2026-09-08: the standalone F5/F8 hotkeys were removed — saving/loading also forwarded the F5/F8 keypress to the MSX itself, which could conflict with MSX software that uses F5/F8 for its own purposes).

---

## 3. Complete `msx.ini` Reference

Written as `key=value` lines (lines starting with `#` are comments) at the SD card's **root** (`/sd/msx.ini`).

```ini
bios=/sd/msx/MSX_jp.rom
cart=/sd/msx/CART.ROM
lcd=ILI9341
rotate=180
volume=128
audio_filter=2
display=hdmi
hdmi_frame_skip=2
hdmi_baud=8000000
```

| Key | Default | Description |
| :--- | :--- | :--- |
| `bios` | `/sd/msx/MSX.ROM` | Path to the BIOS/BASIC ROM file |
| `cart` | (none) | Path to the cartridge ROM. If omitted, an interactive selector is shown at boot |
| `lcd` | `ST7796` | The connected LCD panel model: `ST7796` (480×320) or `ILI9341` (320×240). Restart required |
| `rotate` | `0` | Set to `180` to flip the display 180° (LCD only — has no effect on HDMI output). Restart required |
| `volume` | `256` | Startup volume (0-256). Also adjustable from the runtime menu's Audio Settings |
| `audio_filter` | `0` | Startup audio low-pass filter strength (0-8) |
| `audio_pin` | `14` | (PiZero only) GPIO number for the PWM audio. Use `4` (or `5`) for the UART Grove connector of a Pi Zero HAT. GP2-17, GP24 and GP25 are allowed; anything else prints a warning and falls back to 14. Restart required. For wiring, see "4. Audio Output" in [hardware_guide_en.md](hardware_guide_en.md) |
| `usb_port` | `onboard` | (PiZero only) USB keyboard connector: `onboard` = the board's PIO-USB connector, `hat` = header pins 15/16 (GP22/23), `both` = both (experimental). Restart required |
| `display` | `lcd` | `lcd` or `hdmi`. **Mutually exclusive** (no simultaneous output) — only the chosen side's hardware is initialized at boot. Also switchable live from the runtime menu's Display Settings (or the GUI+P hotkey) |
| `hdmi_frame_skip` | `2` | Send the HDMI bridge output every Nth frame (only matters when `display=hdmi`). `1` sends every frame |
| `hdmi_baud` | `8000000` | SPI baud rate (Hz) for the HDMI bridge output. 5MHz/8MHz confirmed clean on real hardware — 10MHz was found to corrupt the received palette. Restart required |
| `hdmi_scale` | `1` | Receiver-side upscale factor for the HDMI output (only matters when `display=hdmi`). `2` gives 512×384 (the largest that fits the receiver's 640×480). Live-adjustable from the runtime menu's Display Settings |
| `mode` | (none) | Set to `disk` for virtual FDD (floppy disk drive) mode. Mutually exclusive with `cart` (`cart` is ignored when `mode=disk`) |
| `diskrom` | (none) | Required when `mode=disk`. Path to the Disk ROM loaded into cart slot 1 (not bundled for copyright reasons — dump your own Disk ROM and place it here) |
| `disk` | (none) | Path to the `.DSK` image (360KB/720KB) to mount at boot. If omitted, or if the file isn't found, an interactive selector listing the SD card's `.DSK` files is shown |
| `fdc_base` | `0x7FB8` | Z80 address where the Disk ROM's FDC (WD1793/WD2793-compatible) registers are memory-mapped (decimal or `0x`-prefixed hex). This default works for many Disk ROMs, but another one may map its FDC elsewhere |
| `scc` | `on` | Set to `off` to disable the built-in SCC synthesis (a KONAMI SCC cartridge's SCC part then stays silent) |
| `scc_volume` | `256` | Built-in SCC level (0-1024). 256 = 1:1 with the PSG |
| `psg_volume` | `256` | PSG level (0-1024). 256 = unchanged, `0` = mute (e.g. to listen to the SCC alone) |
| `fm` | `on` | Set to `off` to disable the built-in FM sound (YM2413, MSX-MUSIC) |
| `fm_volume` | `256` | FM level (0-1024). Also adjustable from the runtime menu's Audio Settings |
| `fm_rom` | (none) | Path to an FM-BIOS: an FM-PAC image (`fmpac.rom`, only its first 16KB is used) or a 16KB MSX-MUSIC ROM, placed in cart slot 2 (uses 16KB of C heap on Pico 2; kept in flash on PiZero). See "4.2 FM Sound" below |
| `fm_id` | `off` | `on` makes an empty slot 2 answer just the `"APRLOPLL"` ID (no BIOS behind it). Software that calls the FM-BIOS (R-Type etc.) hangs with it, so it's off by default |
| `bluetooth` | `on` | (`pico2w` only) `off`: don't start Bluetooth at boot. It is also not started when no keyboard is remembered and `bt_pair_on_boot=off`. See [bluetooth_keyboard_en.md](bluetooth_keyboard_en.md) |
| `bt_pair_on_boot` | `off` | (`pico2w` only) `on`: open the Bluetooth pairing screen at boot, before the ROM selector (it closes when a remembered keyboard connects) |
| `ext` | (none) | Set to `off` to skip loading `/sd/msx/ext/` and `/ext/` extension modules. Use this to fully avoid the subroutine hook mechanism's small overhead (see below) for a `cart`-mode session that doesn't use any extension. `mode=disk`'s own DSKCHG hook (required for FDD disk-swap detection) is unaffected by this setting |

Under `mode=disk`, the runtime menu shows "Swap Disk" in place of "Swap Cartridge", for hot-swapping the mounted `.DSK` image (the DSKCHG hook in `mp/msx_fdd.py` lets MSX-DOS/Disk BASIC notice the new disk on its own — no reset needed). Verified on real hardware: Disk BASIC SAVE/LOAD, and a full MSX-DOS boot (MSXDOS.SYS/COMMAND.COM load, both disk sides). Single drive, standard 3.5" DD (360KB/720KB) geometry only.

If `cart` is omitted, or the specified file isn't found, an interactive selector listing the SD card's `.ROM` files (subfolders included) is shown (with no USB keyboard connected, the first file in the list is auto-selected).

Adjusting `volume`/`audio_filter`/`display`/`hdmi_frame_skip`/`hdmi_scale` in the runtime menu and pressing ENTER automatically updates the corresponding key (other keys and comment lines are preserved). `lcd`/`rotate`/`hdmi_baud` are restart-only — pressing ENTER on Display Settings still writes them to `msx.ini`, but they only take effect on the next boot.

The formerly-existing `hdmi` (separate HDMI on/off) and `boot_exclusive` keys, and the `display=both` (simultaneous output) value, were removed when LCD/HDMI became strictly mutually exclusive. Leftover mentions of these in an existing `msx.ini` are harmlessly ignored, except `display=both`, which now falls back to `lcd`.

---

## 4. Mega ROM (Bank-Switched Cartridge) Support in Detail

Bank-switched cartridges of 128KB or larger ("Mega ROM") are **copied once to the Pico 2's onboard flash** before being played — never read directly from SD during gameplay (`load_cart_smart()` in `src/modmsx_ui.c`).

- Supported mappers: ASCII-8 / ASCII-16 / KONAMI / KONAMI SCC / R-Type / FM-PAC. Auto-detected from the ROM's content (R-Type only when loaded via XIP; FM-PAC from `"PAC2OPLL"` at 0x18).
- **XIP mode (Pico 2, since 2026-11-10)**: the ROM is written to the free flash area between the end of the firmware image and the filesystem (~0.5MB), and the Z80 reads it straight from flash. A bank switch just repoints a window, with no copy and no RAM cost, so bank-switch-heavy games run as fast as regular cartridges (real hardware: NEMESIS2.ROM went from ~28-53 FPS to a steady 59.8 FPS).
  - Only on first selection, the file is copied from SD to flash, taking a few seconds (`XIP: copying ...` on the serial console). Re-selecting the same ROM skips the copy.
  - Only one ROM is held; switching to a different Mega ROM overwrites it. If a firmware update changes the image size, the ROM is rewritten on the next load, for safety.
  - ROMs too big for the free area, and the PiZero board, use the older page-cache mode (below).
- **Page-cache mode (older)**: the ROM is copied to a file in onboard flash (`/megarom_cache.rom`), and only the 4 visible 8KB windows are kept in RAM. Every switch to a page not in its window re-reads 8KB, so bank-switch-heavy games run slower.
- Either way, the SD card is never touched during gameplay (avoiding contention on the SPI bus shared with the LCD).

**Technical background**: the original design read directly from the SD card on every bank switch, which caused two problems: (1) SD's per-access protocol overhead (several to over ten ms each) tanked FPS to around 6 on bank-switch-heavy games, and (2) it contended with the LCD's display DMA transfer on the shared SPI bus, causing I/O errors. Switching to a cache on the Pico 2's onboard flash (a separate QSPI bus, independent of SPI1) solved both problems, restoring FPS to roughly 52-64 — on par with regular cartridges.

### 4.1 SCC Sound

For KONAMI SCC mapper cartridges (Nemesis 2 etc.), the SCC (K051649) is synthesized inside the emulator and mixed into the same PWM audio output as the PSG (`msx.ini`'s `scc=` / `scc_volume=` / `psg_volume=`).

- The SCC registers appear at 0x9800-0x9FFF while the 0x9000 bank number's low 6 bits are `0x3F` (as on real hardware). The waveform RAM is readable (for software that probes for the SCC that way).
- Save states include the SCC state (saves from before 2026-11-09 still load; the SCC then starts silent).
- The deformation register (0x98E0-) and SCC+ (the SNATCHER-style sound cartridge) are not supported.

### 4.2 FM Sound (YM2413, MSX-MUSIC)

The YM2413 is synthesized inside the emulator (emu2413) and mixed into the same PWM audio output as the PSG and SCC (`msx.ini`'s `fm=` / `fm_volume=`). It is driven by writes to ports 0x7C/0x7D and to the FM-PAC's memory-mapped 0x7FF4/0x7FF5. It renders on core1, so it adds almost nothing to core0's load.

Most software only plays FM music once it detects MSX-MUSIC. That needs one of:

- **`fm_rom=/sd/msx/fmpac.rom` (recommended)**: puts the FM-BIOS in slot 2. Software that calls the FM-BIOS (R-Type etc.) plays FM too.
- **`fm_id=on`**: an empty slot 2 answers just the ID. For software that writes the ports itself; software that calls the BIOS hangs.

With neither set, software sees no MSX-MUSIC and plays its PSG/SCC music.

**FM-PAC cartridge**: selecting an FM-PAC image (64KB) as the cartridge makes BASIC's `_FMPAC` open the FM-PAC menu. Its 8KB SRAM lives in RAM only; saving it to the SD card isn't supported yet.

- Save states include the FM registers (saves from before 2026-11-12 still load; FM then starts silent).
- Output to an external SCC board (`scc_out=`) was removed on 2026-11-12.

---

## 5. Joystick Support

Wired per `hardware_guide_en.md`, joystick input is reflected through the same path real MSX hardware uses (the PSG's I/O ports, registers 14/15). Unmodified real-hardware game joystick-reading routines work as-is — no additional software configuration is needed. With no GPIO wiring, the joystick always reads as "nothing pressed," so keyboard-only play works fine too.

---

## Related Documentation

- `usage_guide_en.md` — the overall walkthrough from initial setup to boot
- `bluetooth_keyboard_en.md` — Bluetooth keyboards (Pico 2 W only)
- `extension_api_en.md` — the `msx` module's programmatic API
- `dev_guide_en.md` — developer steps for adding new config keys or menu items
