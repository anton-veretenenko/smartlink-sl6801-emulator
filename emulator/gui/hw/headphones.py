"""Hardware-bay handler: headphone jack (HEADPHONES switch).

The stock firmware derives the earphone state from ``/dev/exti`` (see
``pcm_open`` at ``0xD6A518`` and the ``earphoone_exist`` read around
``0xD6A5D2``).  The EXTI driver itself is not part of the CPU0 image, so
there is no plain MMIO register the firmware polls at runtime.  The
emulator therefore provides two things:

* ``jack-present`` QOM property on ``/machine``.  It stores the state and
  mirrors it as bit 8 of CPLD status ``0x40085000 + 0x98`` (the emulated
  jack line).
* A firmware-level event injection helper.  It calls the stock key-event
  poster ``FUN_00cff374(task=1, payload)`` so MainTask receives the same
  ``cmd = 3`` message the real EXTI/audio path would produce and prints
  ``-earphone check is %x``.

The injection needs the guest's gdbstub.  It is skipped (and reported in
``note``) when QEMU is not running or ``arm-none-eabi-gdb`` is missing.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import threading
from pathlib import Path

NAME = "headphones"
_LOCK = threading.Lock()

# Scratch RAM for the injected call.  0x00400000..0x004FFFFF is unused on
# CPU0 (the runner uses only 0x00400100 for its ViewTask cave).  The FIRST
# address holds the two-word payload, the second one a `bx lr` return stub.
_PAYLOAD_ADDR = 0x00401000
_RETURN_ADDR = 0x00401100

# MainTask selector (see task table at 0x81D464).
_MAIN_TASK_SEL = 1
# FUN_00cff374 - key-event poster: builds `{0, sel, 3, ...}` and sends it.
_POST_KEY_EVENT = 0xCFF375
# Global log level.  MainTask prints `-earphone check is %x` only at 1.
_LOG_LEVEL_ADDR = 0x00823C89


def _norm(value) -> bool:
    if isinstance(value, str):
        return value.strip().lower() in ("1", "true", "on", "yes", "in")
    return bool(value)


def _find_gdb() -> Path | None:
    candidates: list[Path] = []
    env_gdb = os.environ.get("GDB")
    if env_gdb:
        candidates.append(Path(env_gdb))
    found = shutil.which("arm-none-eabi-gdb")
    if found:
        candidates.append(Path(found))
    root = Path(__file__).resolve().parents[3]
    candidates.append(
        root
        / "tools"
        / "arm-toolchain"
        / "arm-gnu-toolchain-13.3.rel1-x86_64-arm-none-eabi"
        / "bin"
        / "arm-none-eabi-gdb"
    )
    for cand in candidates:
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    return None


def _gdb_env() -> dict:
    env = dict(os.environ)
    libdir = Path("/tmp/opencode/lib")
    if libdir.is_dir():
        old = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = str(libdir) + ((":" + old) if old else "")
    return env


def _inject_event(emu, present: bool) -> tuple[bool, str]:
    """Deliver the stock MainTask key event (cmd=3) via the guest gdbstub."""
    port = getattr(emu, "gdb_port", None)
    if not port:
        return False, "no gdb port"
    gdb = _find_gdb()
    if gdb is None:
        return False, "arm-none-eabi-gdb not found"

    script = f"""set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote 127.0.0.1:{port}
interrupt
set $s_pc = $pc
set $s_sp = $sp
set $s_lr = $lr
set $s_r0 = $r0
set $s_r1 = $r1
set $s_r2 = $r2
set $s_r3 = $r3
set $s_r4 = $r4
set $s_r5 = $r5
set $s_r6 = $r6
set $s_r7 = $r7
set $s_r8 = $r8
set $s_r9 = $r9
set $s_r10 = $r10
set $s_r11 = $r11
set $s_r12 = $r12
set $s_log = *(unsigned char*)0x{_LOG_LEVEL_ADDR:08x}
set {{unsigned short}}0x{_RETURN_ADDR:08x} = 0x4770
break *0x{_RETURN_ADDR:08x}
set {{unsigned int}}0x{_PAYLOAD_ADDR:08x} = {1 if present else 0}
set {{unsigned int}}0x{_PAYLOAD_ADDR + 4:08x} = 0
set {{unsigned char}}0x{_LOG_LEVEL_ADDR:08x} = 1
set $r0 = {_MAIN_TASK_SEL}
set $r1 = 0x{_PAYLOAD_ADDR:08x}
set $lr = 0x{_RETURN_ADDR + 1:08x}
set $pc = 0x{_POST_KEY_EVENT:08x}
continue
set $pc = $s_pc
set $sp = $s_sp
set $lr = $s_lr
set $r0 = $s_r0
set $r1 = $s_r1
set $r2 = $s_r2
set $r3 = $s_r3
set $r4 = $s_r4
set $r5 = $s_r5
set $r6 = $s_r6
set $r7 = $s_r7
set $r8 = $s_r8
set $r9 = $s_r9
set $r10 = $s_r10
set $r11 = $s_r11
set $r12 = $s_r12
set {{unsigned char}}0x{_LOG_LEVEL_ADDR:08x} = $s_log
detach
quit
"""
    tmp = Path("/tmp/opencode")
    if not tmp.is_dir():
        tmp = Path(tempfile.mkdtemp(prefix="sl6801-hw-"))
    script_path = tmp / "headphones-inject.gdb"
    try:
        script_path.write_text(script)
        proc = subprocess.run(
            [str(gdb), "-q", "-batch", "-x", str(script_path)],
            env=_gdb_env(),
            capture_output=True,
            text=True,
            timeout=20,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        return False, f"gdb failed: {exc}"
    if proc.returncode != 0:
        tail = (proc.stderr or proc.stdout or "").strip().splitlines()[-1:]
        return False, "gdb: " + (tail[0] if tail else f"rc={proc.returncode}")
    return True, ""


def apply(emu, value) -> dict:
    present = _norm(value)
    shown = "IN" if present else "OUT"

    with _LOCK:
        try:
            emu._qom_set("jack-present", present)
        except Exception as exc:  # noqa: BLE001 - QMP may be down while stopped
            return {
                "value": present,
                "shown": shown,
                "applied": False,
                "note": f"qom-set jack-present failed: {exc}",
            }

        ok, why = _inject_event(emu, present)
    result = {
        "value": present,
        "shown": shown,
        "applied": True,
        "event": "injected" if ok else "state-only",
    }
    if not ok:
        result["note"] = why
    return result
