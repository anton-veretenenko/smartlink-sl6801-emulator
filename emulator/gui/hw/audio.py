"""Audio switch: routes the emulated speaker to the host audio device.

Unlike the other hardware-bay switches this one does not touch a guest
register: the firmware always drives its own DAC.  The switch only gates
the *host* side of the pipeline (miniaudio playback), so a user can mute
the emulator without stopping the guest.  The same flag decides whether a
video recording gets the firmware audio track.
"""

from __future__ import annotations

NAME = "audio"

TRUTHY = {"1", "true", "on", "yes", "enable", "enabled"}
FALSY = {"0", "false", "off", "no", "disable", "disabled"}


def _normalize(value) -> bool:
    if isinstance(value, bool):
        return value
    if isinstance(value, (int, float)):
        return bool(value)
    text = str(value).strip().lower()
    if text in TRUTHY:
        return True
    if text in FALSY:
        return False
    raise ValueError("audio must be a boolean")


def apply(emu, value) -> dict:
    enabled = _normalize(value)
    engine = getattr(emu, "audio", None)
    if engine is None:
        return {
            "value": enabled,
            "shown": "ON" if enabled else "OFF",
            "applied": False,
            "note": "audio engine is not attached",
        }
    status = engine.set_enabled(enabled)
    return {
        "value": enabled,
        "shown": "ON" if enabled else "OFF",
        "applied": True,
        "audio": status,
        "note": status.get("error") if enabled and not status.get("playing") else None,
    }
