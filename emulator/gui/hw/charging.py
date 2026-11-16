"""CHARGING / VBUS hardware-bay switch.

The switch maps to the machine's ``pmu-vbus`` QOM property.  The setter
updates PMU register 0x2A bit 2 (vbus in) and also raises the matching
PMU event in register 0x30 (bit 3 = vbus in, bit 4 = vbus out) plus a
one-millisecond pulse on NVIC IRQ 3.  The stock driver only re-reads
0x2A and re-evaluates the cached charger state when that event arrives;
without it the "charging" state (and the battery-icon animation) never
stops after VBUS is switched off.

See ``hw/README.md`` for the module contract and
``emulator/docs/pmu.md`` for the PMU register map and event bits.
"""

from __future__ import annotations

NAME = "charging"

_TRUTHY = {"1", "true", "yes", "on", "on.", "high", "enabled", "enable"}


def _to_bool(value) -> bool:
    """Normalize JSON/UI values (bool, 0/1, "0"/"1", "on"/"off", ...)."""
    if isinstance(value, str):
        return value.strip().lower() in _TRUTHY
    return bool(value)


def apply(emu, value) -> dict:
    on = _to_bool(value)
    shown = "ON" if on else "OFF"
    try:
        emu._qom_set("pmu-vbus", on)
    except Exception as exc:  # QmpError/RuntimeError and similar QOM failures
        return {
            "value": on,
            "shown": shown,
            "applied": False,
            "note": f"pmu-vbus QOM hook unavailable: {exc}",
        }
    return {"value": on, "shown": shown, "applied": True}
