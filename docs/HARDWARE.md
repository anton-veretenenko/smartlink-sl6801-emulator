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
0x40000000  system / clocks
0x40009000  audio codec / DMA
0x40080000  I2C (touch)
0x40081000  SPI (panel)
0x40085000  CPLD / PMU / backlight
0x40095000  LCD controller (DBI)
0x40096000  key ADC (10 channels)
```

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
