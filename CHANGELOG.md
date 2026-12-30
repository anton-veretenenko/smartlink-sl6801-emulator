## 0.82.4 — 2026-12-26

### Fixed

- QEMU SL6801 now routes the Bluetooth baseband IRQ26 line to both cores'
  NVICs (`bt_irq2`), so a firmware whose BT stack runs on CPU1/context 2
  takes IRQ26 after enabling it in the CPU1 NVIC while stock CPU0 paths
  stay unchanged (each core only sees interrupts enabled in its own NVIC).
- The bt-hle bridge advertises its presence to dual-core firmware through a
  two-word marker at `0x00878FF0` (`0x484C4531` / `0xB7B3BACE`); a CPU1 BT
  stack uses it to route HCI/ACL/poll seams through a CPU0 helper task
  while QEMU breakpoints remain on CPU0.

### Verified

- `port/firmware/tools/test_bt_scan.py`, `test_bt_pair.py`,
  `test_bt_reconnect.py`, `test_bt_ui.py` PASS with firmware 0.61.0
  (BT stack on CPU1).
- `test_memory_ui.py`, `test_mp3.py --bt-on`, `test_mp3.py --tools-first`,
  `test_deep_sleep.py` PASS with the same image.

## 0.82.3 — 2026-12-25

### Fixed

- QEMU SL6801 vector fetch model now reproduces the hardware **VTOR OR
  erratum**: `SL6801` computes the exception-vector address as
  `VTOR | (4 * exception_number)` instead of adding the offset.
  Architecturally (Cortex-M4F) only bits `[6:0]` of VTOR are reserved for
  128-byte alignment; this SoC additionally aliases vectors whose offset
  shares bit 7 or bit 8 with VTOR.  With a table at `0xC11380` (bit 8 set),
  DMA2 IRQ62 (`offset 0x138`) is fetched from the PendSV slot (`0x38`) and
  MP3 playback hangs at `0:00` while UI/SysTick still work.  The model is
  enabled by ARMv7M/ARMCPU property `v7m-vtor-or` (default off; on for
  `smartlink-sl6801`).  Regression test: `emulator/tests/vtor_or_test.py`;
  details in `emulator/docs/vtor-or-erratum.md`.

### Verified

- `python3 emulator/tests/vtor_or_test.py` PASS.
- `test_mp3.py` with `build-bt-funcs-iso/dump.bin` (`port_vectors
  0xC0F480`) PASS; with `build-exp-shift/dump.bin` (`port_vectors
  0xC11380`) and `build-exp-vtor-d3-180/dump.bin` (`0xD30180`) now FAILS
  in the emulator (`emulator captured PCM to WAV`), matching hardware.

## 0.82.2 — 2026-12-25

### Fixed

- QEMU SL6801 generic DMA model: channels other than LCD channel 1 now
  honour the T90026 hardware SRAM address limit at `0x00848000`.  A
  transfer whose source/destination range overlaps
  `SRAM[0x00848000..0x0087FFFF]` stalls the DMA controller: it copies
  nothing, sets no `+0x24` done bit, raises no `60+ch` IRQ, and wedges the
  shared controller so LCD channel 1 also stops completing (`LCDC_STAT`
  DONE never asserts).  This reproduces the 0.52 stage-1 hardware failure
  where audio buffers moved to `0x00849E90`/`0x0084E4C8` and MP3 playback
  froze at `0:00` with a frozen display while SysTick/backlight stayed
  alive.  The hardware-proven known-good/stock DMA sources are all below
  the limit (`0x0083E078`, `0x00842128..0x00844130`).
- Machine property `dma-sram-limit` (default `0x00848000`, `0` disables
  the check) and a stall log line
  `sl6801-dma: chN src=... dst=... len=... touches SRAM >= ...`.
- Regression test `emulator/tests/dma_sram_limit_test.py` (self-contained
  Thumb guest via gdbstub): high source stalls with status 0 and log,
  `0x0082D000` completes with done bit1, and `dma-sram-limit=0` lets the
  high source complete.  Docs: `emulator/docs/audio.md`,
  `emulator/qemu/README.md`.

### Verified

