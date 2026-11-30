# Bluetooth Keyboards (Pico 2 W only)

Japanese version: [bluetooth_keyboard.md](bluetooth_keyboard.md)

On a Raspberry Pi **Pico 2 W**, Bluetooth keyboards (both BLE and Bluetooth Classic) can be used alongside the USB keyboard. The implementation is ported from the same author's PB-1000 emulator (PB-1000_emu_pico2), where it works.

> Checked on a real Pico 2 W on 2026-11-30: Bluetooth keyboards are recognised and type correctly, and Mega ROMs load. A plain Pico 2 has no radio and cannot use it.
>
> **Note**: when flashing a Pico 2 W that was used by another project (such as the PB-1000 emulator), also replace `boot.py` in its onboard flash with this project's `mp/boot.py` (flashing the firmware does not change `boot.py`). In the first hardware test the old `boot.py` left the clock below 250MHz and the frame rate dropped to about 40 FPS. Firmware from 2026-11-30 on also raises the clock at the start of `msx_app.run()`, so the frame rate no longer suffers, but `[CLK] 150 -> 250 MHz (boot.py did not raise it)` on the serial console means `boot.py` is out of date. The early pull-up on the HDMI bridge's CS (GP28) is only in `boot.py`.

## 1. Firmware

```bash
bash bldfrm_msx.sh pico2w      # → firmware/firmware_msx_pico2w.uf2
```

- Same wiring as the `pico2` target (LCD, SD, HDMI bridge, audio, joystick, and the USB keyboard on PIO-USB GP4/GP5). GP23/24/25/29, which the Pico 2 W's radio uses internally, are not used by this project's wiring.
- The USB keyboard keeps working. With both connected, their input is merged.
- The Pico 2 W board definition gives the onboard flash filesystem 2.5MB (3MB on the Pico 2). The Mega ROM XIP area is computed at run time as the space between the end of the firmware and the start of the filesystem, so it stays about 500KB, the same as on the Pico 2.

## 2. Usage

### Pairing (GUI+F7 → Bluetooth)

1. Open the menu with GUI+F7 and choose **Bluetooth** (shown only on firmware with Bluetooth).
2. Choose **Pair New Keyboard** and put the keyboard in pairing mode (usually: hold its connect key for about 3 seconds).
3. If a passkey (6 digits) or PIN (4 digits) appears, type it on that keyboard and press Enter.
4. "Paired: …" means it worked. ESC cancels at any time (the Bluetooth connection is given up while pairing, so press ESC on a USB keyboard; otherwise it times out after 3 minutes).

- Up to 4 keyboards are remembered in the Pico's flash (`/bt_keyboards.json`). After that, pressing a key on the keyboard reconnects it.
- One keyboard is connected at a time.
- A remembered keyboard can be forgotten with **Remove …** on the same screen.
- Keyboards that use a new address every time they are paired again (e.g. Logitech Pebble Keys 2 K380s) replace the older entry with the same name.

### msx.ini settings

| Key | Values | Default | Meaning |
| :--- | :--- | :--- | :--- |
| `bluetooth` | `on` / `off` | `on` | `off`: don't start Bluetooth at boot (pairing from the menu still starts it then) |
| `bt_pair_on_boot` | `on` / `off` | `off` | Open the pairing screen at boot, before the ROM selector. It closes when a remembered keyboard connects within 3 seconds or while the screen is open. For setups without a USB keyboard |

With no remembered keyboard and `bt_pair_on_boot=off`, Bluetooth is not started at boot (saving the radio and the memory).

## 3. How it works

| File | Role |
| :--- | :--- |
| `mp/bt_keyboard.py` | Finds, connects, pairs and reconnects BLE (HID over GATT) keyboards and manages the remembered-keyboard file; also follows the Classic side's state |
| `mp/msx_bt_menu.py` | The runtime menu's Bluetooth screen and the pairing screen |
| `src/modbt_sm.c` | `bt_sm` module: answers the Security Manager events MicroPython's BTstack binding leaves unanswered (Just Works / numeric comparison confirmation, passkey display) and reads/writes bonds |
| `src/modbt_classic.c` | `bt_classic` module: Bluetooth Classic HID host (inquiry, connection, link keys, HID report decoding) |
| `src/usb_host_core.c` | `usb_host_core_inject_report()` / `usb_host.inject_report()`: merges Bluetooth key input with the USB keyboard's report |

