"""Backlight-level Hardware Hub control.

The stock firmware drives the panel backlight through the PWM controller at
``0x40084000``.  Channel 3 (base ``0x40084080``) stores the duty cycle and
period in one register:

    +0x04: period << 16 | duty

with period = 48000 and duty = level * 480, where level is 0..100
(``FUN_00D4235C``).  ``0`` is off and ``100`` is full brightness.

The module exposes the level to QEMU through the machine QOM property
``backlight-level``.  QEMU keeps the register value in sync, so the guest
reads back the same value and a firmware-side change is visible to the GUI
through ``qom-get``.
"""

from __future__ import annotations

NAME = "backlight"

PERIOD = 48000
DUTY_STEP = 480


def _normalize(value) -> int:
    try:
        level = int(value)
    except (TypeError, ValueError) as exc:
        raise ValueError("backlight must be an integer 0..100") from exc
    if not 0 <= level <= 100:
        raise ValueError("backlight must be in 0..100")
    return level


def apply(emu, value) -> dict:
    """Apply a backlight level 0..100 (0 turns the panel off)."""
    level = _normalize(value)
    shown = "OFF" if level == 0 else f"{level}%"

    try:
        emu._qom_set("backlight-level", level)
    except Exception as exc:  # QMP/QOM unavailable: keep state-only behaviour.
        return {
            "value": level,
            "shown": shown,
            "applied": False,
            "note": f"backlight-level QOM unavailable: {exc}",
        }

    return {
        "value": level,
        "shown": shown,
        "applied": True,
        "on": level > 0,
        "level": level,
        "duty": level * DUTY_STEP,
        "period": PERIOD,
    }