- `python3 emulator/tests/dma_sram_limit_test.py` PASS.
- `python3 port/firmware/tools/test_mp3.py --dump port/firmware/build-kg-0516/dump.bin`
  PASS (known-good image unaffected).
- `python3 port/firmware/tools/test_mp3.py --dump port/firmware/build-bt-stage1-notask/dump.bin`
  now FAILS as on hardware (`sl6801-dma: ch2 src=00849e90 ...`).
- Fixed firmware `0.52.6` (`build-bt-stage1-audiolow/dump.bin`, static
  low-SRAM audio DMA pool `0x0082D000..0x00832FFF`): `test_mp3.py` PASS
  normal and `SL6801_SD_WRITE_BUSY_MS=300`, `test_usb_msc.py` PASS,
  no-HLE stage 1 Bluetooth with SD PASS.

## 0.82.1 — 2026-12-25

### Fixed

- QEMU SL6801 machine: custom firmware images built on top of the stock
  dump now skip the stock ViewTask/HLE profiles.  They preserve the stock
  fingerprint block, so the T90026 profile used to be selected and patch
  stock code addresses that now contain custom XIP code (for example
  `0x00D40A50` inside LVGL `draw_bg`), corrupting executed instructions
  in the emulator.  Custom images are detected by their embedded boot
  banner; stock images keep their profile patches.  Regression test:
  `emulator/tests/custom_firmware_patch_test.py`.

## 0.82.0 — 2026-12-25

Dynamic SRAM ownership tracking, write tracing and conflict reporting.

### Added

- QEMU SL6801 machine SRAM instrumentation: named ranges with `watch`
  (`allow`/`track`) or `guard` (`forbidden`) policies, per-range write and
  conflict counters, last-writer address/size/value/PC/sequence, a bounded
  256-entry recent-write ring and conflict ring, capped conflict log lines
  (32 + one suppression notice), and optional `sram-conflict-stop` strict
  mode that pauses the VM on the first conflict.  Writes are observed but
  still stored in SRAM; undeclared SRAM keeps the original RAM fast path and
  there is no overhead unless ranges are declared.
- Machine properties `sram-regions=NAME:ADDR:SIZE[:POLICY];...`,
  `sram-trace=on|off`, `sram-conflict-stop=on|off` (plus
  `SL6801_SRAM_REGIONS` env fallback for early-boot setup), and QMP
  commands `sl6801-sram-region-add`, `sl6801-sram-region-set`,
  `sl6801-sram-region-remove`, `sl6801-sram-list`,
  `sl6801-sram-conflicts`, `sl6801-sram-writes`, `sl6801-sram-clear`,
  `sl6801-sram-config`.
- Python `Emulator` helpers in `emulator/gui/runner.py`:
  `sram_region_add`, `sram_region_set_policy`, `sram_region_remove`,
  `sram_regions`, `sram_status`, `sram_conflicts`, `sram_writes`,
  `sram_clear`, `sram_config`, `sram_set_trace`, `sram_set_conflict_stop`.
- `emulator/tests/sram_instrumentation_test.py`: self-contained regression
  test (no firmware image needed) that boots the machine with a tiny Thumb
  SRAM program through the gdbstub and verifies exact conflict PC/address/
  size/value/region, normal watch/allow writes with no false conflicts,
  bounded rings with exact dropped counts, conflict log cap/suppression,
  startup and dynamic region APIs, clear/list/remove/remap, and strict
  pause-on-conflict.
- `emulator/docs/sram-conflicts.md`: usage guide with concrete examples for
  the SD IDMAC bounce buffer (`0x800C00..0x800DFF`) vs reserved low-SRAM
  globals (`0x800C58..0x800D18`), and the heap/BT overlay ownership map
  (`0x80CC40..0x81AACC`, old heap `0x8242A0..0x82C298`, FreeRTOS heap
  `0x82D000..0x86AA9F`, newlib heap/globals `0x86AAA0..0x86DFFF`).
- QEMU core `system/physmem.c` fix: `address_space_write_rom()` now
  dispatches writes to non-RAM regions instead of silently discarding
  them, so gdbstub/loader writes work while SRAM instrumentation overlays
  are mapped.

### Verified

