# Architecture

## Boot chain

```
mask ROM
  -> HLKJ bootloader (RAM 0x00804C00, entry 0x00820001)
     -> FIRM image (XIP 0x00C00000)
        -> RAM block + XIP application
```

The bootloader checks the `HLKJ`/`CONFIG` headers and CRC16. The stock
image contains UI, media and Bluetooth code in one address space; there is
no separate SDK partition.

## Emulator

`emulator/qemu/smartlink_sl6801.c` implements the machine:

- CPU and SRAM windows, SPI NOR flash, mask ROM load;
- clock controller with PLL lock bits and REQ/ACK clock gates that actually
  gate the modeled KADC, DMA/LCD-DMA, PWM and LCDC blocks;
- LCD controller and DCS parser (`CASET`, `RASET`, `RAMWR`, ...), panel RAM
  for ST7735S/GC9106, power/sleep/booster state, backlight gating and LCD
  DMA ordering checks;
- touch (CST726/CST816D over I²C);
- SD/MMC and FatFs block device;
- audio DMA and codec, PCM tap to the host;
- key ADC, GPIO pads, CPLD/PMU (including `+0x98` busy/ready handshakes and
  read-modify-write state), RTC, backlight;
- SPI NOR write-enable/status latch, generic 8-channel DMA with SRAM address
  limit and completions/IRQs, CPU-rate-limited `-icount freq=`;
- USB 2.0 full-speed device controller (`0x40040000`) plus an emulated PC
  host (descriptors, BOT/SCSI, card-reader flow);
- on-die Bluetooth RF/baseband register windows, IRQ26 and an HLE bridge to
  a virtual Classic headset (A2DP/SBC capture, AVRCP);
- SRAM ownership tracking, write tracing and conflict reporting;
- QOM properties and GUI API for switches, keys, screenshots, audio.

## GUI

`emulator/gui` is a Python HTTP server with a vanilla JS frontend. It serves
the live framebuffer, exposes switches and key/touch injection, records
audio, captures PNG screenshots and records video via the browser.

## Stock firmware

The stock image is a single XIP monolith: FreeRTOS, LVGL 8, FatFs, media
codecs and the Bluetooth host stack. The emulator does not modify the image
on disk; it applies a few volatile patches in guest RAM at boot (ViewTask /
context-2 wakeups, DSP write stubs) so the single-core model can run it.
Custom firmware images are detected and skip the stock ViewTask/HLE patches.

## Firmware project

The custom firmware is a separate project and is not part of this
repository.
