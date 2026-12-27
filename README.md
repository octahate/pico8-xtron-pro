# PICO-8 Emulator for Ovobot Xtron Pro

A native, bare-metal **PICO-8 fantasy console emulator** for the **Ovobot Xtron Pro** (STM32F412RE @ 84 MHz, 512 KB flash, 256 KB SRAM, 16 MB external W25Q128 SPI flash, 160×128 ST7735 LCD).

## Features
- **Real `z8lua` PICO-8 VM (`-O3`):** Full PICO-8 Lua syntax, 16.16 fixed-point `fix32` math, exact trig lookup tables, unary `@`/`%`/`$` peek operators, deletion-safe `all()`/`foreach()`, and a custom **180 KB heap guard** with automatic emergency GC (zero stack-collision freezes).
- **Exact 1:1 `128×128` 16-Color Display:** Centered on the 160×128 ST7735 LCD via ping-pong **DMA2 Stream 3** strips (reuses a tiny 5 KB strip buffer → ~205 KB free SRAM for Lua!).
- **4-Channel PICO-8 Audio Synthesizer:** 11,025 Hz integer mixer (`TIM2` ISR) driving a 32.8 kHz 8-bit PWM DAC (`TIM1_CH1` on `PA_8`) with all 8 PICO-8 waveforms, 7 note effects (slide, vibrato, drop, fade-in/out, fast/slow arpeggio), and 4-channel `music()` sequencer.
- **Safe Multi-Cart Flash Store (`P8CART01`, tag `0x6D`):** Stores up to 63 PICO-8 carts in the unused 64 KB blocks of the 16 MB W25Q128 SPI flash while strictly respecting the Ovobot FTL — **never** touches your Xtron Pro apps, Arduboy FX (`0xAB`), or Game Boy (`0x6B`/`0x6C`) blocks.
- **Persistent `cartdata()` / `dget()` / `dset()` Saves (`P8SAVE01`, tag `0x6E`):** Append-only 256-byte save slots persisted safely across reboots and cart re-uploads.
- **Zero-Dependency USB CDC Uploader:** Decodes `.p8` text carts, `.p8.png` steganographic carts (`:c:` & `pxa` decompression), and recursive `#include` multi-file projects at ~180–215 KB/s on macOS and Linux.
- **Hardware Polish:** 5-level PWM backlight, 4-level volume (`OFF`/`LOW`/`MED`/`HIGH`), `SWAP OX`, live FPS HUD, wrap-around menus, and `VREFINT` low-battery red LED pulse.

## Quick Start

### 1. Flash Firmware
1. Double-tap reset (or hold `<` while powering on) so the Xtron Pro mounts as `XTRON`.
2. Copy [`release/pico8_xtron.uf2`](release/pico8_xtron.uf2) onto the `XTRON` drive (on macOS: `cp -X release/pico8_xtron.uf2 /Volumes/XTRON/`).

### 2. Upload PICO-8 Carts (`.p8` or `.p8.png`)
Drop any `.p8` or `.p8.png` carts into [`carts/`](carts/) (8 curated classics are included, including **Celeste Classic**, **Celeste Classic 2**, **Jelpi**, **Picohot**, **Hug Arena**, **Pico Tetris**, **Minesweeper**, and **Othello**):
1. On the Xtron Pro, press **`|||`** → **`USB UPLOAD`** (wait for **`USB READY`**).
2. Run the uploader from your computer:
   ```bash
   python3 tools/upload_p8_carts.py --dry-run   # inspect free flash space first
   python3 tools/upload_p8_carts.py             # upload all carts in carts/
   ```
3. Press **`|||`** on the Xtron Pro to return to the cart launcher and play!

## Controls
| Xtron Pro | PICO-8 |
|---|---|
| **D-Pad** | Left / Right / Up / Down (`btn 0..3`) |
| **A** | `🅾️` (`btn 4`, swappable via `SWAP OX`) |
| **B** | `❎` (`btn 5`, swappable via `SWAP OX`) |
| **`\|\|\|`** | Pause / Settings / USB Upload |

## Building from Source
Requires `arm-none-eabi-gcc`, `cmake`, `ninja`, and Python 3:
```bash
./build_xtron.sh
```
Output UF2 is written to `release/pico8_xtron.uf2`.

## Credits
- [`samhocevar/z8lua`](https://github.com/samhocevar/z8lua) for the PICO-8 Lua VM and 16.16 `fix32` implementation.
- CODAL (`codal-core`, `codal-stm32`, `codal-xtron`) for STM32F412 startup and USB CDC base.
