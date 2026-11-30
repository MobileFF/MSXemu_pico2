# cart_bridge — Reading real ROM cartridges (KZ80-MSXCTRG + Pico 2)

[日本語](cart_bridge.md)

Firmware and a PC tool for reading your own MSX ROM cartridges with a second Raspberry Pi Pico 2 wired to the [KZ80-MSXCTRG](https://github.com/kuninet/KZ80-MSXCTRG) cartridge slot board (by KUNI-NET, MIT license).

- **Plan 1 (implemented)**: connect to a PC over USB and save a `.rom` file with `tools/cart_dump.py`. Copy it to the SD card and the emulator boots it as-is.
- **Plan 2**: connect to the emulator over UART; it dumps the cartridge, saves it to SD, then boots it (§4b, checked on real hardware 2026-11-30). Uses the same bridge firmware.

> **Note**: Only dump cartridges you own, for backup. ROM images are copyrighted — do not redistribute them. This repository contains no ROM images.

> **Status (2026-11-14)**: The firmware and PC tool have been checked on the host against simulated cartridges (plain 8/16/32/48KB, BASIC, ASCII8/ASCII16/Konami/Konami SCC at 128–512KB): detection, size and transferred data all match.
>
> **Real-hardware check (2026-11-20)**: with the §2.1b FXMA108 setup, Casio "Game Land" (plain 32KB) was dumped twice from SLOT-A with matching CRC32 and runs in the emulator. Plan 2 (reading straight from the emulator) and reading Mega ROM cartridges were also checked on real hardware on 2026-11-30.

## 1. Overview

```
[KZ80-MSXCTRG]                     [cart_bridge: Pico 2]               [emulator Pico 2]
 J2 (40P): D0-7, A0-15, 5V ─────── GP0-15 + 74HC595 (A8-A15)
 J4 (14P): RD/WR/MREQ/RESET ────── GP17, GP18, GP26, GP27
 J5 (14P): PA0/1/3/5/7 ─────────── GP22 (slot select)
 slot CLK  ←─────────────────────── GP19 (~3.58MHz, optional)
                                   GP20/21 UART1 ───────────────────── plan 2
                                   USB ─── PC (cart_dump.py)
```

## 2. Hardware

### 2.1 KZ80-MSXCTRG changes and settings

| Item | Change | Why |
|---|---|---|
| U1–U6 | **Replace 74HC with 74HCT** (139/153/32/00/00/74, all socketed) | The board runs at 5V; 74HC needs ≥3.5V for High, more than the Pico's 3.3V. HCT needs ≥2.0V |
| J4 RFSH (pin 11) | Tie to 5V | Slot selects are disabled while RFSH is low (U4C/U3A) |
| J4 M1 (pin 5), IORQ (pin 3) | Tie to 5V | Hold unused signals inactive |
| J5 PA0 (pin 1) | **Wire to GP22** (same line as PA1/3/5/7) | A latch in U5 (74HC00) keeps U2 (74HC153) disabled after reset, mapping every page to slot 0, until PA0 and PA1 are both Low (it mimics an MSX right after power-on). With PA0 stuck High the cartridge is never selected |
| J5 PA2/4/6 (pins 3/5/7) | Leave open | Pulled up to 5V by RN1 (10kΩ) on the board |
| J3 SLT-JP | Leave unconnected | A 1×5 header carrying SLT0/SLT2/SLT3 and more; not a slot-select jumper |
| JP1 INT_JP | Open | Selects the interrupt path; irrelevant for reading ROMs |
| JP2 WAIT | Open | Not used |

**Only SLOT-A (J1, slot 1) can be used.** SLOT-B (J7) is hard-wired to slot 2, which needs the even PA bits Low and the odd ones High; the current wiring drives them all from the single GP22 line and cannot select it.

### 2.1b Alternative: keep the 74HC parts and level-shift with an FXMA108

If you'd rather not remove the board's 74HC chips, translate to 5V **only the Pico outputs that feed those 74HC chips**, using an FXMA108 (onsemi 8-bit bidirectional level translator with automatic direction sensing).

| Signal | Path | Why |
|---|---|---|
| /RD, /WR, /MREQ, /RESET, CLK | Pico → **FXMA108** (A side 3.3V → B side 5V) → J4/J2 | /RD and /MREQ feed U1/U3, /RESET feeds U5, CLK feeds U6. /WR feeds no 74HC on the board, but goes through the same translator as the other control lines |
| A14, A15 | 74HC595 outputs (3.3V) → **FXMA108** (A5/A6 → B5/B6) → J2 | They also feed the board's U1/U2 (74HC), so they are translated to 5V |
| A0–A13 | direct from the Pico | Cartridge ROMs and mappers have TTL-level inputs; 3.3V reads as High |
| D0–D7 | direct to the Pico (**not through the FXMA108**) | see below |
| Slot select (PA0/1/3/5/7) | direct from GP22 (open drain) | The board's 10kΩ pull-ups give 5V; the FXMA108's B side must not have pull-up resistors |

- **FXMA108 wiring**: VCCA = Pico 3V3, VCCB = 5V. **Pull /OE up to 3V3 with 10kΩ and connect it to GP28**. The firmware drives it low once the bus pins are initialised, which matches the datasheet's recommended power-up sequence. Channels A0–A6 are used; A7 stays unused.
- **Why not on the data bus**: the FXMA108 holds each output with a weak keeper circuit (bus hold). To change direction, the other side must overpower it with about 750µA at 5V. Some old NMOS mask ROMs are only specified for about 400µA of high-level output current, so switching is not guaranteed. The datasheet also forbids pull-up/pull-down resistors on its I/Os. A direct connection works for the data bus: the cartridge's 5V outputs land on 5V-tolerant pins, and the Pico's 3.3V outputs read as High on the cartridge's TTL inputs.
- No board modification is needed with this setup (RFSH, M1 and IORQ still need tying to 5V).

### 2.2 Bridge board (Pico 2 + 74HC595)

- **74HC595** (**3.3V supply**, shift register): SER (pin 14) ← GP8 (the A0 line), SRCLK (pin 11) ← GP9 (the A1 line), RCLK (pin 12) ← GP16, /OE (pin 13) → GND, /SRCLR (pin 10) → 3V3, QA–QH (pins 15, 1–7) → A8–A15. QH' (pin 9) is unused.
  - Only when the high address byte changes, its 8 bits are shifted in (MSB first) over the A0 and A1 lines with /RD and /WR held high, then a pulse on GP16 copies them to the outputs. The cartridge ignores A0/A1 activity while /RD and /WR are high. In sequential reads the high byte changes once every 256 bytes, so the ~1µs shift barely affects speed.
  - The 595's inputs only ever see the Pico's 3.3V, so at a 3.3V supply a plain HC part stays within spec (HC runs from 2–6V). **Do not run it at 5V**: 3.3V inputs are then no longer guaranteed to read as High.
  - Its outputs are 3.3V. A8–A13 go only to the cartridge, so they connect directly. A14 and A15 also feed the board's 74HC parts: connect them directly with the §2.1 setup (74HCT reads 3.3V as High), or translate them to 5V on spare FXMA108 channels with the §2.1b setup.
  - 74HCT595 does not run below 4.5V, so it cannot be used at 3.3V. 74AHC595 and 74LVC595 (3.3V supply) work with the same wiring.
- **Pull-ups on D0–D7 (recommended)**: 10kΩ ×8 to 5V, so addresses with no cartridge read 0xFF, as on a real MSX. Dumping works without them (confirmed on real hardware), but the data lines float on empty pages and read differently each time, so `--probe` may report `unstable` and detection gets less reliable.
- **Power**: for plan 1, the Pico's VBUS (pin 40) is the +5V rail, so USB also powers the board and the cartridge. For plan 2, leave cart_bridge's USB unplugged and feed 5V into the +5V rail from outside (the emulator's VBUS works, see §4b; never connect USB and external 5V at the same time). RP2350 pins are 5V tolerant only while the Pico itself is powered, so **never power the board alone**. ±12V is not needed for reading ROMs.

### 2.3 Pin map (cart_bridge Pico 2)

| GP | Signal | Dir | Goes to |
|---|---|---|---|
| 0–7 | D0–D7 | bidir | J2 D0–D7 |
| 8–15 | A0–A7 | out | J2 A0–A7 (GP8 also drives the 595's SER, GP9 its SRCLK) |
| 16 | 595 RCLK | out | 74HC595 RCLK (pin 12) |
| 17 | /RD | out | J4 pin 1 |
| 18 | /WR | out | J4 pin 2 |
| 19 | CLK | out | J2 pin 8 (CLK), optional |
| 20 | UART1 TX | out | emulator RX (plan 2) |
| 21 | UART1 RX | in | emulator TX (plan 2) |
| 22 | slot select | open drain | J5 pins 1/2/4/6/8 (PA0/1/3/5/7) tied together. Low = pages 1–3 in slot 1 (SLOT-A; page 0 in slot 0), released = every page in slot 3 (nothing connected) |
| 26 | /MREQ | out | J4 pin 4 |
| 27 | /RESET | out | J4 pin 6 |
| 28 | translator /OE | out | FXMA108 option (§2.1b) only; low enables the translator |

GP26–28 double as ADC inputs and are **not 5V tolerant**, so only output-only signals (which never see 5V coming back) are assigned to them.

### 2.4 KZ80-MSXCTRG connectors (read from the REV2.1 schematic)

- **J2 SBC8080 BUS**: 1,3=VCC (+5V); 2,4=GND; 8=CLK; 9–16=D0–D7 (odd pins D0/D2/D4/D6, even pins D1/D3/D5/D7); 25–40=A0–A15 (odd pins A0/A2/…/A14, even pins A1/A3/…/A15)
- **J4 Z80 CTRL**: 1=/RD, 2=/WR, 3=/IORQ, 4=/MREQ, 5=/M1, 6=/RESET, 7=/BUSRQ, 8=/BUSAK, 9=/NMI, 10=/INT, 11=/RFSH, 12=/WAIT, 13=/HALT
- **J5 PPI PORT-A**: 1–8=PA0–PA7
- **J1 MSX SLOT-A / J7 MSX SLOT-B**: standard MSX slot pinout (4=/SLTSL, 12=/MREQ, 14=/RD, 15=/RESET, 26=A13, 41/43=GND, 45/47=+5V, …). J1's /SLTSL is U1's SLT1; J7's is hard-wired to SLT2
- **U5 latch**: two gates of U5 (74HC00) build U2's (74HC153) /E from /RESET and `PA0 OR PA1` (U3). During /RESET U2 is disabled (every page in slot 0); after reset it is enabled once PA0 and PA1 are both Low

This was read from the schematic image. **Check continuity with a meter before wiring.**

## 3. Build and flash

```
bash cart_bridge/build.sh        # → firmware/cart_bridge.uf2
```

Uses the same pico-sdk as the main firmware, `~/projects/micropython.msx/lib/pico-sdk` (override with `PICO_SDK_PATH`). Hold BOOTSEL while plugging in USB and copy `cart_bridge.uf2`.

## 4. Usage (plan 1: dump on a PC)

```
pip install pyserial
python3 tools/cart_dump.py /dev/ttyACM0 -o mygame.rom          # auto-detect
python3 tools/cart_dump.py /dev/ttyACM0 --cmd "HOLD 4000"      # for measuring (see below)
python3 tools/cart_dump.py /dev/ttyACM0 --probe                  # identify only
python3 tools/cart_dump.py /dev/ttyACM0 --mapper konamiscc -o x.rom  # force mapper
python3 tools/cart_dump.py /dev/ttyACM0 --peek 4000 64           # raw hex view
python3 tools/cart_dump.py /dev/ttyACM0 --timing 800 -o x.rom    # slower reads
```

### Step by step: from wiring to a dump (§2.1b FXMA108 setup)

**Parts**

- Raspberry Pi Pico 2, 74HC595 (DIP-16), FXMA108 (a breakout module is fine)
- 0.1µF ×3 (595, FXMA VCCA and VCCB), a bypass capacitor for the +5V rail (C4)
- 10kΩ ×1 (FXMA /OE pull-up), a 10kΩ ×8 resistor network (RN1, D0–D7 pull-ups, recommended)
- Sockets or cables for J2 (40P), J4 (14P) and J5
- Python 3 and pyserial on the PC (`pip install pyserial`)

**1. Prepare the KZ80 board**

1. Keep U1–U6 (74HC) as they are.
2. Tie J4 pins 3 (/IORQ), 5 (/M1) and 11 (/RFSH) to +5V. With /RFSH low no slot is selected and the cartridge cannot be read.
3. Leave J5 pins 3, 5 and 7 unconnected (pin 1 goes to GP22, see wiring step 6).
4. Leave J3 unconnected and JP1 (INT_JP) / JP2 (WAIT) open.
5. Insert the cartridge into SLOT-A (J1). SLOT-B (J7) cannot be used (see §2.1).

**2. Wire the bridge board** (in this order, so each part can be checked)

1. **Power and GND**
   - Use the Pico's VBUS (pin 40) as the +5V rail. Connect it to J2 **pins 1 and 3**, the FXMA's VCCB and RN1's common pin.
   - Connect the Pico's GND to J2 **pins 2 and 4**.
   - Connect the Pico's 3V3 (pin 36) to the 595's VCC (pin 16) and the FXMA's VCCA.
2. **Data**: GP0–7 directly to J2 pins 9–16 (D0–D7).
3. **Low address**: GP8–15 directly to J2 pins 25–32 (A0–A7).
4. **74HC595 (3.3V supply)**
   - SER (14) ← GP8, SRCLK (11) ← GP9, RCLK (12) ← GP16
   - /OE (13) to GND, /SRCLR (10) to 3V3
   - QA–QF (15, 1–5) → J2 pins 33–38 (A8–A13)
   - QG (6) / QH (7) → FXMA A5 / A6
5. **FXMA108 (A side 3.3V, B side 5V)**

   | Pico (A side) | FXMA | KZ80 (B side) |
   |---|---|---|
   | GP17 | A0 → B0 | J4-1 (/RD) |
   | GP18 | A1 → B1 | J4-2 (/WR) |
   | GP26 | A2 → B2 | J4-4 (/MREQ) |
   | GP27 | A3 → B3 | J4-6 (/RESET) |
   | GP19 | A4 → B4 | J2-8 (CLK) |
   | 595 QG | A5 → B5 | J2-39 (A14) |
   | 595 QH | A6 → B6 | J2-40 (A15) |

   - Connect /OE to GP28 with a 10kΩ pull-up to 3V3.
   - Do not put resistors on the B side.
6. **Slot select**: tie GP22 to J5 pins 1, 2, 4, 6 and 8 (PA0, PA1, PA3, PA5, PA7). **Without pin 1 (PA0) the cartridge is never selected** (see §2.1).

**3. Check with a meter before powering up**

- **No short between +5V and GND or between 3V3 and GND.** Also check that J2 pins 1/3 are +5V and pins 2/4 are GND.
- Every Pico pin reaches the KZ80 pin in the tables above. Counting J2's pins mirrored is a common mistake.

**4. Flash the firmware**

1. Start with the Pico 2 alone (not connected to the KZ80, or with the cartridge removed).
2. Hold BOOTSEL, plug in USB and copy `firmware/cart_bridge.uf2` to the drive that appears.
3. After the reboot it shows up as `/dev/ttyACM0` (COMx on Windows).

**5. Bring-up step by step**

**Always unplug USB before inserting or removing a cartridge.**

1. **Link check**: `python3 tools/cart_dump.py /dev/ttyACM0 --cmd INFO` should print something like `cart_bridge 1 slot=A rd_ns=500`.
2. **Read with no cartridge**: `--peek 4000 16` shows `FF`s if RN1 is fitted.
3. **Unplug USB, insert the cartridge into SLOT-A, plug USB back in and read**: `--peek 4000 16` should start with `41 42` ("AB"). For a BASIC cartridge use `--peek 8000 16`.
4. **Mapper and size**: `--probe`
5. **Dump**: `python3 tools/cart_dump.py /dev/ttyACM0 -o mygame.rom`
6. **Dump again and confirm the CRC32 matches.** If it does not, add `--timing 800` to slow the reads down.

**Troubleshooting**

- **Use `HOLD` for measurements**: `--cmd "HOLD 4000"` stops with /MREQ and /RD held low at that address (`--cmd "HOLD OFF"` releases it), so pins can be measured with a meter. Expected with `HOLD 4000`: J1-4 (/SLTSL), J1-12 (/MREQ) and J1-14 (/RD) at 0V; J1-6 (/RFSH), J1-15 (/RESET) and J1-25 (A14) at 5V; J1-45/47 at 5V; U5 pin 3 at 0V.
- **Every address reads the same value (`FF`, `FA`, …)**: the cartridge is not driving the bus. First check that J1-45/47 get +5V (J2 pins 1/3 = +5V, 2/4 = GND), then that J5-1 (PA0) is wired to GP22 and J4's /RFSH is tied to +5V.
- **The header reads `41 42` but 0x4000 and 0x6000 (or 0x8000 and 0xA000) are identical or mixed**: a poorly contacting address line (in the real case, 595 pin 5 = A13). It can measure fine while stopped with HOLD, yet float and follow a neighbouring line during sequential reads. Check continuity end to end, from the 595 or Pico pin through the connector to the matching J1 pin.
- **Shifted or corrupted bits**: D or A lines in the wrong order, or J2 counted mirrored. Compare `--peek` with the known start of a ROM.
- **`--probe` reports `unstable`**: the data lines float where there is no cartridge. D0–D7 pull-ups make it go away.
- **Battery-backed cartridges**: detection writes to bank registers, so pass `--mapper` to skip it.

Only use the images yourself; do not distribute them.

### Mapper auto-detection

After reset, the four 8KB windows at 0x4000–0xBFFF are recorded. Test values are then written to each mapper's bank register, in the order below, to see which window changes. Each test only uses an address that the mappers still in the running ignore.

| # | Write to | Window that changes | Result |
|---|---|---|---|
| 1 | 0x5000 | 0x4000 | Konami SCC |
| 2 | 0x8000 | 0x8000 | Konami (no SCC) |
| 3 | 0x6800 | 0x6000 only | ASCII8 (if 0x4000 also changes: ASCII16 that ignores A11) |
| 4 | 0x7000 | 0x8000 | ASCII16 |
| — | nothing changes | | plain (no banking) |

Size: bank numbers 0–255 are selected in turn and each bank's CRC is taken. Bank registers ignore their unused high bits, so the contents repeat; the repeat period gives the ROM size.

Plain ROMs are checked per 16KB page for presence and mirroring, and the image starts at 0x4000 (0x0000 for 48/64KB). A BASIC cartridge that exists only at 0x8000 becomes a 32KB image with 0x4000–0x7FFF filled with 0xFF, because the emulator maps plain ROMs from 0x4000.

**Not supported**: FM-PAC, R-Type, SRAM contents of battery-backed carts, disk interfaces and similar. Detection writes to bank registers, so for battery-backed cartridges pass `--mapper` to skip it.

## 4b. Usage (plan 2: boot straight from the emulator)

> **Status**: the emulator-side receiver was checked on a PC against a simulated cart_bridge, including CRC-mismatch resends (2026-11-20), and works on real hardware (2026-11-30).

The emulator sends `DUMP` to cart_bridge over UART, saves the image to `/sd/msx/cart/cart_<CRC32>.rom` on the SD card and boots it through the same path as any ROM on the card (the mapper is detected from the contents, as for SD files). Reading the same cartridge again keeps a single file.

**Wiring** (emulator Pico 2 to cart_bridge J6)

| Emulator | cart_bridge |
|---|---|
| GP0 (UART0 TX, pin 1) | J6-3 (RX = GP21) |
| GP1 (UART0 RX, pin 2) | J6-2 (TX = GP20) |
| GND | J6-1 (GND) |
| VBUS (pin 40, to share power) | the bridge board's +5V rail (cart_bridge Pico's VBUS) |

- 2,000,000 bps 8N1: 32KB takes under a second, a 512KB Mega ROM a few seconds.
- **Default `pico2` build only** (keyboard on PIO-USB GP4/5). The `pico2_nativeusb` build uses GP0/1 for its REPL.
- Power the emulator over USB and feed its VBUS to the bridge's +5V rail to run both from one USB cable. **Do not connect cart_bridge's own USB then**: joining the VBUS lines while cart_bridge is also on a PC's USB puts two 5V supplies against each other.
- Power off before inserting or removing a cartridge. Only SLOT-A works (see §2.1).

**Usage**

- **At boot**: put `cart=bridge` in `msx.ini`. The dump progress shows on screen and the game boots when it finishes; on failure an error is shown and the machine boots without a cartridge (MSX BASIC).
- **While running**: runtime menu (GUI+F7) → **Read Real Cartridge**. After dumping and loading, it resets into the game like Swap Cartridge (hidden in disk mode).
- Dumped carts stay in `/sd/msx/cart/`, so next time they can be booted with `cart=/sd/msx/cart/cart_xxxxxxxx.rom` or from the ROM selector.

**Troubleshooting**

- `cart_bridge not found (GP0/GP1)`: check TX/RX are not swapped, GND is connected and cart_bridge is powered. Confirming cart_bridge alone first with plan 1 (`--cmd INFO` from a PC) makes this easier.
- Stops mid-transfer (`timeout during transfer`): shorten the wires or improve the ground.
- Boots but does not run: the mapper detection may be wrong. Compare the emulator's serial `MAPPER DIAG:` line with `--probe` from a PC.

## 5. Protocol

The same protocol runs over USB CDC and UART1 (2,000,000 bps, 8N1). Commands are one ASCII line (newline-terminated); replies go back over the link the command came in on.

| Command | Reply |
|---|---|
| `INFO` | `OK cart_bridge <ver> slot=<A\|B> rd_ns=<n>` |
| `SLOT A` / `SLOT B` | `OK` (SLOT B selects slot 3, which nothing is connected to with the current wiring; see §2.1) |
| `RESET` | `OK` (pulses the cartridge's /RESET) |
| `TIMING <ns>` | `OK <ns>` (/RD and /WR low time, 100–20000, default 500) |
| `PEEK <hex addr> [len]` | lines `# AAAA: xx xx …`, then `OK` |
| `POKE <hex addr> <hex val>` | `OK` |
| `HOLD <hex addr>` / `HOLD OFF` | `OK AAAA=xx …` (for measuring: keeps /MREQ and /RD low; released by the next bus access or `HOLD OFF`) |
| `PROBE [mapper]` | `OK <mapper> <size>` |
| `DUMP [mapper]` | `OK <mapper> <size>`, then the binary transfer |

Lines starting with `#` are progress output; `ERR <reason>` is an error. `mapper` is `auto` (default), `plain`, `ascii8`, `ascii16`, `konami` or `konamiscc`.

### DUMP binary transfer

After the `OK` line, the image is sent in 4096-byte chunks:

```
bridge -> host:  'D' | len(u16 LE) | data[len] | crc32(u32 LE)
host -> bridge:  'A' (accept) / 'N' (resend) / 'X' (abort)
...
bridge -> host:  'E' | crc32 of the whole image (u32 LE)
```

- A chunk tagged `'U'` instead of `'D'` never read back the same twice (suspect contacts or timing). Its data can still be accepted.
- The bridge waits for an ACK after every chunk, so a slow receiver (e.g. SD writes) loses nothing. It aborts after 5 s without a reply.
- CRC32 is the zlib one (IEEE 802.3).

## 6. Source layout

| File | Contents |
|---|---|
| `cart_bridge/src/bus.c` | GPIO bus cycles (/MREQ, /RD, /WR, shifting the high address into the 595), slot select, CLK |
| `cart_bridge/src/dump.c` | Mapper detection, size detection, chunked transfer |
| `cart_bridge/src/link.c` | USB CDC and UART1 links |
| `cart_bridge/src/main.c` | Command handling |
| `tools/cart_dump.py` | PC-side tool |
