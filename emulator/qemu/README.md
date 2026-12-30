# QEMU machine `smartlink-sl6801`

M1 uses a small QEMU system-mode machine, built against **QEMU 8.2.2**.

The published branch lives in the fork
[`anton-veretenenko/qemu`](https://github.com/anton-veretenenko/qemu),
branch `sl6801-machine` (based on tag `v8.2.2`).  The local
`0001-smartlink-sl6801.patch` is generated from a pristine tree with
`scripts/regen_qemu_patch.sh` and applies to that tag.
The machine models the SL6801 board used by the touch and keys-only
players: CPU/SRAM (plus optional CPU1/context-2 and SRAM ownership
instrumentation), SPI NOR/XIP, panel and LCD DMA, touch, SD/MMC, audio codec
and DMA with PCM tap, key ADC/GPIO, USB 2.0 full-speed device controller plus
an emulated PC host, Bluetooth RF/baseband windows with an HLE headset
bridge, CPLD/PMU, RTC, backlight and the clock-gate controller.

## What the machine provides

| Region | Address | Notes |
|---|---|---|
| flash alias | `0x00000000` | bootloader reads its own parameter blocks here |
| SRAM | `0x00800000` | 512 KiB |
| XIP flash | `0x00C00000` | 2 MiB |
| synthetic ROM | `0x10000000` | reset vector + ROM HLE |
| peripherals | `0x30000000..0x5FFFFFFF` | logged, reads return 0 |
| ROM alias | `0xFF000000..0xFFFFFFFF` | `bx lr` stubs |

Properties:

```
# M2: real mask ROM + synthetic reset stub
-machine smartlink-sl6801,rom=images/rom.bin,rom-stub=rom_stub.bin,flash=dump.bin

# M1 fallback: patched bootloader + trampolines
-machine smartlink-sl6801,rom-stub=rom_stub.bin,flash=dump_patched.bin,trampolines=trampolines.bin
```

- `rom` — the real mask ROM, loaded at `0x0..0x5C000` with priority over
  the flash alias; the CPU can reset from the real vector table.
- `rom-stub` — synthetic reset stub, loaded at `0x10000000`; when present the
  CPU resets through it.
- `flash` — SPI NOR, loaded into the XIP window `0x00C00000`; the low alias
  stays visible above the ROM.
- `trampolines` — legacy debug path only, `0x0086C000`.
- `flash-nv` — optional path to the live flash/NV overlay image.
- `sd-image`, `sd-read-only` / `read-only` — virtual SD card image and
  read-only switch.
- `viewtask-local` — apply the in-QEMU stock ViewTask/context-2 patch
  (`off` disables it, e.g. when parked under `-S`).
- `dma-sram-limit=UINT32` — default `0x00848000`; generic DMA channels
  (except LCD channel 1) stall transfers whose source/destination touches
  SRAM at/above this address. `0` disables the limit.
- Vector fetch models the hardware **VTOR OR erratum**
  (`VTOR | 4 × exception` instead of `VTOR + 4 × exception`, via the
  internal `v7m-vtor-or` CPU/ARMv7M property).
- `sram-regions=NAME:ADDR:SIZE[:POLICY];...` — named SRAM ranges with
  `allow` / `track` / `guard` policies; `sram-trace=on|off` and
  `sram-conflict-stop=on|off` control tracing and strict pause-on-conflict.
  `SL6801_SRAM_REGIONS` gives an early-boot environment fallback. QMP
  commands `sl6801-sram-*` manage regions, conflicts and recent writes.
- `bt-hle=on` and `bt-hle-addr=HOST:PORT` — enable the Bluetooth Classic HLE
  bridge at the HCI/ACL boundary and connect it to a virtual A2DP/AVRCP
  headset (for example `emulator/tests/bt_headset.py`). Requires a running
  guest (not `-S`) together with `viewtask-local=on`; dual-core firmware
  sees an HLE marker at `0x00878FF0`, and IRQ26 is routed to both cores.
- `usb-host=on` and `usb-host-chardev=...` — attach the emulated PC host
  (SOF/reset, enumeration, Bulk-Only Transport + SCSI over the card-reader
  endpoints) to a chardev.
- `gpio-model=on`, `gpio-in-mask0..3`, `gpio-in-value0..3` — optional GPIO
  floating-input model and external pad drive overrides used by the T90026
  key layout.
- SD trace: `SL6801_SD_TRACE_FILE=<path>` (enables tracing),
  `SL6801_SD_TRACE_DATA=1`, `SL6801_SD_WRITE_BUSY_MS` (default 5 ms).
- CPU rate limiting uses QEMU `-icount freq=<Hz>` (for example `--icount
  freq=128000000,align=on,sleep=off`); `SL6801_CPU_FREQ_HZ=0` disables it.

`build_qemu_m1.sh` builds the machine; the `m1` in the name is historical.

## Build

Dependencies: `gcc`, `make`, `ninja`, `meson`, `libglib2.0-dev`, `libfdt-dev`.
Python tools: `pip install --user -r emulator/requirements.txt` (Capstone,
Keystone, PyYAML).
The script `../scripts/build_qemu_m1.sh` downloads and builds QEMU under
`emulator/qemu/work/` (ignored by git).

Manual build:

```bash
cd emulator/qemu
mkdir -p work && cd work
curl -LO https://download.qemu.org/qemu-8.2.2.tar.xz
tar xf qemu-8.2.2.tar.xz
cd qemu-8.2.2
patch -p1 < ../../0001-smartlink-sl6801.patch
PATH="$HOME/.local/bin:$PATH" ./configure \
  --target-list=arm-softmmu \
  --enable-fdt=system \
  --disable-gtk --disable-sdl --disable-vnc --disable-spice \
  --disable-opengl --disable-curses --disable-docs --disable-tools \
  --disable-guest-agent --disable-capstone --disable-pixman \
  --disable-slirp --disable-libusb --disable-usb-redir --disable-werror
PATH="$HOME/.local/bin:$PATH" ninja -C build qemu-system-arm
```

If `libfdt-dev` is missing, omit `--enable-fdt=system`; Meson will fetch the
internal `dtc` subproject.

## Run

M2 (real mask ROM + synthetic reset stub):

```bash
./build/qemu-system-arm \
  -M smartlink-sl6801,rom=../../images/rom.bin,rom-stub=../../firmware/build/rom_stub.bin,flash=/path/to/dump.bin \
  -display none -serial none -S -gdb tcp:127.0.0.1:12345
```

M1 fallback (patched bootloader + trampolines):

```bash
./build/qemu-system-arm \
  -M smartlink-sl6801,rom-stub=../../firmware/build/rom_stub.bin,flash=/tmp/dump_patched.bin,trampolines=/tmp/trampolines.bin \
  -display none -serial none -S -gdb tcp:127.0.0.1:12345
```

Then connect an ARM-capable GDB:

```gdb
target remote :12345
monitor system_reset
hbreak *0x00820000
continue
```

The M1/M2 runners (`../scripts/run_m1.sh`, `../scripts/run_m2.sh`) do this
automatically.

## Limitations

- The real mask ROM is available (`images/rom.bin`) and is overlaid at
  `0x0..0x5C000`.  CPU reset uses the synthetic reset stub so the stock
  bootloader runs with the real ROM APIs.
- M1 fallback still uses synthetic ROM stubs and SRAM trampolines.
- FM radio is not emulated.  Bluetooth has a baseband/IRQ26 register model
  and an HLE virtual-headset path; there is no RF/air path, and some
  baseband flags are not generated.  USB host is modeled for the stock
  card-reader BOT/SCSI path; other USB classes/peripherals are not.
- The panel model tracks controller RAM, power/sleep/booster state and DCS
  traffic, but gamma, `MADCTL` `MV/MX/MY` and exact panel timing are not
  modelled.  Analog power-rail behavior is not modelled either.
- Stock firmware is not modified on disk; the emulator applies volatile
  in-RAM patches for the single-core model. Custom firmware images built on
  a stock dump are detected and skip the stock patches.

## Patch contents

`0001-smartlink-sl6801.patch` adds:

- `hw/arm/smartlink_sl6801.c` — the machine, SRAM instrumentation, USB
  controller/host, Bluetooth baseband/HLE and CPU1 handling;
- `hw/arm/smartlink_audio.c` — audio codec/DAC/DMA route model and PCM tap;
- `hw/arm/smartlink_sd.c` — SD/MMC host + virtual card (PIO/IDMAC, card busy
  window, CMD13/READY_FOR_DATA, optional trace with `SL6801_SD_TRACE_FILE` /
  `SL6801_SD_TRACE_DATA`);
- `accel/tcg/icount-common.c`, `system/vl.c` — `-icount freq=<Hz>` support;
- `system/physmem.c` — `address_space_write_rom()` fix for non-RAM regions;
- `include/hw/arm/armv7m.h`, `hw/arm/armv7m.c`, `target/arm/*` — VTOR OR
  vector-fetch erratum property;
- a `CONFIG_SMARTLINK_SL6801` entry in `hw/arm/Kconfig`;
- a build rule in `hw/arm/meson.build`;
- `CONFIG_SMARTLINK_SL6801=y` in `configs/devices/arm-softmmu/default.mak`.

Regenerate it after editing `smartlink_sl6801.c`:

```bash
TREE=emulator/qemu/work/qemu-8.2.2 \
CLEAN=emulator/qemu/work/qemu-8.2.2-clean \
  emulator/scripts/regen_qemu_patch.sh
```
