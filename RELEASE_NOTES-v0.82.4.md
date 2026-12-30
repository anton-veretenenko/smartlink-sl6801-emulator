## SL6801 Station v0.82.4

Emulator and reverse-engineering workbench for YP3/SL6801 MP3 players.
Bring your own dump: the release contains no vendor firmware or mask ROM.

### Added

- **USB device controller + emulated PC host (0.78.0–0.78.2):** the SL6801
  USB 2.0 full-speed controller at `0x40040000` is modeled (indexed endpoint
  registers, EP0 control transfers, DMA channels, interrupts, SOF/RESET), and
  the machine embeds a PC host that enumerates the device and speaks
  Bulk-Only Transport + SCSI on the bulk endpoints.  The GUI **USB HOST**
  switch is live: the stock card-reader flow can be driven end-to-end
  (Charge only / Charge & Transfer, `INQUIRY`, `CAPACITY`, `READ`, `WRITE`).
  Full-speed bulk pacing models the 19 × 64-byte transactions per frame
  ceiling.
- **Bluetooth Classic HLE bridge + virtual headset (0.80.0):** machine
  properties `bt-hle=on` and `bt-hle-addr=HOST:PORT` forward HCI/ACL frames
  to a virtual A2DP sink / AVRCP controller (`emulator/tests/bt_headset.py`),
  with an end-to-end stock-UI discovery/pairing/playback/AVRCP test.
- **On-die Bluetooth RF/baseband/IRQ26 model (0.81.0, 0.82.4):** RF register
  banks, baseband control/RAM windows, 16 MHz event timer, flag/ack
  registers, IRQ26 to both cores, RCC/clock-ready handshake, and dual-core
  `bt_irq2` routing for a BT stack running on CPU1/context 2.  `bt-hle` also
  advertises itself to dual-core firmware at `0x00878FF0`.
- **SRAM ownership tracking and conflict reporting (0.82.0):** named
  `allow`/`track`/`guard` regions, per-range write/conflict counters,
  last-writer PC/value, bounded write/conflict rings, strict
  `sram-conflict-stop` mode, QMP commands (`sl6801-sram-*`) and Python
  `Emulator.sram_*` helpers.
- **CPU-rate-limited emulation (0.79.0):** QEMU `-icount freq=<Hz>` support
  with wall-clock alignment; the GUI defaults to the T90026 profile
  (192 MHz core, assumed 1.5 CPI → 128 MIPS instruction budget).
- **T90026 no-touch stock profile and GPIO keys (0.77.0):** GC9106 5-button
  stock image boots to the launcher; optional GPIO pad model with external
  drive masks/values; GUI maps the 4-way keys for T90026.
- **Codec/DMA/SPI-NOR/CPU1 models (0.76.0, 0.77.2, 0.79.1):** codec clock
  gating and DSP/PA/DMA-route state, generic 8-channel DMA completion/IRQ
  model, SPI NOR `WREN`/`RDSR` write-enable latch, CPU1 pause/release through
  gate 0, and SRAM ownership helpers.

### Fixed

- **Vector-fetch VTOR OR erratum (0.82.3):** `smartlink-sl6801` computes the
  exception-vector address as `VTOR | (4 × exception)`; regression
  `emulator/tests/vtor_or_test.py`.
- **Generic DMA SRAM limit (0.82.2):** non-LCD DMA channels stall when a
  transfer touches SRAM at/above `0x00848000` (configurable
  `dma-sram-limit=`).
- **Custom firmware patch selection (0.82.1):** custom images built on a
  stock dump keep stock fingerprints but now skip stock ViewTask/HLE
  patches, avoiding corruption of custom XIP code.
- **USB EP1 packet-ready bit (0.78.1):** `TXCSR.TXPKTRDY` is bit 0,
  separate from `FIFONOTEMPTY` bit 1.
- **SDIO `UPD_CLK` writes (0.77.1):** clock-update writes no longer decode
  as `CMD0`.
- **Stock audio capture (0.79.0):** complete codec-port DMA blocks are
  captured even when the stock firmware leaves `DMA_ROUTE` at 0; stock
  playback speed cycling works in the GUI.

### Known issues

- The public release does **not** include the vendor firmware, mask ROM or
  extracted codec blobs. Bring a dump of your own device.
- FM radio is not emulated.  The on-die Bluetooth model covers the baseband
  register/timer/IRQ skeleton and an HLE virtual headset path; there is no
  RF/air path and some baseband flags are not generated.
- The panel model replays the DCS stream and panel RAM, but gamma,
  `MADCTL` `MV/MX/MY` and exact panel timing are not modelled.
- AppImage needs FUSE; use `--appimage-extract-and-run` without FUSE.

### Verify

```bash
sha256sum -c SL6801-Station-x86_64.AppImage.sha256
```
