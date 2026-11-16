"""Battery-level Hardware Bay switch.

Writes the battery code into PMU register 0x2E through the machine QOM
property ``pmu-battery-code`` and reports the derived voltage/percentage.

The percentage table is the 11-point table from flash ``0xCDB52C``:
3350, 3550, 3600, 3650, 3700, 3750, 3800, 3900, 4000, 4100, 4300 mV,
each point 10 % apart (0..100 %).

The stock firmware does **not** interpolate from the lower table point:
``FUN_00d47300`` uses the upper table index as the base (``index * 10``)
and then adds ``(mV - table[index-1]) / step``.  That makes every point
above 3350 mV read one 10 % bracket higher than the naive table
interpolation (e.g. 0x55 = 4004 mV -> 89 %, not 80 %).  ``shown`` uses
that firmware conversion so the Hardware Bay log matches the device;
``percent`` keeps the linear table value used by the web UI.
"""

from __future__ import annotations

import time

NAME = "battery"

# Keep in sync with runner.BATT_MV / runner.BATT_PCT and static/app.js.
BATT_MV = [3350, 3550, 3600, 3650, 3700, 3750, 3800, 3900, 4000, 4100, 4300]
BATT_PCT = [0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100]


def battery_mv(code: int) -> float:
    """PMU 0x2E code -> millivolts (firmware formula at 0xCF94D4)."""
    return 2800.0 + (int(code) & 0x7F) * 14.173


def battery_percent(code: int) -> float:
    """PMU 0x2E code -> charge percentage, linear between table points."""
    mv = battery_mv(code)
    if mv <= BATT_MV[0]:
        return 0.0
    if mv >= BATT_MV[-1]:
        return 100.0
    for i in range(len(BATT_MV) - 1):
        if BATT_MV[i] <= mv <= BATT_MV[i + 1]:
            span = BATT_MV[i + 1] - BATT_MV[i]
            return BATT_PCT[i] + (mv - BATT_MV[i]) / span * 10.0
    return 0.0


def firmware_percent(code: int) -> int:
    """PMU 0x2E code -> percentage as the stock firmware computes it.

    Mirrors ``FUN_00d47300``: find the first table entry >= mV, then use
    that entry's index as the 10 % base while interpolating against the
    previous entry.  Values above 4300 mV clamp to 100 %.
    """
    mv = ((int(code) & 0x7F) * 0x375D + 2800000) // 1000
    if mv <= BATT_MV[0]:
        return 0
    index = 0
    while index < len(BATT_MV) and mv > BATT_MV[index]:
        index += 1
    if index >= len(BATT_MV):
        return 100
    if index - 1 < 9:
        lower = BATT_MV[index - 1]
        step = (BATT_MV[index] - lower) // 10
        if step == 0:
            step = 1
    else:
        lower = mv
        step = 1
    percent = index * 10 + max(0, (mv - lower) // step)
    percent = min(100, percent)
    # FUN_00cf94d4 -> FUN_d47300 returns percent*365/100, then the
    # battery callback FUN_d121d4 divides it back by 3.65 with integer
    # truncation.  Both truncations are visible on screen (e.g. 4004 mV
    # -> 90 -> 328 -> 89 %).
    scaled = (percent * 0x16D) // 100
    return (scaled * 100) // 365


def _normalize(value) -> int:
    try:
        code = int(value)
    except (TypeError, ValueError) as exc:
        raise ValueError("battery must be an integer code 0..127") from exc
    if not 0 <= code <= 127:
        raise ValueError("battery code must be in 0..127")
    return code


def apply(emu, value) -> dict:
    """Apply a battery code 0..127 to the emulated PMU."""
    code = _normalize(value)
    mv = battery_mv(code)
    pct = battery_percent(code)
    fw_pct = firmware_percent(code)
    shown = f"0x{code:02X} / {int(mv)} mV / {fw_pct}% (fw)"

    try:
        emu._qom_set("pmu-battery-code", code)
        # While VBUS is present the FIRM freezes the sampled percentage in
        # charge state 1, so a slider move alone does not retarget the
        # status-bar animation.  Briefly drop and restore VBUS: the PMU
        # out/in events make the driver re-sample 0x2E and restart the
        # charge animation for the new level.  The GUI switch itself stays
        # ON (this only toggles the QOM vbus line).
        charging = bool(emu.switches.get("charging", False))
        if charging:
            emu._qom_set("pmu-vbus", False)
            time.sleep(0.5)
            emu._qom_set("pmu-vbus", True)
    except Exception as exc:  # QMP/QOM unavailable: keep state-only behaviour.
        return {
            "value": code,
            "shown": shown,
            "percent": round(pct, 1),
            "fw_percent": fw_pct,
            "applied": False,
            "note": f"pmu-battery-code QOM unavailable: {exc}",
        }

    return {
        "value": code,
        "shown": shown,
        "percent": round(pct, 1),
        "fw_percent": fw_pct,
        "applied": True,
    }
