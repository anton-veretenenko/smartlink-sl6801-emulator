## 0.75.0 — 2026-12-17

SD protocol tracing and card-busy write modeling.

### Added

- SD protocol trace output can be written to a file with
  `SL6801_SD_TRACE_FILE=<path>` (enables tracing by itself).  Register reads
  include their values, commands include the full CMD word with
  `RINTSTS`/`IDSTS`, responses include `RESP0..3`, IDMAC descriptors show
  `des0..des3`, and block reads/writes log `sd-data:` headers
  (`SL6801_SD_TRACE_DATA=1` adds the full 512-byte hex dump).
- The SD model now models the card write busy/programming window
  (`SL6801_SD_WRITE_BUSY_MS`, default 5 ms): `CMD13` reports state
  Programming (7) with `READY_FOR_DATA=0` while busy, then TRAN/READY; other
  commands during busy time out with `RTO`.  `ACD` is kept as an optional
  legacy latch for stock firmware compatibility.

### Fixed

- SD writes no longer look complete as soon as `DTO` is raised while the card
  is still busy programming.  Firmware and emulator now follow the SD busy /
  `CMD13` `READY_FOR_DATA` model; the write/readback/CRC test passes on
  FAT32, FAT16 and exFAT without depending on optional `ACD`.

## 0.74.0 — 2026-12-16

Clock gates now actually gate modeled peripherals.

### Added

- The RCC clock-gate ACK/REQ bits (`0x40080060..0x40080078`) now control
  whether a modeled peripheral is clocked.  A gate is on only when both its
  REQ and ACK bits are set; a machine reset clears all gates.
- While the KADC gate (`0x54`) is off, KADC reads return `0` and writes are
  ignored.  This reproduces a hardware failure where an image omitted the
  gate enable (`KADC 0x000`, NEXT always ON); enabling gate `0x54` restores
  the normal key-ADC values.  QOM `kadc-raw-*` injection still works normally once the
  guest enables the gate.
- The DMA/LCD-DMA (`0x21`), PWM/backlight (`0x44`) and LCDC (`0x5C`) blocks
  follow the same gate rule.  The stock touch UI and a key-ADC test image
  with the gate enabled still boot in the emulator.

## 0.73.0 — 2026-12-15

CPLD board-glue register model for RMW and PMU/busy handshakes.

### Added

- CPLD `0x40085000` block (except PMU/RTC bridge registers) now stores
  read/write state, so stock read-modify-write code sees previous values
  (`0xA4`, `0x90`, `0x98` voltage fields, ...).
- `CPLD +0x98` is modeled as command/status: writing control bit16/bit19
  starts a short busy period and only then exposes the corresponding
  read-only ready bit25/29; voltage-select low fields are preserved.
- CPLD read accesses are included in `trace-mmio=on` logs.

## 0.72.0 — 2026-12-07

Panel power/protocol state machine and debug visibility.

### Added

- The LCD console no longer draws the synthetic WELCOME screen by
  default.  The glass stays black until the guest releases the panel from
  reset and initializes it, matching real hardware.  Pass
  `panel-welcome=on` to the machine to restore the old bring-up screen.
- GC9106 power state is tracked: the stock `AF 80` sequence enables the
  panel/booster (`AF` carries `0x80` as its parameter, it is not a
  separate `0x80` command).  `SWRESET`, `SLPOUT`/`SLPIN`,
  `DISPON`/`DISPOFF`, `RAMWR` and the CASET/RASET window are tracked
  independently.
- The visible surface is gated by `panel-visible` (awake, display on,
  booster enabled for GC9106, backlight on).  An incomplete init sequence
  now stays dark/off-colour instead of silently showing a frame.
- New QOM properties for debugging: `panel-visible`, `panel-sleep`,
  `panel-display-on`, `panel-powered`, `panel-power`,
  `panel-last-command`, `panel-command-count`, `panel-ramwr`,
  `panel-x0/x1/y0/y1` and `panel-trace`.  With `panel-trace=on` every DCS
  command/parameter is logged with the panel state and guest PC.
- LCD DMA channel 1 (`0x40001040`) is tracked as a prerequisite for panel
  commands.  DCS traffic that arrives before the stock
  `0x002891a0`/`0x31000000` route is programmed is dropped and counted,
  so an init-order bug can no longer hide behind a permissive panel
  model.  New properties: `panel-dma-order-ok`, `panel-dma-dropped`,
  `lcd-dma-configured`, `lcd-dma-started`.
