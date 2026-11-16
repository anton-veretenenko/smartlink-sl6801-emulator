#!/usr/bin/env python3
"""PyInstaller entry point for the standalone SL6801 GUI.

In a frozen build all Python modules live inside the PyInstaller archive,
while QEMU, images, GDB and the web assets are shipped next to the binary
under ``data/`` and ``bin/``.  The runner already supports environment
overrides for every path, so the entry point only wires them up.
"""

from __future__ import annotations

import os
import sys
from pathlib import Path


def _bundle_base() -> Path:
    if getattr(sys, "frozen", False):
        return Path(sys.executable).resolve().parent
    return Path(__file__).resolve().parent


def _set(name: str, value: Path) -> None:
    if value and str(value):
        os.environ.setdefault(name, str(value))


BASE = _bundle_base()


def _data_dir(base: Path) -> Path:
    """Locate assets in onedir (data/), PyInstaller 6 (_internal/data/)
    and onefile (_MEIPASS/data) layouts."""
    candidates = [
        base / "data",
        base / "_internal" / "data",
        Path(getattr(sys, "_MEIPASS", base)) / "data",
    ]
    for candidate in candidates:
        if (candidate / "gui" / "static").is_dir():
            return candidate
    return base / "data"


DATA = _data_dir(BASE)

if getattr(sys, "frozen", False):
    _set("SL6801_GUI_DIR", DATA / "gui")
    _set("SL6801_ROOT", DATA)
    _set("SL6801_EMU", DATA / "emulator")
    _set("SL6801_PATCH", DATA / "emulator" / "scripts" / "m2_tasks_local.gdb")
    _set("SL6801_INSPECT", DATA / "emulator" / "tools" / "inspect_dump.py")
    _set("QEMU", BASE / "bin" / "qemu-system-arm")
    _set("ROM", DATA / "images" / "rom.bin")
    _set("ROM_STUB", DATA / "firmware" / "rom_stub.bin")
    _set("FLASH", DATA / "flash" / "dump.bin")
    _set("GUI_RUN_DIR", BASE / "run")
    _set("GDB", BASE / "bin" / "gdb" / "arm-none-eabi-gdb")
    _set("SL6801_GDB_LIB", BASE / "bin" / "gdb" / "lib")
    bank = DATA / "images" / "bank_00400000.bin"
    if bank.is_file():
        _set("BANK004", bank)
else:
    repo = Path(__file__).resolve().parent.parent.parent
    sys.path.insert(0, str(repo / "emulator" / "gui"))

from server import main  # noqa: E402  (import after env setup)

if __name__ == "__main__":
    main()
