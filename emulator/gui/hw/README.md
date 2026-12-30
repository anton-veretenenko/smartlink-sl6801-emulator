# Hardware-bay switch modules

Each switch can have a Python module `hw/<name>.py` that talks to QEMU via
QOM.  The dispatcher is `hw/__init__.py`; `Emulator.set_switch()` calls it
before falling back to state-only handling.

Module contract:

```python
NAME = "battery"

def apply(emu, value) -> dict:
    # validate/normalize value, call emu._qom_set(...)
    # return {"value": normalized, "shown": "0x55 / 4004 mV", "applied": True}
    ...
```

`emu._qom_set(prop, value)` sends QMP `qom-set` to `/machine`.

Existing QOM properties:

| property | type | meaning |
|---|---|---|
| `pmu-vbus` | bool | VBUS/charging bit (PMU reg 0x2A bit 2) |
| `pmu-battery-code` | uint32 | PMU reg 0x2E battery code |
| `power-button` | string | `press` / `release` / `long` |
| `kadc-raw-ch0..9`, `kadc-raw` | uint32 | key-ADC channel results |
| `touch-x`, `touch-y`, `touch-pressed`, `touch-gesture` | | CST816D |
| `backlight-on` | bool | panel backlight on/off |
| `backlight-level` | uint32 | PWM3 brightness 0..100, 0 = off |
| `jack-present` | bool | headphone jack state |
| `rtc-override` | bool | use `rtc-epoch` instead of host time |
| `rtc-epoch` | uint32 | Unix time for the override |
| `usb-host` | bool | enable the emulated PC host (USB card-reader flow) |
| `audio-volume` | uint32 | audio output volume |
| `gpio-in-mask0..3`, `gpio-in-value0..3` | uint32 | external GPIO pad drive masks/values |

If a QOM property is missing the module should return
`{"applied": False, "note": "..."}` instead of crashing.
