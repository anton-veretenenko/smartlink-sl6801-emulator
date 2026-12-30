"""USB HOST hardware-bay switch.

Maps the switch to the machine's ``usb-host`` QOM property.  When ON, the
emulated PC host drives the SL6801 USB device controller: it sends SOF
frames (so the stock firmware can detect a PC and show the connection
options), then resets, enumerates and exposes the Mass-Storage BOT/SCSI
channel on the QEMU-side host socket.  Turning it OFF disconnects the
virtual PC; the stock card-reader screen then sees the USB host leave.
"""

from __future__ import annotations

NAME = "usb_host"

_TRUTHY = {"1", "true", "yes", "on", "enabled", "enable"}


def _to_bool(value) -> bool:
    if isinstance(value, str):
        return value.strip().lower() in _TRUTHY
    return bool(value)


def apply(emu, value) -> dict:
    on = _to_bool(value)
    shown = "ON" if on else "OFF"
    try:
        emu._qom_set("usb-host", on)
    except Exception as exc:  # noqa: BLE001 - QMP/QOM may be unavailable
        return {
            "value": on,
            "shown": shown,
            "applied": False,
            "note": f"usb-host QOM hook unavailable: {exc}",
        }
    return {"value": on, "shown": shown, "applied": True}