- Verified with three images: an image that configures DMA after
  `gc9106_lcd_init()` stays off (`visible=false`, `order-ok=false`,
  `dropped=22`); an image that configures DMA before the init stream shows
  the red fill; the stock UI shows normally with `order-ok=true`.
- Touch stock (ST7735S) still boots with the new guard: the UI comes up,
  `panel-visible=true`, `panel-dma-order-ok=true`, `panel-dma-dropped=0`,
  backlight 100, and the CST816D probe reports `0xb5`/`0x0001`.

### Fixed

- The emulator and the test image now agree on the GC9106 init stream:
  `AF 80` is one command with its parameter, not `AF` followed by a
  separate `0x80` command.

## 0.71.0 — 2026-12-05

Panel init/backlight gating in the LCD model.

### Added

- `SLPOUT`/`SLPIN`/`DISPON`/`DISPOFF` are tracked.  With the display off or
  asleep the surface is filled with the panel's off colour (GC9106: white,
  ST7735S: black), which reproduces the stock short/long power screen.
- The visible surface is forced black while the guest backlight (PWM3) is
  off; a UI rendered with the backlight off no longer produces a false
  positive in emulator screenshots.
- A custom test image still renders with the gate, so its panel init and
  backlight sequence is correct in the model.

### Known gaps

- Gamma, `INVON` application and `MADCTL` `MV/MX/MY` are still not applied
  (the visible window is treated as the glass; the driver handles
  orientation), and panel power/reset, timing and dirty rects are not
  modelled.

# Changelog

All notable changes to the SL6801 emulator. Versions before `0.66.0` were
internal development builds.

## 0.70.0 — 2026-12-05

Real panel RAM, colour order and visible-window offset in the LCD model.

### Added

- `SL6801_PANEL=st7735s|gc9106` selects the controller RAM and glass
  window: ST7735S is 132×162 with the visible area at `(2,1)`, GC9106 is
  130×160 at `(2,0)`.  The default stays 128×160 at `(0,0)`.
- DCS `MADCTL` (BGR) is decoded and XORed with the panel's native BGR
  order; `INVON`/`INVOFF` are tracked as state (the stock init sequences
  show a non-inverted picture, so inversion is not applied).
- The band DMA writes into the controller RAM; the visible window is
  copied to `0x50000000` and the display surface, so the panel's 2-pixel
  column offset is reproduced instead of being clipped.
- Panel state and RAM are cleared by the machine reset callback, so
  repeated runs start from a defined state.

### Fixed

- The touch stock running on a GC9106 board now renders the same swapped
  red/blue picture in the emulator as on hardware; the keys-only stock
  and the touch stock on its native ST7735S panel keep their correct
  colours.
- Verified that clearing `MADCTL` BGR and adding `+2` to the blit
  source's x0 makes the touch UI pixel-identical to the reference.

## 0.69.0 — 2026-12-04

Keys-only stock firmware: the Input Console now drives its menu with the
real button ladder.

### Added

- `runner.py` recognises the keys-only dump (FIRM size `0x194DE8`) and maps
  UP/RIGHT to KADC `0x0020`, DOWN/LEFT to `0x0504`, BACK/MENU to `0x0700`.
- OK is a short POWER press on this build (SELECT), matching the physical
  Power/Select button.
- DSP write stubs at RAM `0x815008`/`0x8150DC` for the keys-only build. The
  decoder no longer waits 10000 times per block: opening a track now streams
  PCM (~160 KB/s) and the player time advances.
- Keys-only demo GIF next to the touch demo in the public README
  (`assets/gifs/keys-only.gif`): home → Music → All songs → playback.

### Fixed

- SELECT opens the highlighted menu row and the player; BACK returns to the
  previous page on the keys-only stock firmware.
- Keys-only audio playback works: `Testtone.wav` from the SD card produces a
  growing PCM stream; SELECT toggles pause/resume.

## 0.68.0 — 2026-12-04

The keys-only SL6801 stock firmware (no touchscreen, GC9106 panel, 5-button
keypad) now boots to its home screen.

### Added

- Firmware profiles selected by a 32-bit FNV-1a hash of the XIP code block
  at `0xC0F000`: the touch build (CST726 + ST7735S) and the keys-only build
  (GC9106, ADC key ladder). Unknown images get no patches.
