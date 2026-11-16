## SL6801 Station v0.66.0

Emulator and firmware for YP3/SL6801 MP3 players.

### Added

- Bring-your-own-dump first-run dialog (file pickers + drag & drop), no vendor
  images inside the AppImage; `/api/dumps` and `/api/firmware` endpoints.
- `SL6801_BUNDLE_DUMPS=1` for a personal image with dumps (do not publish).
- Demo GIF with the firmware PCM spectrum and English stock screenshots.

### Changed

- Non-stock images boot as-is instead of failing on the missing stock
  ViewTask/context-2 patch.

### Fixed

- QEMU patch regeneration no longer drops `smartlink_audio.c` / `smartlink_sd.c`.
- `build_dump.sh` refuses to overwrite the pristine stock dump.

### Known issues

- The public release does **not** include the vendor firmware, mask ROM or
  extracted codec blobs. Bring a dump of your own device.
- Bluetooth controller emulation is incomplete.
- AppImage needs FUSE; use `--appimage-extract-and-run` without FUSE.

### Verify

```bash
sha256sum -c SL6801-Station-x86_64.AppImage.sha256
```
