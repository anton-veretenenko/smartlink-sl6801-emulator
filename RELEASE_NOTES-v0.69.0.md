## SL6801 Station v0.69.0

Emulator for YP3/SL6801 MP3 players. Bring your own dump: the release
contains no vendor firmware or mask ROM.

### Added

- **Keys-only stock build support.** A second firmware profile (GC9106 panel,
  no touchscreen, 5-button keypad) boots to its home screen. Profiles are
  chosen by a 32-bit FNV-1a hash of the XIP code block at `0xC0F000`; unknown
  images still get no patches.
- Keys-only runtime patches: local ViewTask creation, queue wake-up, shared
  RTOS mailbox helpers and a one-shot view HLE that creates page 1.
- LCD channel-1 DMA status/IRQ modelling, so every 40-line band reaches the
  panel; the keys-only build's byte-sized band chunks are handled separately.
- Input Console layout for the keys-only player: UP/RIGHT = forward
  (KADC `0x0020`), DOWN/LEFT = backward (`0x0504`), BACK/MENU = `0x0700`,
  OK = short POWER press (SELECT).
- DSP write stubs for that build (`0x815008`/`0x8150DC`): opening a track
  streams PCM and the player time advances.
- VOL+/VOL− injection through the real KADC key ladder (raw `0x0200`/`0x0300`,
  keycodes `0x20`/`0x36`), with the Hardware Bay volume slider following the
  live firmware volume.
- Demo GIF for the keys-only build next to the touch demo.

### Changed

- Hardware Bay volume slider reads the live firmware player/manager value, so
  a physical volume key no longer makes the slider jump back.

### Fixed

- Keys-only ViewTask no longer trips the watchdog (`task 1 (ViewTask)is dead`).
- GC9106 panel init completes; the keys-only home screen and menus render
  cleanly.
- PCM tap no longer clicks or shifts pitch on streamed audio (8 ms tick
  padding removed).

### Known issues

- The public release does **not** include the vendor firmware, mask ROM or
  extracted codec blobs. Bring a dump of your own device.
- Bluetooth controller emulation is incomplete.
- AppImage needs FUSE; use `--appimage-extract-and-run` without FUSE.

### Verify

```bash
sha256sum -c SL6801-Station-x86_64.AppImage.sha256
```
