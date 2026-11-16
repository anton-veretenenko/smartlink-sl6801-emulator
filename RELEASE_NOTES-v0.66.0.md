## SL6801 Station v0.66.0

Emulator for YP3/SL6801 MP3 players. Bring your own dump: the
release contains no vendor firmware or mask ROM.

### Added

- Bring-your-own-dump first-run dialog (file pickers + drag & drop), no vendor
  images inside the AppImage; `/api/dumps` and `/api/firmware` endpoints.
- `SL6801_BUNDLE_DUMPS=1` for a personal image with your dumps embedded.
- Demo GIF with the firmware PCM spectrum and English stock screenshots.

### Changed

- Non-stock images boot as-is instead of failing on the missing stock
  ViewTask/context-2 patch.
- Two documented build paths: a reproducible Docker build (Ubuntu 20.04,
  glibc 2.31) and a native build. QEMU is published as the
  `sl6801-machine` branch of `anton-veretenenko/qemu` (based on `v8.2.2`).

### Fixed

- QEMU patch regeneration no longer drops `smartlink_audio.c` / `smartlink_sd.c`.
- `build_dump.sh` refuses to overwrite the pristine stock dump.
- The standalone build creates `rom_stub.bin` when it is missing; the Docker
  image ships the ARM toolchain for it.
- Failed QEMU/Electron/appimagetool downloads stop with the URL and the
  variable to point at a local copy.

### Known issues

- The public release does **not** include the vendor firmware, mask ROM or
  extracted codec blobs. Bring a dump of your own device.
- Bluetooth controller emulation is incomplete.
- AppImage needs FUSE; use `--appimage-extract-and-run` without FUSE.

### Verify

```bash
sha256sum -c SL6801-Station-x86_64.AppImage.sha256
```