- `python3 emulator/tests/sram_instrumentation_test.py` PASS (all checks,
  including strict pause and bounded ring overflow).
- `python3 port/firmware/tools/test_mp3.py --dump port/firmware/build-bt-stage1-isolate/dump.bin`
  PASS with SRAM instrumentation disabled (no regression).

## 0.81.0 — 2026-12-23

On-die Bluetooth RF/baseband/IRQ26 model for the no-HLE vendor transport.

### Added

- QEMU models for the SL6801 Bluetooth on-die windows: RF register banks
  `0x40010000`/`0x40011000` (with polled command/status bits read as 0),
  baseband control block `0x40020000..0x4002FFFF` and baseband
  channel/state RAM `0x40030000..0x40037FFF`.  IRQ26 is wired to NVIC IRQ 26
  as a level line driven by pending flags at `0x40020010`; `0x40020018` is
  write-one-to-clear ack.
- Baseband timer/event model: 16 MHz virtual timestamp latch
  (`0x4002001C`/`0x40020020`, bits 4..19 microseconds), one-shot compare
  timer (`0x4002000C` bit10 + `0x400200E0`) raising flag `0x400`, and the
  RF/clock-ready bit12 handshake (`0x1000`) after baseband init plus RCC
  gate `0x22`, `CLK_ROOT` bit4 and `0x400800E8` bit0.  Status register
  `0x40020030` masks self-clearing bits 3/31; baseband control
  `0x40020000` masks self-clearing bits 29/31.
- `emulator/tests/bt_baremetal_nohle_test.py`: boots
  `port/firmware/build-bt-baremetal/dump.bin` with no `bt-hle` bridge and
  checks own boot/UI, IRQ26/compare/bit12 bottom half, the eleven local init
  HCI frames (Reset, Read Local Features, Read BD_ADDR, stock HCI init
  commands, Inquiry Command Status, Write Scan Enable), RF/BBR/RCC/CPLD
  register readbacks, and that
  `qemu.log` has no hard fault or HLE hook line.  Preview:
  `port/firmware/assets/previews/stages/bt-baremetal-nohle.png`.
- `emulator/docs/bt/irq26-baseband-emulation.md`: register table, event
  rules, disassembly evidence, mandatory vs optional assumptions, and
  limitations (no RF/air path, baseband flags 0/1/2 not generated, vendor
  Scan Enable/Inquiry ordering quirk).
- Firmware fixes needed for the vendor transport: restore the RAM vector
  table/own IRQ26 handler after ROM `0x2348` forces VTOR to `0x800000`, and
  submit Inquiry before Write Scan Enable to avoid the vendor controller's
  transient scan-start state (`0x80381C == 2`).  Optional
  `SL6801_BB_TRACE=1` logs baseband IRQ/timer events; temporary
  `SL6801_BB_OFF`/`SL6801_BB_NOIRQ` debug switches were removed.

### Verified

