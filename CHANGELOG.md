# Changelog

All notable changes to the SL6801 emulator. Versions before `0.66.0` were
internal development builds.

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
