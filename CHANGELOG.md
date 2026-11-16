# Changelog

All notable changes to the SL6801 emulator. Versions before `0.66.0` were
internal development builds.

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