- `python3 emulator/tests/bt_baremetal_nohle_test.py` PASS (against the
  current **BT test #30** image `bcf04a080593002a89ca3fd0740997a829f8ee277a58703637c4fb83c48aed29`).
- `python3 emulator/tests/bt_baremetal_firmware_test.py --preview ''` PASS
  (HLE regression unchanged).

## 0.80.0 — 2026-12-22

Bluetooth Classic HLE bridge and virtual A2DP/AVRCP headset test.

### Added

- QEMU machine properties `bt-hle=on` and `bt-hle-addr=HOST:PORT`:
  an HLE bridge at the stock HCI/ACL boundary (`hci_send_cmd` `0x81799A`,
  `hci_acl_send` `0xD80F18`) that forwards commands/ACL frames to an
  external virtual headset over a TCP line protocol and injects returned
  HCI events/ACL frames through `btc_send_to_bt_host` (`0xD92820`) from a
  ViewTask-loop trigger (`0xCFED24`).  Guest calls use a scratch stack and
  mask interrupts/critical sections; ACL TX is bypassed after capture.
- `emulator/tests/bt_headset.py`: virtual Bluetooth Classic A2DP sink /
  AVRCP controller (HCI inquiry/connect/pairing/encryption/remote-name,
  L2CAP, SDP A2DP Sink + AVRCP Controller, AVDTP, A2DP/SBC capture and
  AVRCP PassThrough buttons).
- `emulator/tests/bt_a2dp_test.py`: automated end-to-end test that drives
  the stock T90026 key-only UI through discovery, connection and playback,
  verifies RTP/SBC packets, and checks AVRCP Pause/Play/Next against the
  stock player state and UI.  Combined screenshot:
  `port/firmware/assets/previews/stages/bt-a2dp.png`.
- Bluetooth Classic reference docs under `emulator/docs/bt/` (HCI, L2CAP,
  SDP, AVDTP/A2DP/SBC, AVCTP/AVRCP, emulator model and spec links);
  `bluetooth.md` and `emulator/README.md` link to them.

## 0.79.1 — 2026-12-21

CPU1 gate control for the custom-firmware research payload.

### Fixed

- Gate id 0 now controls the emulated second Cortex-M4 (CPU1): a port that
  clears gate 0 (`rcc_cpu1_stop()` / `CPU1 off` in TOOLS) halts CPU1 and
  logs `sl6801: CPU1 gated off (gate 0 disabled)`; enabling gate 0 again
  releases the core from the context-2 vector (`0x30000600`). Previously
  CPU1 stayed in its busy-poll loop after the gate was switched off, and a
  release was only possible once per boot. Stock profiles keep the stock
  vector and are unaffected.
- Regenerated `emulator/qemu/0001-smartlink-sl6801.patch` and updated
  `emulator/docs/bank-00400000.md` §10 for the full CPU1 dump/off payload
  (ROM, flash, SRAM, 2 MiB bank, high alias, context vector/RAM).

## 0.79.0 — 2026-12-21

Fixed CPU-rate-limited emulation and stock audio capture.

### Added

- The emulator now runs the guest CPU at a configurable, wall-clock-limited
  instruction rate using QEMU's `-icount` with the new `freq=<Hz>` option
  (`align=on,sleep=off` keeps virtual time equal to real time even when
  vCPUs idle/WFI).  The GUI runner defaults to the T90026 profile: 192 MHz
  core clock at an assumed Cortex-M4 average CPI of 1.5 (128 MIPS
  instruction budget), matching the hardware AudioOut load (~70 % at 2x;
  previously unthrottled TCG reported ~8 %).  Override with
  `SL6801_CPU_FREQ_HZ`, `SL6801_CPU_CPI`; set `SL6801_CPU_FREQ_HZ=0` for an
  unthrottled run.
- QEMU `-icount freq=<Hz>` accepts an arbitrary instruction frequency
  (100 kHz..2 GHz) in addition to the power-of-two `shift=N` mode.

### Fixed

- Codec PCM tap accepts complete DMA blocks written directly to the codec
  port even when the stock firmware leaves `DMA_ROUTE` at 0 (stock T90026
  streams channel 2 into `0x4000910C` without calling
  `audio_dma_config`), so stock music playback is captured to
  `run/audio/capture.wav` like the port firmware.
- Stock touch/player emulation can now be used for A/B audio comparisons:
  the stock player's `X` button cycles the speed icon directly (`X1`..`X9`;
  firmware clamps the internal speed index to 5, i.e. max 1/0.7 ≈ 1.43x),
  while the port supports 1.5x..3.0x.

## 0.78.2 — 2026-12-21

USB host full-speed bulk pacing and throughput-test correction.

### Fixed

- BOT data phases are no longer capped by the host model's 0.5 ms service
  poll (one 64-byte packet per tick ≈ 128 KB/s). While a BOT data phase is
  active, the host polls every 20 µs and grants one 64-byte packet slot per
  52.632 µs, modelling the USB 2.0 full-speed bulk ceiling of 19 × 64-byte
  transactions per 1 ms frame (1.216 MB/s). A 64 KiB `READ(10)` now takes
  ~0.06 s (~1 MiB/s) in the emulator; an EP1 interrupt wake-up in the
  firmware is still required to keep up with the slots.
