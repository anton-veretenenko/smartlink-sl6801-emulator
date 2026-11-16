"""Volume slider for the Hardware Bay.

The firmware manager at ``0x81BBA8+0x2C`` is the real volume control.  It
moves in 5-point steps and writes the player byte at
``*(0x81CB5C)+0x7AB0`` when the media path is open.  This handler:

* writes the QOM ``audio-volume`` property (the player byte, plus the
  model fallback while no track is open);
* reconciles the firmware manager through real KADC VOL+/VOL- key pulses,
  because the QOM setter alone leaves ``+0x2C`` stale;
* falls back to the host playback gain only when the model is missing.

``runner.audio_volume_state`` reads the guest RAM byte directly, so VOL
keys and the right-side firmware OSD move the slider on the next poll.
"""

from __future__ import annotations

NAME = "volume"
VOLUME_STEP = 5


def _normalize(value) -> int:
    try:
        volume = int(value)
    except (TypeError, ValueError) as exc:
        raise ValueError("volume must be an integer 0..100") from exc
    if not 0 <= volume <= 100:
        raise ValueError("volume must be in 0..100")
    # FUN_00CFF0EC only has 5-point steps (clamped to 0..100).
    return int(round(volume / VOLUME_STEP)) * VOLUME_STEP


def apply(emu, value) -> dict:
    volume = _normalize(value)
    shown = "MUTE" if volume == 0 else f"{volume}%"

    engine = getattr(emu, "audio", None)
    applied = False
    note = ""
    qom_ok = False

    try:
        emu._qom_set("audio-volume", volume)
        qom_ok = True
        applied = True
    except Exception as exc:  # noqa: BLE001 - model may not expose it yet
        note = f"audio-volume QOM unavailable: {exc}"

    reconcile = getattr(emu, "set_firmware_volume", None)
    if reconcile is not None:
        try:
            if reconcile(volume):
                manager = getattr(emu, "firmware_volume_manager", None)
                actual = manager() if manager is not None else None
                if actual is not None:
                    volume = actual
                    shown = "MUTE" if volume == 0 else f"{volume}%"
                applied = True
            else:
                note = note or "firmware volume manager did not follow the keys"
        except Exception as exc:  # noqa: BLE001 - never break the slider
            note = note or f"firmware volume keys unavailable: {exc}"

    if engine is not None and not qom_ok:
        # Fallback: the firmware gain is not available, attenuate the host
        # stream.  With the model present the guest already scales the PCM,
        # so applying the host gain too would square the attenuation.
        engine.set_volume(volume)
        applied = True

    return {
        "value": volume,
        "shown": shown,
        "applied": applied,
        "volume": volume,
        "note": note or None,
    }
