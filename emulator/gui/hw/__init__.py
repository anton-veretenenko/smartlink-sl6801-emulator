"""Hardware-bay switch handlers.

A module named after the switch (``hw.charging``, ``hw.battery``,
``hw.rtc``, ``hw.headphones``) may expose:

    NAME: str
    def apply(emu, value) -> dict

``apply`` must return at least ``{"value": normalized, "shown": "..."}``;
``applied``/``todo``/``note`` are optional.  ``emu`` is the
:class:`runner.Emulator` instance and provides ``_qom_set(name, value)``
for talking to QEMU.

Modules are optional: a switch without a module falls back to the generic
state-only behaviour in ``Emulator.set_switch``.
"""

from __future__ import annotations

import importlib


def apply_switch(emu, name: str, value):
    """Return the module result, or None when the switch has no handler."""
    try:
        mod = importlib.import_module(f"hw.{name}")
    except ModuleNotFoundError:
        return None
    fn = getattr(mod, "apply", None)
    if fn is None:
        return None
    return fn(emu, value)