- Documented the SL6801 USB speed limit in `emulator/docs/usb.md` and
  `emulator/docs/usb-mass-storage.md`: the stock descriptors are
  `bcdUSB 1.10`, bulk `wMaxPacketSize = 64` and the ROM USB buffer is 64
  bytes, so the link is 12 Mbit/s full-speed (theoretical ~1.2 MB/s). The
  ≥10 MB/s SD card is not the bottleneck; ~10 MB/s would require USB
  High-Speed (480 Mbit/s, 512-byte bulk packets), which this device does
  not expose. The earlier emulator figure of ~120 KiB/s was the 0.5 ms
  host-poll artifact, not a hardware limit or a target.

## 0.78.1 — 2026-12-20

USB controller model fix.

### Fixed

- EP1 `TXCSR.TXPKTRDY` is bit 0 (`0x0001`), separate from the read-only
  `FIFONOTEMPTY` bit 1 (`0x0002`); EP0 `CSR0.TXPKTRDY` remains bit 1
  (`0x0002`).  Previously FIFO writes set `0x0002`, which the host model
  treated as packet-ready, so a 0.5 ms host poll could consume a partially
  written bulk-IN packet and desynchronise BOT/SCSI under repeated commands.

## 0.78.0 — 2026-12-20

USB device controller, emulated PC host and stock card-reader mode.

### Added

- The SL6801 USB 2.0 full-speed device controller at `0x40040000` is now
  modeled with its Inventra/MUSB-style register map: indexed endpoint
  `TXMAXP`/`TXCSR`/`RXMAXP`/`RXCSR`, EP0 control transfers, endpoint FIFO
  windows, three DMA channels with status/W1C and completion interrupts,
  `POWER.SOFTCONN`, `INTRUSB` read-to-clear SOF/RESET bits, `FRAME`, PHY
  event registers and IRQs 41/42/43.  The stock T90026 firmware detects the
  emulated PC through SOF frames and shows the **Connection Options** modal.
- Choosing **Charge & Play** returns to the launcher with the host
  detached.  Choosing **Charge & Transfer** enters card-reader mode: the
  stock red USB icon is shown, UI updates are blocked, and the SD card is
  exported as USB Mass Storage (EP1 IN `0x81` / OUT `0x01`, max packet 64).
- The machine embeds an emulated PC host (`usb-host` bool QOM property)
  that resets, enumerates the device via standard control transfers
  (device/config descriptors, `SET_ADDRESS`, strings, `SET_CONFIGURATION`)
  and speaks Bulk-Only Transport + SCSI on the bulk endpoints.  A new
  line-based chardev protocol (`usb-host-chardev`, `usbhost0` socket with
  `INFO`, `INQUIRY`, `CAPACITY`, `TESTUNIT`, `READ`, `WRITE`, `SCSI`)
  exposes the host channel to the GUI/test tools.
- Verified MSC/SCSI traffic against the guest SD image: `INQUIRY` returns
  `SMTLINK CARDREADER`, `CAPACITY` reports last LBA `0x3ffff` / 512-byte
  blocks, `READ 0 1` matches sector 0 of `sd.img`, and `WRITE 200000` +
  `READ 200000 1` match both the host readback and the direct image bytes.
  Turning the host off aborts any command and exits card-reader mode; the
  stock firmware deinitializes/reinitializes the SD card and resumes UI
  (after a host write it runs its normal media/database rescan on remount
  and then returns to the launcher; no HardFault).
- The GUI Hardware Bay **USB HOST** switch is enabled: the new
  `hw/usb_host.py` handler maps OFF/ON to QOM `usb-host`, `runner.py`
  starts the `usbhost0` chardev on a free port from `GUI_USB_PORT`
  (default 18620) and re-applies saved switch state at boot.

### Documentation

- Added `emulator/docs/usb.md` (controller register model, host state
  machine, QOM/GUI wiring, chardev protocol, verification) and
  `emulator/docs/usb-mass-storage.md` (MSC/BOT/SCSI specification notes,
  CBW/CSW/CDB layouts, mandatory vs optional behaviour).  Updated
  `architecture.md`, `platform.md`, `ui-and-skins.md`, `gui/README.md`,
  `README.md` and `PLAN.md`.

## 0.77.2 — 2026-12-20

### Fixed