- Keys-only runtime patches: local ViewTask creation, queue wake-up for the
  remote-notify byte at `+0x29`, shared RTOS mailbox helpers, and a one-shot
  HLE that initialises the view and creates page 1.
- LCD channel-1 DMA status (`0x40001064`) and IRQ modelling, so the firmware
  flushes every 40-line band instead of only the status bar; the keys-only
  build splits a band into 0x1000/0x800-byte chunks, which are fed to the
  panel cursor as bytes (the touch build keeps the whole-window path).

### Fixed

- The keys-only ViewTask no longer trips the watchdog
  (`task 1 (ViewTask)is dead`).
- GC9106 panel init completes: the channel-1 status read reports idle/done.

## 0.67.0 — 2026-12-04

Input Console VOL+/VOL− now controls the real firmware volume, and the
Hardware Bay slider follows the same firmware source of truth.

### Added

- VOL+/VOL− key injection through the real KADC key ladder: raw `0x0200`
  and `0x0300` produce keycodes `0x20`/`0x36`, show the firmware OSD on the
  right side of the LCD, and change the firmware manager by ±5.
- `runner.py` reads the live player byte at `*(0x81CB5C)+0x7AB0`, or the
  manager at `0x81BBA8+0x2C` when no player is open, so VOL keys and OSD
  move the Hardware Bay slider on the home screen too.

### Fixed

- The Hardware Bay volume slider now reconciles the firmware manager with
  real VOL key pulses instead of only writing QOM `audio-volume`, so the
  value no longer jumps back after the next physical volume key.
- Volume keys release to the SD card-detect level (`0x0F00`) when a card is
  attached, instead of accidentally unmounting it with `0x0FFF`.

## 0.66.1 — 2026-11-17

Fixed the PCM tap so streamed audio sounds like the real codec instead of
clicks and a shifted pitch.

- `smartlink_audio.c`: the 8 ms tick no longer pads the last chunk of a
  4 KiB wave block with zeros (the padding added 12 % silence and a phase
  jump per block).
- `smartlink_sl6801.c`: DMA completion for the codec port is paced at
  192000 B/s (48 kHz stereo S16, the rate the codec runs at) instead of
  176400 B/s (44.1 kHz), which made every block underrun by ~8 %.

## 0.66.0 — 2026-11-16

First public release. The emulator ships **without** vendor images: you bring
your own `dump.bin` (2 MiB SPI NOR) and `rom.bin` (`0x5C000` mask ROM).

### Added

- Bring-your-own-dump mode: first-run dialog with two file rows, drag & drop,
  `START EMULATOR` when both files are ready; uploads are stored in the
  emulator data directory and reused on the next start.
  `GET /api/dumps` reports the state, `POST /api/firmware` accepts either
  image (2 MiB → flash, `0x5C000` → mask ROM).
- `SL6801_BUNDLE_DUMPS=1` build flag for a personal image with dumps
  embedded (such an image must not be published).
- Stock UI screenshots and a demo GIF (launcher → folder → player → volume)
  with the firmware PCM spectrum, plus board photos.
- English and Russian README with a language switcher.

### Changed

- Non-stock images (custom firmware, vendor variants) now boot **as-is**
  instead of failing after a 60 s wait for the stock ViewTask/context-2
  patch. The stock patch is skipped for our own build, and a 15 s grace
  period is used for unknown images; the hard error remains only when QEMU
  is alive but renders no frame.
- The QEMU machine is published as a branch on
  [`anton-veretenenko/qemu`](https://github.com/anton-veretenenko/qemu)
  (`sl6801-machine`, based on `v8.2.2`); the in-repo patch is regenerated
  from a pristine tree and now includes `smartlink_audio.c` and
  `smartlink_sd.c`.

### Fixed

- `regen_qemu_patch.sh` no longer drops the audio/SD sources from the patch.
- `build_dump.sh` refuses to overwrite the pristine stock dump
  (`smartlink_flash/dump.bin`); custom images go to `port/firmware/build/`.
- Unknown-image startup no longer leaves the GUI stuck in `BOOTING`.

### Known issues

- No vendor firmware, mask ROM or codec blobs are included; dump your own
  device.
- Bluetooth controller emulation is incomplete.
- The AppImage needs FUSE; use `--appimage-extract-and-run` without FUSE.
- A stale `flash-nv.bin` overlay keeps booting the previous image after the
  dump on disk changes — delete it after swapping a dump.

### Verify

```bash
sha256sum -c SL6801-Station-x86_64.AppImage.sha256
```
