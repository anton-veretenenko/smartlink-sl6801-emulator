# Hardware

| Item | Value | Evidence |
|---|---|---|
| SoC | Smartlink SL6801 (Shenzhen Shenju / 云P3) | package marking + firmware strings |
| Core | ARM Cortex-M4F class, Thumb-2, VFP | VFP instructions in FIRM |
| Flash | 2 MiB SPI NOR (Puya P25Q16 class) | JEDEC/REMS `85 14`, size probe |
| SRAM | `0x00800000` window, 512 KiB class | stack `0x0086B470`, BSS |
| Mask ROM | ~0x5C000 bytes at `0x00000000` | calls from bootloader |
| XIP | `0x00C00000`..`0x00E00000` | pointer histogram |
| Display | 128×160 RGB565, SPI/DBI + DMA | panel init and framebuffer |
| Touch | CST726 / CST816D, I²C (touch build); absent on the keys-only build | driver strings |
| Storage | microSD via SDIO, FAT32/exFAT | FatFs strings, USB card reader |
| Audio | internal KADC/DAC + DMA, external amp | `/dev/audio*`, codec registers |
| Keys | ADC ladder + PMU power; layout differs per build | key table `0xC46284` |
| Bluetooth | on-die radio, vendor Classic+LE host stack | strings, register window |
| USB | `301A:2801` card reader, `301A:2800` boot ROM | observed |

## Memory map (high level)

```
0x00000000  mask ROM (~0x5C000)
0x00800000  SRAM window (code/data/heap/stack)
0x00C00000  XIP flash window (2 MiB)
0x40000000  system / core id
0x40001000  DMA controller (8 channels; channel 1 is the LCD path)
0x40009000  audio codec / DMA
0x40010000  Bluetooth RF register banks (0x40010000 / 0x40011000)
0x40020000  Bluetooth baseband control and channel RAM (0x40030000)
0x40040000  USB 2.0 full-speed device controller (MUSB-style)
0x40080000  clock controller, PLLs and clock gates (ACK 0x60..0x68, REQ 0x70..0x78)
0x40081000  GPIO / SPI pins
0x40084000  PWM (channel 3 = backlight)
0x40085000  CPLD / PMU / RTC / backlight
0x40089000  I2C master (CST726/CST816D touch)
0x40095000  LCD controller (DBI) and DCS stream
0x40096000  key ADC (10 channels)
```

Clock gates use id 0..95: gate `0x21` is DMA/LCD-DMA, `0x44` PWM,
`0x54` key ADC and `0x5C` LCDC.  A gate is active when its bit is set in
both the REQ and ACK words; reads of a clock-gated peripheral return zero
and writes are ignored while the gate is off.

## Buttons

The stock ladder at flash `0xC46284` maps raw ADC values to keycodes:
`0x43` NEXT, `0x20` VOL+, `0x36` VOL−, `0x42` PREV, `0x38` SD detect.
The power key is a PMU event (`0x31`), not part of the ladder.

The two stock builds use the same controller but different layouts:

- **Touch build:** the ladder carries PREV/NEXT/VOL+/VOL−; the UI is driven
  by the panel.
- **Keys-only build (GC9106):** `Forward` (UP) and `Backward` (DOWN) map to
  raw `0x0000..0x03FF` and `0x0400..0x06FF`, `Back` to `0x0700..0x0EFF`;
  a short PMU `power` press is `Select`, a long one turns the screen off.
  Volume keys are on the ladder as well (`M` VOL+, `Vol` VOL−).

`bank_00400000.bin` is not needed to run the stock firmware in the
single-core model; the known dump is all zeroes and belongs to context-2.
