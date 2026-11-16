# ROM images

Local (not necessarily redistributable) firmware images used by the emulator.

| File | Source | Size | SHA256 |
|---|---|---:|---|
| `rom.bin` | mask ROM dumped from the SL6801 with `smtlink_dump` | `0x5C000` | `61058f11fa16db397726b29b6dcc4f0435347b710baf5f21e34649be8774adf6` |

`rom.bin` is the internal mask ROM (`0x00000000..0x0005C000`), not the SPI
NOR flash dump (`smartlink_flash/dump.bin`).
