"""Hardware-bay RTC DATE / TIME switch.

The switch accepts a local wall-clock string in ``YYYY-MM-DD HH:MM`` or
``YYYY-MM-DD HH:MM:SS`` form (a ``T`` separator is accepted too) and
programs QEMU's RTC override:

    rtc-epoch  = Unix time (local timezone, uint32)
    rtc-override = true

With the override enabled the firmware sees the requested time and it
keeps ticking with virtual time.  An empty value (or ``off`` / ``host``)
returns the guest to the host clock.
"""

from __future__ import annotations

import re
from datetime import datetime

NAME = "rtc"

_FORMATS = ("%Y-%m-%d %H:%M:%S", "%Y-%m-%d %H:%M")
_SHAPE = re.compile(r"\d{4}-\d{2}-\d{2} \d{2}:\d{2}(?::\d{2})?")
_CANONICAL = "%Y-%m-%dT%H:%M:%S"
_SHOWN = "%Y-%m-%d %H:%M:%S"
_UINT32_MAX = 0xFFFFFFFF


def _parse(text: str) -> datetime:
    if not _SHAPE.fullmatch(text):
        raise ValueError(
            f"invalid RTC value {text!r}: expected YYYY-MM-DD HH:MM "
            "or YYYY-MM-DD HH:MM:SS"
        )
    for fmt in _FORMATS:
        try:
            return datetime.strptime(text, fmt)
        except ValueError:
            continue
    raise ValueError(
        f"invalid RTC date/time {text!r}: expected YYYY-MM-DD HH:MM "
        "or YYYY-MM-DD HH:MM:SS"
    )


def apply(emu, value) -> dict:
    """Set the guest RTC from a local date/time string, or release it."""
    text = "" if value is None else str(value).strip()
    if text.lower() in ("", "off", "host"):
        try:
            emu._qom_set("rtc-override", False)
        except (RuntimeError, OSError) as exc:
            return {
                "value": "",
                "shown": "host clock",
                "applied": False,
                "note": f"RTC QOM hook unavailable: {exc}",
            }
        return {"value": "", "shown": "host clock", "applied": True}

    # Accept both the ISO ``T`` separator and the space separator.
    dt = _parse(text.replace("T", " ", 1))
    epoch = int(dt.timestamp())
    if not 0 <= epoch <= _UINT32_MAX:
        raise ValueError(
            f"invalid RTC value {text!r}: outside the uint32 Unix-time range "
            "(1970-01-01 .. 2106-02-07)"
        )

    canonical = dt.strftime(_CANONICAL)
    shown = dt.strftime(_SHOWN)
    try:
        emu._qom_set("rtc-epoch", epoch)
        emu._qom_set("rtc-override", True)
    except (RuntimeError, OSError) as exc:
        return {
            "value": canonical,
            "shown": shown,
            "applied": False,
            "note": f"RTC QOM hook unavailable: {exc}",
        }
    return {"value": canonical, "shown": shown, "applied": True}