Key input reaches `usb_host` as the same 8-byte boot keyboard report a USB keyboard sends. `usb_host.get_hid_report()` (and `usb_host_core_get_hid_report()` in C) return both merged, so the game (`msx_keymap.apply_hid_report()`), every menu's key polling, and the GUI+F7/P/ESC hotkeys all take a Bluetooth keyboard without any change of their own. Merging ORs the modifiers and lists the USB keyboard's key codes first, then the Bluetooth keyboard's that aren't already there, up to 6.

Bluetooth starts after USB and before the ROM selector (`msx_app._start_bluetooth()`): PIO-USB places its program at the start of pio0's instruction memory, so it has to be initialized before the radio's PIO SPI driver. PIO-USB claims DMA channel 15 explicitly and the radio claims free channels, so they don't collide.

## 4. Memory

The Pico 2 W board definition uses about 45KB more static RAM (.bss) than the Pico 2: lwIP (WiFi's TCP/IP stack) about 27KB, BTstack about 14KB, the CYW43 driver about 3KB. As is, that left a GC heap of about 35KB and the link failed on MicroPython's linker-script floor (64KB). For the `pico2w` build only, two things are changed (section 0b of `src/msx/micropython_msx.cmake`):

1. **lwIP buffers cut to the minimum**: lwIP can't be left out — the WiFi module (`network_cyw43.c`) needs it and also brings up the CYW43 driver Bluetooth uses — but this emulator never uses WiFi, so lwIP gets its minimum configuration (`MEM_SIZE=1024`, `PBUF_POOL_SIZE=4`, …).
2. **GC heap floor lowered from 64KB to 40KB**: a generic MicroPython figure, not this project's real need. Since the modules were frozen ([memory_usage.md](memory_usage.md) §9.7 (Japanese)), about 68KB stayed free on the pico2 even after loading a cartridge; real steady-state use is about 12KB. The checkout's own linker script is not changed; a copy in the build folder has only the floor lowered.

Result (`__GcHeapEnd - __GcHeapStart` after linking):

| Firmware | Static RAM | GC heap |
| :--- | ---: | ---: |
| `pico2` (no Bluetooth) | 390,812 B | 65,892 B |
| `pico2w` (BLE + Classic) | 415,276 B | 41,428 B |

On real hardware on 2026-11-30 (Pico 2 W, BLE keyboard connected, `ANTADV.ROM`), 26,256 B were free after loading the cartridge, about 25KB were still free after a `gc.collect()` during play, and the frame rate was 59.8 FPS. The detailed figures are in [memory_usage.md](memory_usage.md) §10 (Japanese). The `mem:` at the end of the FPS line shows the free heap during play.

The GC heap is about 24KB smaller than on the `pico2`. The ROM load buffer and the SD/menu drawing buffers are static C memory and the Python modules are frozen, so little at run time uses much GC heap. The free space can be watched in the `log_mem()` lines on the serial console, such as `MEM after Bluetooth start: …` and `MEM after cart load: …`. If a `MemoryError` appears, there is room to save more, e.g. by leaving out Classic (`MSX_ENABLE_BT_CLASSIC` OFF in `micropython_msx.cmake`).

## 5. License

The Pico 2 W firmware links **BTstack** (Copyright (C) 2009 BlueKitchen GmbH, MicroPython's `lib/btstack`). BTstack's own license allows redistribution only for non-commercial purposes; Raspberry Pi Ltd additionally grants users of its products, including the Pico 2 W, a licence to use, modify and distribute BTstack with those products (pico-sdk `src/rp2_common/pico_btstack/LICENSE.RP`). The plain Pico 2 and RP2350-PiZero firmware do not include BTstack.
