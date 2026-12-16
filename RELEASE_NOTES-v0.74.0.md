## SL6801 Station v0.74.0

Emulator for YP3/SL6801 MP3 players. Bring your own dump: the release
contains no vendor firmware or mask ROM.

### Added

- **Panel model:** real controller RAM and glass offsets for ST7735S and
  GC9106, `MADCTL` BGR handling, `INVON`/`INVOFF` state, and panel reset
  clearing.  The visible panel window is copied to the emulator framebuffer
  with the correct 2-pixel column offset.
- **Panel power and init state machine:** the glass stays dark until the
  guest initializes it; `SLPOUT`/`SLPIN`, `DISPON`/`DISPOFF`, GC9106 booster
  enable (`AF 80`), CASET/RASET/RAMWR, backlight gating and LCD DMA channel-1
  ordering are tracked.  Incomplete init streams stay dark instead of
  showing a false frame.
- **QOM debugging properties:** `panel-visible`, `panel-sleep`,
  `panel-display-on`, `panel-powered`, `panel-power`, `panel-last-command`,
  `panel-command-count`, `panel-ramwr`, `panel-x0..y1`, `panel-trace`,
  `panel-dma-order-ok`, `panel-dma-dropped`, `lcd-dma-configured` and
  `lcd-dma-started`.  `panel-trace=on` logs every DCS command/parameter.
- **CPLD board-glue register model:** `0x40085000` state is stored for
  read-modify-write code; `+0x98` models command/status busy and ready
  handshakes while preserving voltage-select fields; CPLD reads are included
  in `trace-mmio=on`.
- **Clock-gate gating:** the RCC gate ACK/REQ bits now actually gate modeled
  peripherals.  KADC (`0x54`), DMA/LCD-DMA (`0x21`), PWM/backlight (`0x44`)
  and LCDC (`0x5C`) return zero reads and ignore writes while their gate is
  off; a machine reset clears all gates.  This reproduces the hardware
  behavior where a missing KADC clock gate yields `KADC 0x000` / NEXT stuck
  ON, while enabling the gate restores normal key-ADC values.
- **SD model:** optional card power-up delay (`SL6801_SD_INIT_MS`) and
  protocol diagnostics for clock/state anomalies.

### Fixed

- Touch stock on a GC9106 board now renders with the same colour order and
  pixel alignment as hardware; the keys-only stock and native ST7735S touch
  build keep their correct colours.
- GC9106 init stream is decoded as `AF 80` (one command with parameter), not
  `AF` followed by a separate `0x80` command.
- Panel init no longer draws the synthetic WELCOME screen by default; pass
  `panel-welcome=on` to the machine to restore the old bring-up screen.
- LCD DMA traffic sent before the stock route is programmed is dropped and
  counted, surfacing init-order bugs instead of hiding them.

### Known issues

- The public release does **not** include the vendor firmware, mask ROM or
  extracted codec blobs. Bring a dump of your own device.
- Bluetooth controller emulation is incomplete.
- The emulator does not model analog power-rail glitches; some hardware
  bring-up effects (such as a brief backlight reset when a clock gate is
  enabled after boot) are not visible in the emulator.
- AppImage needs FUSE; use `--appimage-extract-and-run` without FUSE.

### Verify

```bash
sha256sum -c SL6801-Station-x86_64.AppImage.sha256
```
