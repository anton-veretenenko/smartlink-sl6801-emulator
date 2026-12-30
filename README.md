# SL6801 Station

**QEMU-based emulator and reverse-engineering workbench for cheap YP3 /
SL6801 MP3 players.**

**English** · [Русский](README.ru.md)

> Public repository: `smartlink-sl6801-emulator`. The custom firmware is a
> separate project and is not part of this repository.
>
> The emulator does not ship the vendor firmware or mask ROM. You must dump
> them from your own player. See [Dumps you need](#dumps-you-need).

**Demos:** the same emulator running two stock builds — a touch player and a
keys-only player (GC9106 panel, 5-button keypad). The touch clip shows the
firmware PCM spectrum in the telemetry panel; the keys-only clip shows the
menu driven by the physical buttons with a track playing.

| Touch build: launcher → folder → `01_01.mp3` → volume | Keys-only build: home → Music → All songs → playback |
|---|---|
| ![Demo](assets/gifs/demo.gif) | ![Keys-only demo](assets/gifs/keys-only.gif) |

![Emulator GUI with SD card and system log](assets/screenshots/emulator-full.png)

## What this is

This project is about a family of inexpensive Chinese MP3 players sold as
**Jointbees**, **SMTLINK** or **YP3** (云P3). They use a Smartlink **SL6801**
SoC with a 128×160 colour screen, a microSD slot, an internal audio codec and
built-in Bluetooth. Two stock builds exist: a **touch** player
(CST726/CST816D panel) and a **keys-only** player (GC9106 panel, 5-button
keypad). The stock firmware shows a version like `YP3 2.0.43`.

There is no public datasheet, SDK or register reference for the chip. This
repository contains the **emulator** that makes the stock firmware
observable: it boots the original image, feeds it touch/keys, captures the
screen and audio, and exposes the hardware state. The custom firmware is
developed separately and is not published here.

## The device

| Item | Value |
|---|---|
| SoC | Smartlink **SL6801** (Shenzhen Shenju / 云P3; package marked `Jointbees MP3`) |
| Core | ARM Cortex-M4F class, Thumb-2, VFP |
| Mask ROM | ~0x5C000 bytes at `0x00000000` |
| SRAM | `0x00800000` window, 512 KiB class |
| Flash | 2 MiB SPI NOR (Puya P25Q16 class), XIP at `0x00C00000` |
| Display | 128×160 RGB565, SPI/DBI + DMA, GC9106/ST7735S-class controller |
| Touch | CST726 / CST816D, I²C (touch build); none on the keys-only build |
| Storage | microSD over SDIO, FAT32/exFAT |
| Audio | Internal KADC/DAC, DMA, external amplifier |
| Keys | 5-button ADC ladder (`M` VOL+ / `Vol` VOL− / `Back`, `Forward` UP / `Backward` DOWN) + PMU power (`Select`, long press = screen off) |
| Bluetooth | On-die radio, vendor Classic+LE host stack |
| USB | `301A:2801` card reader, `301A:2800` ROM bootloader |

More detail: [`docs/HARDWARE.md`](docs/HARDWARE.md).

## How it works

### Boot chain

```
mask ROM (0x00000000)
  └─ HLKJ bootloader (RAM 0x00804C00, entry 0x00820001)
       └─ FIRM image (XIP 0x00C00000..)
            ├─ FIRM header + partition table
            ├─ RAM block (0x1000 bytes → 0x00804C00)
            └─ XIP application (stock UI, media, Bluetooth, codecs)
```

The bootloader checks the `HLKJ`/`CONFIG` headers and CRC16, then jumps into
the XIP image. The stock firmware is one monolith: UI, media and Bluetooth
code are interleaved; there is no separate SDK partition.

### Emulator

`emulator/qemu/smartlink_sl6801.c` models the SoC: CPU and SRAM (including
CPU1 gate control and SRAM ownership/conflict instrumentation), SPI NOR with
write-enable latch, LCD controller and DCS stream, touch, SD/MMC with a card
busy window and protocol trace, audio DMA/codec/PCM tap, key ADC and GPIO
pads, PMU/CPLD, RTC, clock gates, USB 2.0 full-speed device controller with
an emulated PC host (BOT/SCSI card reader), and the on-die Bluetooth RF /
baseband register windows with an HLE virtual-headset bridge. The GUI
(`emulator/gui`) serves the live framebuffer, injects touch and keys, exposes
hardware switches (battery, charging, headphones, backlight, USB host, SD
card), records audio/video and captures screenshots.  `-icount freq=<Hz>`
runs the guest at a configurable wall-clock-limited instruction rate.

The stock firmware is **not modified on disk**. The emulator applies a few
volatile patches at boot (ViewTask/context-2 wakeups, DSP write stubs) so
the original dump can run in a single-core model; custom firmware images
are detected and skip the stock patches. The dump stays intact.

## Dumps you need

The public build ships **no vendor images**. You need two files from a
player you own:

| File | Size | What it is |
|---|---:|---|
| `dump.bin` | `2,097,152` (2 MiB) | SPI NOR flash image: bootloader + FIRM + UI/assets |
| `rom.bin` | `376,832` (`0x5C000`) | internal mask ROM (`0x00000000..0x005BFFF`) |

`bank_00400000.bin` is **not required**. The known dump is all zeroes and
belongs to the context-2 setup that this single-core model does not use.

### Dump with smartlink_flash

The tool is a fork of [`smartlink_flash`](https://github.com/ilyakurdyukov/smartlink_flash)
by **Ilya Kurdyukov**; the fork adds USB timeouts/retries and the chunked
helpers. Clone [`anton-veretenenko/smartlink_flash`](https://github.com/anton-veretenenko/smartlink_flash):

```bash
git clone https://github.com/anton-veretenenko/smartlink_flash
cd smartlink_flash
make
```

`main` already includes the USB timeout/retry fixes and the chunked helpers
(`dump_chunks.py`, `flash_ranges.py`, `verify_flash.py`) that help when the
bootloader drops out mid-transfer or a read comes back short.

Put the player into bootloader mode (power off, hold the boot key, plug USB;
the device enumerates as `301A:2800`, `SMTLINK DEVICE 2.00`), then:

#### Flash: use the chunked dumper

The bootloader stops answering after roughly 30 commands, while `read_flash`
for 2 MiB needs 512+. `dump_chunks.py` reads 64 KiB chunks, waits between
them, retries a chunk up to 8 times and resets the USB link when it stalls.
Progress is written next to the output file, so a re-run resumes where it
stopped (`--restart` forces a clean start).

```bash
# whole 2 MiB SPI NOR (stock firmware) — recommended
sudo python3 dump_chunks.py --out dump.bin --start 0 --end 0x200000

# optional: compare against a known-good image and report per-partition diff
sudo python3 dump_chunks.py --out dump.bin --start 0 --end 0x200000 \
    --compare verify_dump.bin

# quick one-shot alternative; fine only if your unit survives 512 commands
sudo ./smtlink_dump init flash_id read_flash 0 2M dump.bin
```

The script does the waiting, chunk limiting, USB reset and retries for you —
you do not need to run `smtlink_dump` by hand for the flash. Tune it with
`--retries 8` (attempts per chunk), `--wait 60` (seconds to wait for the
device), `--timeout 180` (per `smtlink_dump` run), `--usb-timeout 5000`
(USB command timeout inside the tool, ms) and `--delay 1.0` (pause between
chunks). If it stops halfway, just run the same command again.

Check an existing dump against the chip without writing anything:

```bash
sudo python3 verify_flash.py --dump dump.bin --start 0 --end 0x200000
```

#### Mask ROM: one `read_mem` is enough

`rom.bin` is only `0x5C000` bytes, so it fits in a single payload read:

```bash
sudo ./smtlink_dump init read_mem 0 0x5C000 rom.bin
```

In card-reader mode (`301A:2801`) do **not** use `init`; `read_mem` usually
works directly:

```bash
sudo ./smtlink_dump --id 301a:2801 read_mem 0 0x5C000 rom.bin
```

Verify:

```bash
ls -l dump.bin rom.bin
# dump.bin: 2097152
# rom.bin:   376832
```

The emulator validates `dump.bin` (`HLKJ` header, CRC16) and checks the ROM
size. Do not commit or redistribute the dumps.

### First run

Without dumps the GUI opens a **Bring your own dump** dialog with two file
rows and a drop zone:

![Dump picker](assets/screenshots/dump-picker.png)

You can:

- click `dump.bin` / `rom.bin` and choose the files;
- **drag & drop** both files onto the dialog (or onto the main window);
- press `START EMULATOR` when both rows show `READY`.

The files are copied to the emulator's data directory and reused on the
next start. `LATER` closes the dialog without starting.

## Technology stack

| Layer | Used |
|---|---|
| Emulation | **QEMU** 8.2 with a custom `smartlink-sl6801` machine |
| GUI | Python HTTP server + vanilla JS/CSS, WebAudio/VU, canvas |
| Desktop bundle | **Electron** + **PyInstaller** + AppImage |
| RE | **Ghidra** 12.2 + forked **OGhidraMCP** HTTP server |
| Dumping | forked **smartlink_flash** (USB boot ROM) |
| Build/release | GNU Make, PyInstaller, Electron, `mksquashfs`, `appimagetool` |

The stock firmware itself is built on FreeRTOS and LVGL 8 and uses FatFs, as
observed in the dump. None of that vendor code is redistributed here.

## AI-first reverse engineering

The chip has no documentation. The emulator was built by an AI agent
driving Ghidra through MCP, with the human reviewing evidence:

- Ghidra 12.2 and a forked **OGhidraMCP** server with endpoints for
  decompilation, disassembly, function/data creation, labels, comments,
  variables, data types, call graph, byte search, bookmarks, batch edits,
  undo/redo and `save_program`.
- The loop: hypothesis → MCP query → decompile/disassemble → change the
  emulator → screenshot/test → document the address and the evidence.
- Destructive operations (`undefine`, `delete_function`, `overwrite`) need
  `confirm`, a reason and concrete evidence; rules are in
  [`docs/REVERSE-ENGINEERING.md`](docs/REVERSE-ENGINEERING.md).

Numbers from the analysis:

- ~**3,900** functions in the Ghidra database;
- **22** `step-*.md` analysis phases plus the M0–M7 emulator stages;
- **18** additional MCP endpoints added to the Ghidra plugin fork;
- several hundred decompile/disassemble/xref queries (the exact session
  count was not logged; instrumentation is planned).

The work also required two tool forks: `smartlink_flash` (dumping) and
`OGhidraMCP` (function/data creation, undo, batch and save). The emulator
applies volatile patches to the loaded stock image (ViewTask/context-2
wakeups, DSP stubs), never to the dump on disk.

### Forks

- [`anton-veretenenko/qemu`](https://github.com/anton-veretenenko/qemu) —
  branch `sl6801-machine`, based on QEMU `v8.2.2`; adds
  `hw/arm/smartlink_{sl6801,audio,sd}.c` and the Kconfig/meson wiring.
- [`anton-veretenenko/smartlink_flash`](https://github.com/anton-veretenenko/smartlink_flash)
- [`anton-veretenenko/OGhidra`](https://github.com/anton-veretenenko/OGhidra)
  (branches `feat/create-function-save-program`,
  `feat/disasm-data-undo-batch`)

## Problems we ran into

- **No datasheet, SDK or register map.** The mask ROM is effectively the
  datasheet; nothing can be looked up.
- **Opaque boot contract.** FIRM header, CRC16, a 4 KiB RAM block, XIP split
  and a bootloader that copies only part of the image.
- **Context-2 / CPU1.** The stock UI/page code runs on a second context that
  is not modelled; several wakeups had to be reproduced locally.
- **Audio path.** DMA descriptors, codec registers, DSP stubs and a PCM tap;
  without them playback stalls at 75 % or gives silence.
- **Buttons.** A key-ADC ladder plus a PMU power key; the page manager
  deadlocks if a local “space available” wakeup is missing.
- **Bluetooth.** The vendor stack is large, interleaved with UI code and
  talks to an on-die controller through a proprietary register window.  An
  HLE bridge at the HCI/ACL boundary and a baseband/IRQ26 register model
  make discovery, pairing, A2DP playback and AVRCP testable without an RF
  front end.
- **Legal boundaries.** The stock ROM, firmware and assets are proprietary;
  they are not part of the public repository.

## Screenshots

| | |
|---|---|
| ![Emulator GUI](assets/screenshots/emulator-full.png) | ![Dump picker](assets/screenshots/dump-picker.png) |
| Emulator GUI: Hardware Bay, stock firmware, SD card, expanded log | First-run dump picker |
| ![Welcome](assets/screenshots/stock-welcome.png) | ![Launcher](assets/screenshots/stock-launcher.png) |
| Boot welcome | Stock launcher |
| ![Folder](assets/screenshots/stock-folder.png) | ![Player](assets/screenshots/stock-player.png) |
| SD folder browser | Stock player |
| ![Volume](assets/screenshots/stock-volume.png) | ![Settings](assets/screenshots/stock-settings.png) |
| Volume OSD | Stock settings (Language, Bluetooth, Date & time) |

### Hardware photos

| | |
|---|---|
| ![Board top](assets/photos/board-top.jpg) | ![SoC](assets/photos/board-soc.jpg) |
| Board, component side | SoC, crystal and connectors |
| ![Board back](assets/photos/board-back.jpg) | |
| Board, back side | |

## Build and run

```bash
./gui                         # development server + QEMU
./gui --port 8793 --no-open
```

Build the AppImage — two options:

```bash
# A. Docker (recommended): reproducible Ubuntu 20.04 build, one command
./emulator/standalone/docker/build.sh

# B. native: the same scripts on the host
./emulator/standalone/build.sh
./emulator/standalone/appimage/build_appimage.sh
```

The first build downloads QEMU 8.2.2 (~124 MB), Electron 45.2.3 (~100 MB)
and appimagetool (~10 MB); they are cached under `emulator/qemu/work/` and
`emulator/standalone/.cache/`. Exact URLs, cache paths and the environment
variables for using local copies are in [`docs/BUILD.md`](docs/BUILD.md).

Public AppImage builds **do not** include dumps by default. For a personal
build with your dumps embedded:

```bash
SL6801_BUNDLE_DUMPS=1 ./emulator/standalone/build.sh
```

Keep such a personal image private. See
[`docs/BUILD.md`](docs/BUILD.md).

## Legal

- This is an independent research project. It is **not affiliated with**
  Shenzhen Shenju, Smartlink, Jointbees or any player vendor.
- The repository contains **our** code, notes, screenshots and photos only.
  It does not contain the vendor mask ROM, stock firmware, extracted codec
  blobs, fonts, images or music.
- Users must dump firmware/ROM from their own devices and keep those files
  private.
- “YP3”, “云P3”, “Smartlink”, “Jointbees” and other names are trademarks of
  their respective owners.
- See [`docs/LEGAL.md`](docs/LEGAL.md) and [`NOTICE.md`](NOTICE.md).

## License

- Code: **Apache-2.0** — see [`LICENSE`](LICENSE), **except** the QEMU
  machine sources in `emulator/qemu/smartlink_*.c`, which are
  **GPL-2.0** (derived from QEMU) — see [`NOTICE.md`](NOTICE.md).
- Documentation and screenshots: **CC BY 4.0** — see
  [`LICENSE-docs`](LICENSE-docs).
- Third-party components keep their own licenses; see [`NOTICE.md`](NOTICE.md).

The screenshots show the stock firmware interface for interoperability and
documentation; no vendor firmware or ROM is distributed.