- SPI NOR model now models the write-enable latch (`WREN`, opcode `0x06`)
  and the command-only read-status path (`RDSR` `0x05`, `0x35`).  Page
  program and erase require `WEL` (status bit1) and clear it afterwards;
  status reads return bit0 `WIP = 0` and bit1 `WEL`.  Previously program
  and erase were accepted without `WREN` and status reads wrote
  `0xFFFFFFFF` to the RAM destination, hiding a firmware bug that makes a
  real Puya P25Q16 silently ignore writes (including the port firmware's
  PSMP calibration and NV settings).  See `emulator/docs/flash-nv.md`.

## 0.77.1 — 2026-12-18

### Fixed

- `SDIO_CMD` writes with bit 21 (`UPD_CLK`, update clock registers only)
  are no longer decoded as card command 0 (`GO_IDLE`).  The T90026 stock
  firmware updates the SD clock during playback/directory scans; the old
  decoding deselected the card and emitted `CMD18 state 4 sel=0` warnings,
  leaving the card in IDLE/DATA while the driver expected TRAN.

## 0.77.0 — 2026-12-18

T90026 no-touch stock profile and GPIO key input.

### Added

- The stock T90026 image (`yp3_2.0.43`, GC9106, FIRM `0x192B18`,
  fingerprint `0x79FC7657`) now has an in-QEMU ViewTask profile.  It maps
  the shifted RTOS task/mailbox/`_trans_send_to_view` sites, enables the
  key-only LCD DMA path, patches the T90026 DSP stubs and applies the
  key-only view init HLE, so the stock dump boots to the launcher.
- The opt-in GPIO model (`gpio-model=on`) now models floating input pads:
  reads of `port+0x10` follow the pull mode written by the stock pin helper
  (`0xB` active-low scan idle high, `0x5` active-high scan idle low), with
  external drive overrides through new QOM properties
  `gpio-in-mask0..3` and `gpio-in-value0..3`.
- The GUI identifies T90026 by FIRM size, enables the GPIO model for it and
  wires its 4-way keys: Up/Down and Vol+/− through KADC `0x25`/`0x45`,
  Left/Right through GPIO3.12 active-high/active-low, and OK as a short
  POWER press.

### Fixed

- GUI boot waits for the actual `VIEWTASK patched (qemu-side, <profile>)`
  log line; the marker previously included a closing parenthesis that never
  matched, so stock boots could stall until the 15 s fallback timeout.

## 0.76.0 — 2026-12-18

Audio codec clock gating, DSP/PA/DMA state and playback gating.

### Added

- The `0x40009000` codec register block and `0x40033000` wave RAM are now
  gated by audio clock gate `0x25` (REQ+ACK) and codec clock id `0x13`
  (`0x40080088` bit0).  Unclocked reads return `0` and writes are ignored.
- `sl6801-audio` models DSP/run (`0x4000940C` bit31), PA/power
  (`0x40009020`, channel masks `0xD`/`0xD00`/`0xD0000`) and the DMA
  route/rate fields.  New QOM properties: `clocked`, `dsp-run`,
  `dsp-cfg0`, `pa-enabled`, `pa-power`, `dma-route`, `dma-channel`,
  `rate-code` and `audio-active` (plus existing `audio-volume`).
- PCM streaming follows DSP/run once set: clearing `0x4000940C` bit31
  silences the tap, while the pre-DSP-run boot self-test path is
  preserved.  DMA writes to the codec port `0x4000910C` are tapped into
  wave RAM only while the codec is clocked and `DMA_ROUTE[28:24]` selects
  that channel; short codec control writes are not mixed into PCM.
- Generic 8-channel DMA now models stream-form (status bit0) and low-level
  (status bit1) completions, W1C status clearing, level NVIC IRQs `60+N`
  (including IRQ62 for audio channel 2) and the summary status at
  `0x400D000C` / IRQ36.  The low-level audio engine `0x40092000` is
  RAM-backed and never reports bit31 busy.

### Documentation

- `emulator/docs/audio.md`, `audio-output.md`, `adc.md`, `platform.md`
  and `emulator/PLAN.md` describe the current codec/DMA model and QOM
  state.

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
