#!/usr/bin/env python3
"""SL6801 emulator runner: QEMU lifecycle, ViewTask patch, QMP frame capture.

This module is the only place that talks to QEMU.  It is intentionally
dependency-free apart from Pillow (used to encode 128x160 RGB565 frames as
PNG).  The design follows the proven scripts in emulator/scripts/:

  * QEMU starts normally and the machine patches ViewTask inside the
    emulator (``viewtask-local=on``), so no external GDB is needed;
  * the legacy ``m2_tasks_local.gdb`` path is still available as a fallback
    with ``SL6801_GDB_PATCH=1`` (QEMU is then started with ``-S`` and a
    dedicated GDB port);
  * the framebuffer window at 0x50000000 is read with QMP ``pmemsave`` at
    ~30 fps and converted to PNG for the browser.

Keeping all runtime state in emulator/gui/run/ means the GUI cannot disturb
other emulator runs or the QEMU build tree.
"""

from __future__ import annotations

import hashlib
import io
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile

from hw import apply_switch as apply_hw_switch
import threading
import time
from collections import deque
from datetime import datetime
from pathlib import Path

from PIL import Image

from audio import AudioEngine
import sdcard

# --------------------------------------------------------------------------
# Paths and constants
# --------------------------------------------------------------------------

_THIS_DIR = Path(__file__).resolve().parent
# Frozen standalone builds override these to point at the data directory
# (the Python modules live inside the PyInstaller archive, the assets do not).
GUI_DIR = Path(os.environ.get("SL6801_GUI_DIR", str(_THIS_DIR)))
ROOT = Path(os.environ.get("SL6801_ROOT", str(_THIS_DIR.parent.parent)))
EMU = Path(os.environ.get("SL6801_EMU", str(ROOT / "emulator")))


def _read_version() -> str:
    """Return the emulator build version from version.txt.

    The file lives next to the GUI sources in a checkout and is copied into
    the bundle by the standalone build.  ``SL6801_VERSION`` overrides it.
    """
    override = os.environ.get("SL6801_VERSION")
    if override:
        return override.strip()
    for candidate in (
        GUI_DIR / "version.txt",
        _THIS_DIR / "version.txt",
        ROOT / "emulator" / "gui" / "version.txt",
    ):
        try:
            text = candidate.read_text(encoding="utf-8").strip()
        except OSError:
            continue
        if text:
            return text.splitlines()[0].strip()
    return "dev"


APP_VERSION = _read_version()

QEMU_VERSION = os.environ.get("QEMU_VERSION", "8.2.2")
# Fixed instruction-rate limit for the emulated Cortex-M4 cores.  The
# stock T90026 runs its core at 192 MHz (384 MHz core PLL / 2).  QEMU is
# normally unthrottled, so FreeRTOS tick-based load percentages are far too
# low.  With -icount freq=... each guest instruction advances virtual time
# by 1/freq s; align=on,sleep=off paces that virtual clock to wall time.
# QEMU's icount counts instructions, not cycles: a typical Cortex-M4 mix
# averages ~1.5 cycles per instruction, so 192 MHz / 1.5 gives the same
# ~128 MIPS instruction budget as the real core.  Override either value
# with SL6801_CPU_FREQ_HZ / SL6801_CPU_CPI; FREQ=0 disables the limiter.
CPU_FREQ_HZ = int(os.environ.get("SL6801_CPU_FREQ_HZ", "192000000") or "0")
CPU_CPI = float(os.environ.get("SL6801_CPU_CPI", "1.5") or "1.5")
CPU_ICOUNT_HZ = int(CPU_FREQ_HZ / CPU_CPI) if CPU_FREQ_HZ > 0 and CPU_CPI > 0 else 0
QEMU = Path(
    os.environ.get(
        "QEMU",
        str(EMU / "qemu" / "work" / f"qemu-{QEMU_VERSION}" / "build" / "qemu-system-arm"),
    )
)
ROM = Path(os.environ.get("ROM", str(EMU / "images" / "rom.bin")))
ROM_STUB = Path(os.environ.get("ROM_STUB", str(EMU / "firmware" / "build" / "rom_stub.bin")))
FLASH = Path(os.environ.get("FLASH", str(ROOT / "smartlink_flash" / "dump.bin")))
BANK004 = Path(os.environ.get("BANK004", str(EMU / "images" / "bank_00400000.bin")))

RUN_DIR = Path(os.environ.get("GUI_RUN_DIR", str(GUI_DIR / "run")))
DUMP_DIR = RUN_DIR / "dumps"
SCREENSHOT_DIR = EMU / "screenshots"
PATCH_SOURCE = Path(os.environ.get(
    "SL6801_PATCH", str(EMU / "scripts" / "m2_tasks_local.gdb")))
INSPECT_TOOL = Path(os.environ.get(
    "SL6801_INSPECT", str(EMU / "tools" / "inspect_dump.py")))

FB_ADDR = 0x50000000
FB_W, FB_H = 128, 160
FB_BYTES = FB_W * FB_H * 2
DEFAULT_FPS = int(os.environ.get("GUI_FPS", "30"))

# The CST816D driver mirrors X in software: the value it hands to LVGL is
# ``tp_hor - sensor_x`` (``tp_hor`` is 128 on this panel, see tp_drv_msg_handler
# 0x00d67df4).  The QOM properties, however, represent the *sensor* value, so
# a screen coordinate must be converted back to sensor space before injection.
# A short press must also survive at least one 20 ms device poll and one LVGL
# input read; otherwise a quick click can be seen only as "released".
# Keep this below the firmware's long-press threshold (the UI emits
# LONG_PRESSED_REPEAT instead of SHORT_CLICKED around 100 ms), while still
# spanning two 20 ms CST816D polls.
TOUCH_MIN_HOLD_S = 0.05
TOUCH_TAP_SLOP = 20          # px, matches the CST816D driver gesture threshold
TOUCH_LONG_PRESS_S = 0.12    # firmware turns a longer press into LONG_PRESSED
TOUCH_TAP_MS = 0.06          # auto-release a still finger to force SHORT_CLICKED
TOUCH_GESTURE_TAP = 0x0C

GDB_PORT_BASE = int(os.environ.get("GUI_GDB_PORT", "12500"))
HTTP_PORT_BASE = int(os.environ.get("GUI_HTTP_PORT", "8765"))
AUDIO_PORT_BASE = int(os.environ.get("GUI_AUDIO_PORT", "18600"))
USB_PORT_BASE = int(os.environ.get("GUI_USB_PORT", "18620"))

# ViewTask is patched inside QEMU by default (machine property
# viewtask-local=on); no external arm-none-eabi-gdb is started.  Set
# SL6801_GDB_PATCH=1 to fall back to the legacy m2_tasks_local.gdb path.
GDB_PATCH_FALLBACK = os.environ.get("SL6801_GDB_PATCH", "0") == "1"

# Set to 0 to boot without the audio device (firmware audio block stays an
# unimplemented stub).  The device itself lives in smartlink_audio.c and is
# attached with -device sl6801-audio,chardev=audio0,id=snd0.
AUDIO_DEVICE_READY = os.environ.get("SL6801_AUDIO_DEVICE", "1") == "1"

# GUI log retention.  The panel used to keep only 300 entries (and /api/log
# returned 120), so real diagnostics were gone within seconds.  Keep at least
# 4 MiB of text server-side; the browser mirrors the same budget locally.
LOG_MAX_BYTES = int(os.environ.get("GUI_LOG_MAX_BYTES", str(4 * 1024 * 1024)))
LOG_MAX_ENTRIES = int(os.environ.get("GUI_LOG_MAX_ENTRIES", "200000"))

# 11-point battery table from flash 0xCDB52C (mV -> 0..100 % in 10 % steps).
BATT_MV = [3350, 3550, 3600, 3650, 3700, 3750, 3800, 3900, 4000, 4100, 4300]
BATT_PCT = [0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100]

# Key-ADC ladder (docs/adc.md, docs/input-audio-map.md).  The firmware picks
# the first table threshold greater than the raw sample, so these are the
# *sample* values for the volume windows, not the keycodes 0x20/0x36:
#   raw 0x150..0x2BF -> keycode 0x20 (VOL+), raw 0x2C0..0x38F -> 0x36.
KADC_IDLE = 0x0FFF
KADC_SD_DETECT = 0x0F00
KADC_VOL_UP = 0x0200
KADC_VOL_DOWN = 0x0300
KADC_NEXT = 0x0020           # keycode 0x43 (RIGHT / NEXT / OK)
KADC_PREV = 0x0700           # keycode 0x42 (LEFT / PREV)
KADC_KEY_HOLD_S = 0.12       # one 20 ms scan + UI event, no key repeat
KADC_VOLUME_KEYS = {"vol_up": KADC_VOL_UP, "vol_down": KADC_VOL_DOWN}
KADC_NAV_KEYS = {"left": KADC_PREV, "right": KADC_NEXT, "ok": KADC_NEXT}

# Keys-only stock build (GC9106 panel, no touchscreen).  Its ADC ladder has
# only two navigation windows and a separate back window; SELECT is the
# short POWER press and UP/DOWN move through the list:
#   raw 0x0000..0x03FF -> forward (UP), 0x0400..0x06FF -> backward (DOWN),
#   0x0700..0x0EFF -> BACK (the same window also carries mode/record).
KADC_KEY_ONLY_FWD = 0x0020
KADC_KEY_ONLY_BACK = 0x0504
KADC_KEY_ONLY_EXIT = 0x0700
KADC_KEY_ONLY_KEYS = {
    "up": KADC_KEY_ONLY_FWD,
    "right": KADC_KEY_ONLY_FWD,
    "down": KADC_KEY_ONLY_BACK,
    "left": KADC_KEY_ONLY_BACK,
    "back": KADC_KEY_ONLY_EXIT,
    "menu": KADC_KEY_ONLY_EXIT,
}
KEY_ONLY_SELECT_HOLD_S = 0.12

# T90026 no-touch stock: four-way navigation.  KADC up/down: raw 0x0600 ->
# keycode 0x25 (Up), raw 0x0020 -> 0x45 (Down).  The shared GPIO3.12 pin
# carries Left (active-high 0x42) and Right (active-low 0x43) keys; the stock
# key_io driver switches this pin's pull mode (0xB/0x5) before each read.
T90026_KADC_KEYS = {
    "up": 0x0600,
    "down": 0x0020,
    "vol_up": 0x0600,
    "vol_down": 0x0020,
}
T90026_GPIO_BIT = 1 << 12       # GPIO port 3, pin 12 (port+0x10 input)
T90026_GPIO_LEFT = T90026_GPIO_BIT   # active-high keycode 0x42
T90026_GPIO_RIGHT = 0                 # active-low keycode 0x43

# Firmware volume (docs/audio.md §9.1).  The manager is the source of truth
# for the keys; the player object byte is what the DSP actually scales.
FW_VOLUME_MANAGER = 0x0081BBA8
FW_VOLUME_MANAGER_OFFSET = 0x2C
FW_AUDIO_PATH_PTR = 0x0081CB5C
FW_AUDIO_VOLUME_OFFSET = 0x7AB0
FW_VOLUME_STEP = 5

DEFAULT_SWITCHES = {
    "charging": True,
    "battery": 85,          # PMU register 0x2E, low 7 bits
    "backlight": 100,       # PWM channel 3 brightness, 0..100 (0 = off)
    "audio": False,         # host speaker / audio track in recordings
    "volume": 70,           # host playback gain 0..100 (mirrors firmware volume)
    "headphones": False,
    "touch": True,
    "usb_host": False,
    "sd_card": False,
    "power": True,
    "screen_border": False,
    "rtc": "",              # local ISO date/time string, filled at startup
}

# Filled lazily by _build_rgb_lut().
_RGB_LUT: list[bytes] | None = None


def _build_rgb_lut() -> list[bytes]:
    """RGB565 LE -> 3 raw RGB bytes, indexed by the 16-bit word."""
    lut = [b""] * 65536
    for v in range(65536):
        r = ((v >> 11) & 0x1F) * 255 // 31
        g = ((v >> 5) & 0x3F) * 255 // 63
        b = (v & 0x1F) * 255 // 31
        lut[v] = bytes((r, g, b))
    return lut


def rgb565_to_png(raw: bytes) -> bytes:
    """Convert 128x160 RGB565 little-endian to a PNG byte string."""
    global _RGB_LUT
    if len(raw) < FB_BYTES:
        raw = raw + b"\x00" * (FB_BYTES - len(raw))
    if _RGB_LUT is None:
        _RGB_LUT = _build_rgb_lut()
    vals = struct.unpack("<%dH" % (FB_W * FB_H), raw[:FB_BYTES])
    rgb = b"".join(_RGB_LUT[v] for v in vals)
    img = Image.frombytes("RGB", (FB_W, FB_H), rgb)
    buf = io.BytesIO()
    img.save(buf, "PNG", compress_level=1)
    return buf.getvalue()


def _host_rtc_iso() -> str:
    return datetime.now().strftime("%Y-%m-%dT%H:%M:%S")


def _port_free(port: int) -> bool:
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        s.bind(("127.0.0.1", port))
        return True
    except OSError:
        return False
    finally:
        s.close()


def next_free_port(start: int, limit: int = 100) -> int:
    for port in range(start, start + limit):
        if _port_free(port):
            return port
    raise RuntimeError(f"no free TCP port in {start}..{start + limit - 1}")


def battery_mv(code: int) -> float:
    return 2800.0 + (int(code) & 0x7F) * 14.173


def battery_percent(code: int) -> float:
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


# --------------------------------------------------------------------------
# QMP client
# --------------------------------------------------------------------------


class QmpError(RuntimeError):
    pass


class QmpClient:
    """Minimal QMP client (greeting + capabilities + execute)."""

    def __init__(self, path: str | Path, connect_timeout: float = 8.0):
        self.path = str(path)
        self.sock: socket.socket | None = None
        self.file = None
        self._lock = threading.Lock()
        self._connect(connect_timeout)

    def _connect(self, timeout: float) -> None:
        deadline = time.monotonic() + timeout
        last_err: Exception | None = None
        while time.monotonic() < deadline:
            try:
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                sock.settimeout(5.0)
                sock.connect(self.path)
                self.sock = sock
                self.file = sock.makefile("rwb", buffering=0)
                break
            except OSError as exc:  # socket not created yet
                last_err = exc
                time.sleep(0.05)
        else:
            raise QmpError(f"QMP socket {self.path} not available: {last_err}")

        self._read_obj()  # greeting
        self.execute("qmp_capabilities")

    def _read_obj(self) -> dict:
        assert self.file is not None
        while True:
            line = self.file.readline()
            if not line:
                raise QmpError("QMP connection closed")
            line = line.strip()
            if not line.startswith(b"{"):
                continue
            try:
                obj = json.loads(line)
            except json.JSONDecodeError:
                continue
            if "event" in obj:
                continue  # asynchronous event, not a command reply
            return obj

    def execute(self, name: str, arguments: dict | None = None) -> dict:
        with self._lock:
            if self.file is None:
                raise QmpError("QMP client is closed")
            cmd = {"execute": name}
            if arguments is not None:
                cmd["arguments"] = arguments
            try:
                self.file.write((json.dumps(cmd) + "\n").encode("utf-8"))
                reply = self._read_obj()
            except (OSError, ValueError) as exc:
                raise QmpError(f"QMP {name} failed: {exc}") from exc
            if "error" in reply:
                raise QmpError(f"QMP {name}: {reply['error']}")
            return reply.get("return", {})

    def close(self) -> None:
        with self._lock:
            try:
                if self.file:
                    self.file.close()
            except OSError:
                pass
            try:
                if self.sock:
                    self.sock.close()
            except OSError:
                pass
            self.file = None
            self.sock = None


# --------------------------------------------------------------------------
# Firmware image validation (HLKJ header + partition table)
# --------------------------------------------------------------------------


def validate_flash_image(path: Path) -> dict:
    """Validate a full SPI NOR dump with emulator/tools/inspect_dump.py."""
    import importlib.util

    if not INSPECT_TOOL.is_file():
        raise ValueError("firmware validator is missing (emulator/tools/inspect_dump.py)")
    spec = importlib.util.spec_from_file_location("sl_inspect_dump", INSPECT_TOOL)
    if spec is None or spec.loader is None:
        raise ValueError("cannot load firmware validator")
    mod = importlib.util.module_from_spec(spec)
    try:
        spec.loader.exec_module(mod)
        report = mod.Dump(path).as_dict()
    except Exception as exc:  # noqa: BLE001
        raise ValueError(f"validator failed: {exc}") from exc

    errors = list(report.get("errors") or [])
    size = int(report.get("size") or 0)
    if size != mod.FLASH_SIZE:
        errors.append(f"size 0x{size:X} != full flash 0x{mod.FLASH_SIZE:X}")
    parts = report.get("partitions") or []
    if not any(p.get("name") == "FIRM" for p in parts):
        errors.append("no FIRM partition")
    if errors:
        raise ValueError("invalid dump: " + "; ".join(str(e) for e in errors[:5]))
    return {
        "size": size,
        "boot": {
            "magic": (report.get("boot") or {}).get("magic"),
            "entry": (report.get("boot") or {}).get("entry"),
            "length": (report.get("boot") or {}).get("length"),
            "crc_ok": (report.get("boot") or {}).get("header_crc_ok"),
        },
        "partitions": [
            {"name": p.get("name"), "offset": p.get("offset"), "size": p.get("size")}
            for p in parts
        ],
        "firm": {
            "load_to_ram": (report.get("firm") or {}).get("load_to_ram"),
            "load_length": (report.get("firm") or {}).get("load_length"),
            "load_crc_ok": (report.get("firm") or {}).get("load_crc_ok"),
        },
    }


# --------------------------------------------------------------------------
# Emulator manager
# --------------------------------------------------------------------------


class Emulator:
    def __init__(self, fps: int = DEFAULT_FPS, autostart: bool = True):
        self.fps_target = max(1, min(60, int(fps)))
        self.lock = threading.RLock()
        self.op_lock = threading.Lock()
        self._op_active = False
        self._op_thread: threading.Thread | None = None
        self.stop_event = threading.Event()

        self.state = "stopped"
        self.error = ""
        self.proc: subprocess.Popen | None = None
        self.qmp: QmpClient | None = None
        self.gdb_port = 0
        self.qmp_path = ""
        self.qemu_log_path: Path | None = None
        self._qemu_log = None
        self._qemu_pump: threading.Thread | None = None
        self.started_at = 0.0
        self.stopping = False
        self._gdb_proc: subprocess.Popen | None = None

        self.frame_png: bytes | None = None
        self.frame_raw: bytes | None = None
        self.frame_seq = 0
        self.frame_times: deque[float] = deque(maxlen=180)
        self.last_frame_at = 0.0
        self.capture_thread: threading.Thread | None = None
        self.capture_error = ""

        self.logs: deque[dict] = deque(maxlen=LOG_MAX_ENTRIES)
        self.log_seq = 0
        self._log_bytes = 0
        self.switches = dict(DEFAULT_SWITCHES)
        self.switches["rtc"] = _host_rtc_iso()
        self.last_key = ""
        self.pressed_keys: set[str] = set()
        self._wake_backlight: int | None = None
        self.key_injection_ok: bool | None = None
        self.key_note = "not tried yet"
        self.last_screenshot: dict | None = None
        # Public builds ship no vendor images.  Prefer the user's uploaded
        # copies in DUMP_DIR when the bundled/env paths are missing.
        self.flash_path = FLASH if FLASH.is_file() else DUMP_DIR / "dump.bin"
        self.rom_path = ROM if ROM.is_file() else DUMP_DIR / "rom.bin"
        self.bank004_path = BANK004 if BANK004.is_file() else DUMP_DIR / "bank_00400000.bin"
        self.last_validation: dict = {}
        self.touch = {"x": 0, "y": 0, "pressed": False, "gesture": 0,
                      "action": "", "injected": False, "note": ""}
        # Touch injection bookkeeping: logical screen coords of the last down
        # and the monotonic timestamp used to enforce a minimum hold time.
        self._touch_lock = threading.Lock()
        self._touch_down_at = 0.0
        self._touch_start_raw: tuple[int, int] | None = None
        self._touch_last_raw: tuple[int, int] | None = None
        self._touch_auto_timer: threading.Timer | None = None
        self._touch_auto_active = False
        self.audio: AudioEngine | None = None
        self.audio_port = 0
        self.usb_port = 0
        self.sd_attached = False
        self.audio_qom_path = ""
        self.fw = self._firmware_info()

        RUN_DIR.mkdir(parents=True, exist_ok=True)
        SCREENSHOT_DIR.mkdir(parents=True, exist_ok=True)
        self._load_switches()
        self.log("BOOT", "SL6801 emulator console initialised", "dim")
        if autostart:
            self.start_async()

    # -- logging ---------------------------------------------------------

    def log(self, tag: str, message: str, level: str = "info") -> None:
        with self.lock:
            self.log_seq += 1
            entry = {
                "seq": self.log_seq,
                "t": time.time(),
                "clock": time.strftime("%H:%M:%S"),
                "tag": tag,
                "level": level,
                "message": message,
            }
            self.logs.append(entry)
            # Approximate serialized footprint; the goal is a stable memory
            # budget, not byte-exact accounting.
            self._log_bytes += len(tag) + len(message) + 64
            while self._log_bytes > LOG_MAX_BYTES and len(self.logs) > 1:
                old = self.logs.popleft()
                self._log_bytes -= len(old["tag"]) + len(old["message"]) + 64
            if self._log_bytes < 0:
                self._log_bytes = 0

    def recent_logs(self, limit: int | None = 60) -> list[dict]:
        with self.lock:
            if limit is None or limit <= 0:
                return list(self.logs)
            return list(self.logs)[-limit:]

    # -- firmware log mirror ---------------------------------------------

    def _log_firmware(self, text: str) -> None:
        """Append one firmware/QEMU console line to the GUI log panel."""
        low = text.lower()
        if any(k in low for k in ("panic", "fatal", "assert", "hardfault")):
            level = "error"
        elif any(
            k in low
            for k in (" err", "err(", "error", "fail", "timeout", "no memory", "abort")
        ):
            level = "warn"
        elif text.startswith(("[", "{", "<")):
            level = "dim"
        else:
            level = "info"
        self.log("FW", text[:240], level)

    def _pump_qemu_output(self, proc: subprocess.Popen, log_file) -> None:
        """Mirror QEMU/firmware stderr to qemu.log and the GUI log.

        The ROM ``printf`` is implemented by the emulated console device,
        which writes straight to QEMU's stderr.  Redirecting stdout+stderr to
        a pipe lets us keep the on-disk ``qemu.log`` *and* surface every line
        in the web log panel.  Consecutive identical lines (RTOS / PCM
        timeout spam) are collapsed so the panel stays readable.
        """
        stream = proc.stdout
        if stream is None:
            return
        last: str | None = None
        count = 0
        try:
            while True:
                raw = stream.readline()
                if not raw:
                    break
                try:
                    log_file.write(raw)
                    log_file.flush()
                except (OSError, ValueError):
                    pass
                text = raw.decode("utf-8", "replace").replace("\x00", "")
                text = text.strip("\r\n \t")
                if not text:
                    continue
                if text == last:
                    count += 1
                    continue
                if last is not None and count > 1:
                    self._log_firmware(f"… повтор ×{count}: {last}")
                last = text
                count = 1
                self._log_firmware(text)
            if last is not None and count > 1:
                self._log_firmware(f"… повтор ×{count}: {last}")
        finally:
            try:
                stream.close()
            except OSError:
                pass

    # -- persistent switches ---------------------------------------------

    @property
    def switches_path(self) -> Path:
        return RUN_DIR / "hw-state.json"

    def _load_switches(self) -> None:
        try:
            data = json.loads(self.switches_path.read_text())
            if isinstance(data, dict):
                for key in DEFAULT_SWITCHES:
                    if key in data:
                        self.switches[key] = data[key]
                if not self.switches.get("rtc"):
                    self.switches["rtc"] = _host_rtc_iso()
        except (OSError, ValueError):
            pass

    def _save_switches(self) -> None:
        try:
            payload = dict(self.switches)
            self.switches_path.write_text(json.dumps(payload, indent=2))
        except OSError as exc:
            self.log("HW", f"cannot persist switches: {exc}", "warn")

    # -- firmware info ---------------------------------------------------

    def _firmware_info(self) -> dict:
        path = getattr(self, "flash_path", FLASH)
        stock = path == FLASH
        info = {
            "label": "STOCK dump.bin" if stock else path.name,
            "version": "M2 / ViewTask-local",
            "hash": "n/a",
            "size": 0,
            "path": str(path),
            "uploaded": not stock,
        }
        try:
            st = path.stat()
            h = hashlib.sha256()
            with path.open("rb") as f:
                for chunk in iter(lambda: f.read(1 << 20), b""):
                    h.update(chunk)
            info.update(
                hash=h.hexdigest()[:12],
                size=st.st_size,
            )
        except OSError:
            pass
        return info

    # -- QEMU lifecycle --------------------------------------------------

    def _check_assets(self) -> None:
        missing = [str(p) for p in (self.rom_path, self.flash_path)
                   if not p.is_file()]
        if missing:
            raise RuntimeError("missing image(s): " + ", ".join(missing))
        if not QEMU.is_file() or not os.access(QEMU, os.X_OK):
            raise RuntimeError(
                f"QEMU not built: {QEMU}\n"
                "run emulator/scripts/build_qemu_m1.sh (the ./gui wrapper does this)"
            )
        if not ROM_STUB.is_file():
            self.log("QEMU", "building synthetic ROM stub (rom_stub.bin)", "warn")
            try:
                subprocess.run(
                    ["make", "-C", str(EMU / "firmware")],
                    cwd=str(ROOT),
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
            except (OSError, subprocess.SubprocessError) as exc:
                raise RuntimeError(f"cannot build rom_stub.bin: {exc}") from exc
            if not ROM_STUB.is_file():
                raise RuntimeError(f"rom_stub.bin still missing: {ROM_STUB}")

    def _gdb_command(self) -> list[str]:
        candidates = []
        if os.environ.get("GDB"):
            candidates.append(Path(os.environ["GDB"]))
        found = shutil.which("arm-none-eabi-gdb")
        if found:
            candidates.append(Path(found))
        toolchain = (
            ROOT
            / "tools"
            / "arm-toolchain"
            / "arm-gnu-toolchain-13.3.rel1-x86_64-arm-none-eabi"
            / "bin"
            / "arm-none-eabi-gdb"
        )
        candidates.append(toolchain)
        for cand in candidates:
            if cand and cand.is_file() and os.access(cand, os.X_OK):
                return [str(cand)]
        raise RuntimeError("arm-none-eabi-gdb not found (set GDB=/path/to/gdb)")

    def _gdb_env(self) -> dict:
        env = dict(os.environ)
        dirs = []
        bundled = os.environ.get("SL6801_GDB_LIB")
        if bundled and Path(bundled).is_dir():
            dirs.append(str(Path(bundled)))
        # Development fallback: extracted ncurses 5 libraries.
        if Path("/tmp/opencode/lib").is_dir():
            dirs.append("/tmp/opencode/lib")
        if dirs:
            old = env.get("LD_LIBRARY_PATH", "")
            env["LD_LIBRARY_PATH"] = ":".join(dirs + ([old] if old else []))
        return env

    def sd_image_path(self) -> Path | None:
        """Return the FAT32 image to attach, or None when the switch is OFF."""
        if not self.switches.get("sd_card"):
            return None
        try:
            return sdcard.ensure_image(RUN_DIR / "sd.img")
        except Exception as exc:  # noqa: BLE001 - keep the emulator bootable
            self.log("SD", f"cannot prepare sd.img: {exc}", "warn")
            return None

    def _machine_args(self) -> list[str]:
        machine = (
            f"smartlink-sl6801,rom={self.rom_path},rom-stub={ROM_STUB},"
            f"flash={self.flash_path},flash-nv={RUN_DIR / 'flash-nv.bin'}"
        )
        if self.bank004_path.is_file():
            machine += f",bank004={self.bank004_path}"
        machine += ",viewtask-local=" + ("off" if GDB_PATCH_FALLBACK else "on")
        machine += ",usb-host-chardev=usbhost0"
        if self._stock_variant() == "t90026":
            machine += ",gpio-model=on"
        sd_image = self.sd_image_path()
        with self.lock:
            self.sd_attached = sd_image is not None
        if sd_image is not None:
            # Only the presence of this property realizes the controller;
            # with the switch OFF the 0x40003000 window stays unimplemented
            # and the normal boot path is byte-for-byte unchanged.
            machine += f",sd-image={sd_image}"
        extra = os.environ.get("SL6801_MACHINE_EXTRA", "").strip()
        if extra:
            # Debug hook: append raw machine properties, e.g.
            # ``SL6801_MACHINE_EXTRA=trace-mmio=on``.
            machine += "," + extra.lstrip(",")
        # SysTick is driven from the 1 MHz external reference (LOAD=999).
        # The machine's old default was SYSCLK/8 = 3 MHz, which made every
        # tick 3x fast; keep the correct default unless explicitly overridden.
        if "refclk-hz=" not in machine:
            machine += ",refclk-hz=1000000"
        return [
            "-M",
            machine,
            "-rtc",
            "clock=host,base=localtime",
        ]

    def start(self) -> None:
        """Synchronously start QEMU and apply the ViewTask patch.

        The state stays ``starting`` for the whole boot patch; the UI only
        shows ``running`` after ViewTask was patched.  This also keeps the
        async operation serialiser from allowing a restart to overlap boot.
        """
        with self.lock:
            if self.state in ("running", "starting"):
                return
            self.state = "starting"
            self.error = ""
            self.capture_error = ""
            self.last_frame_at = 0.0
            self.stop_event.clear()

        proc: subprocess.Popen | None = None
        cap_thread: threading.Thread | None = None
        try:
            self._check_assets()
            self.gdb_port = next_free_port(GDB_PORT_BASE) if GDB_PATCH_FALLBACK else 0
            self.audio_qom_path = ""
            self.qmp_path = str(RUN_DIR / "qmp.sock")
            try:
                os.unlink(self.qmp_path)
            except FileNotFoundError:
                pass

            audio_args: list[str] = []
            if AUDIO_DEVICE_READY:
                self.audio_port = next_free_port(AUDIO_PORT_BASE)
                audio_args = [
                    "-chardev",
                    f"socket,id=audio0,host=127.0.0.1,port={self.audio_port},server=on,wait=off",
                    "-device",
                    "sl6801-audio,chardev=audio0,id=snd0",
                ]
            self.usb_port = next_free_port(USB_PORT_BASE)
            usb_args = [
                "-chardev",
                f"socket,id=usbhost0,host=127.0.0.1,port={self.usb_port},server=on,wait=off",
            ]

            cpu_limit_args: list[str] = []
            if CPU_ICOUNT_HZ > 0:
                cpu_limit_args = [
                    "-icount",
                    f"freq={CPU_ICOUNT_HZ},align=on,sleep=off",
                ]
            qemu_cmd = [
                str(QEMU),
                *self._machine_args(),
                *audio_args,
                *usb_args,
                *cpu_limit_args,
                "-display",
                "none",
                "-serial",
                "none",
            ]
            if GDB_PATCH_FALLBACK:
                # Legacy path: park the CPU and let GDB apply the patch.
                qemu_cmd += [
                    "-S",
                    "-gdb",
                    f"tcp:127.0.0.1:{self.gdb_port}",
                ]
            qemu_cmd += [
                "-qmp",
                f"unix:{self.qmp_path},server=on,wait=off",
            ]
            sd_image = self.sd_image_path()
            if sd_image is not None:
                self.log("SD", f"card attached: {sd_image} (128 MiB FAT32)")
            if GDB_PATCH_FALLBACK:
                self.log(
                    "QEMU",
                    f"booting (gdb fallback), gdb=:{self.gdb_port} "
                    f"qmp={Path(self.qmp_path).name}",
                )
            else:
                self.log(
                    "QEMU",
                    f"booting, ViewTask patch in QEMU, "
                    f"qmp={Path(self.qmp_path).name}"
                    + (f", CPU {CPU_FREQ_HZ // 1000000} MHz @ CPI {CPU_CPI:g}"
                       f" ({CPU_ICOUNT_HZ // 1000000} MIPS)"
                       if CPU_ICOUNT_HZ > 0 else ", CPU unthrottled"),
                )
            log_path = RUN_DIR / "qemu.log"
            self.qemu_log_path = log_path
            self._qemu_log = log_path.open("wb")
            proc = subprocess.Popen(
                qemu_cmd,
                cwd=str(ROOT),
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                start_new_session=True,
            )
            self._qemu_pump = threading.Thread(
                target=self._pump_qemu_output,
                args=(proc, self._qemu_log),
                name="qemu-log",
                daemon=True,
            )
            self._qemu_pump.start()
            with self.lock:
                self.proc = proc
                self.qmp = QmpClient(self.qmp_path, connect_timeout=8.0)
                self.started_at = time.time()
            self.log("QEMU", f"QMP online, pid={proc.pid}", "ok")
            self._apply_saved_switches()

            if AUDIO_DEVICE_READY:
                engine = AudioEngine(port=self.audio_port, run_dir=RUN_DIR)
                self.audio = engine
                engine.start()
                if bool(self.switches.get("audio")):
                    state = engine.set_enabled(True)
                    self.log(
                        "AUDIO",
                        "output on"
                        + (f" ({state.get('backend')})" if state.get("playing") else ""),
                        "ok" if state.get("playing") else "dim",
                    )

            # Start capture before GDB so the boot animation is visible.
            cap_thread = threading.Thread(
                target=self._capture_loop, name="qmp-capture", daemon=True
            )
            self.capture_thread = cap_thread
            cap_thread.start()

            self._apply_task_patch()

            if proc.poll() is not None:
                raise RuntimeError(f"QEMU exited during boot patch (rc={proc.returncode})")
            with self.lock:
                self.state = "running"
            if GDB_PATCH_FALLBACK:
                self.log("BOOT", "guest running, ViewTask patched local (gdb)", "ok")
            else:
                self.log("BOOT", "guest running, ViewTask patched local (qemu-side)", "ok")
        except Exception as exc:  # noqa: BLE001 - surfaced in the UI
            with self.lock:
                self.error = str(exc)
                self.state = "error"
            self.log("ERROR", str(exc), "error")
            self.stop_event.set()
            self._kill_qemu(proc)
            audio, self.audio = self.audio, None
            if audio is not None:
                try:
                    audio.stop()
                except Exception:  # noqa: BLE001
                    pass
            if cap_thread is not None and cap_thread.is_alive():
                cap_thread.join(timeout=5.0)
            with self.lock:
                self.capture_thread = None
                if self.qmp:
                    self.qmp.close()
                    self.qmp = None
                self.frame_png = None
                self.frame_raw = None
                self.frame_seq += 1
                self.frame_times.clear()
                self.last_frame_at = 0.0
            try:
                os.unlink(self.qmp_path)
            except (OSError, TypeError):
                pass
            raise

    def start_async(self) -> bool:
        if self.state in ("running", "starting"):
            return False
        return self._spawn_op(self.start, "start")

    def _spawn_op(self, fn, name: str) -> bool:
        with self.op_lock:
            if self._op_active:
                return False
            self._op_active = True

        def worker() -> None:
            try:
                fn()
            except Exception:  # already logged by start()/stop()
                pass
            finally:
                with self.op_lock:
                    self._op_active = False

        self._op_thread = threading.Thread(target=worker, name=f"op-{name}", daemon=True)
        self._op_thread.start()
        return True

    def _wait_gdb_listening(self, timeout: float = 8.0) -> None:
        """Wait until QEMU's gdbstub accepts TCP connections.

        QMP is created slightly earlier than the gdbstub on a fast restart;
        starting GDB too early results in a 10 s remote timeout, so probe the
        port first and retry the patch below.
        """
        deadline = time.monotonic() + timeout
        last: Exception | None = None
        while time.monotonic() < deadline:
            proc = self.proc
            if proc is not None and proc.poll() is not None:
                raise RuntimeError(f"QEMU exited before GDB was ready (rc={proc.returncode})")
            try:
                with socket.create_connection(("127.0.0.1", self.gdb_port), timeout=0.4):
                    time.sleep(0.15)
                    return
            except OSError as exc:
                last = exc
                time.sleep(0.05)
        raise RuntimeError(f"GDB port {self.gdb_port} is not listening: {last}")

    def _stock_variant(self) -> str:
        """Identify the player profile from the flash partition table.

        The FIRM partition size is stable across stock and port builds based
        on the same dump: 0x1950A0 touch, 0x194DE8 T90158 no-touch, 0x192B18
        T90026 no-touch.
        """
        try:
            with open(self.flash_path, "rb") as fh:
                head = fh.read(0xD020)
        except OSError:
            return "other"
        if len(head) < 0xD01C or head[0xD010:0xD014] != b"FIRM":
            return "other"
        size = int.from_bytes(head[0xD018:0xD01C], "little")
        if size == 0x1950A0:
            return "touch"
        if size == 0x194DE8:
            return "t90158"
        if size == 0x192B18:
            return "t90026"
        return "other"

    def _is_key_only_firmware(self) -> bool:
        """True for a stock GC9106 no-touch player (T90158 or T90026)."""
        return self._stock_variant() in ("t90158", "t90026")

    def _is_t90026_firmware(self) -> bool:
        """True for the T90026 no-touch player (KADC + GPIO3.12 keys)."""
        return self._stock_variant() == "t90026"

    def _is_custom_firmware(self) -> bool:
        """True when the flash image is our own build, not the stock dump.

        The custom firmware never executes the stock ViewTask/context-2
        code that the in-QEMU patch hooks, so waiting for its marker would
        always time out.
        """
        try:
            with open(self.flash_path, "rb") as fh:
                head = fh.read(0x200000)
        except OSError:
            return False
        return b"=== Smartlink SL6801 Firmware Starting ===" in head

    def _apply_task_patch(self) -> None:
        if GDB_PATCH_FALLBACK:
            self._apply_gdb_task_patch()
        elif self._is_custom_firmware():
            self.log(
                "BOOT",
                "custom firmware image: skipping the stock ViewTask patch",
                "warn",
            )
        else:
            self._wait_qemu_task_patch()

    def _wait_qemu_task_patch(self, timeout: float = 15.0) -> None:
        """Wait until the machine logs that the in-QEMU patch was applied.

        No GPIO/debug port is involved: QEMU writes
        ``VIEWTASK patched (qemu-side, <profile>)`` to its stderr
        (qemu.log) from the internal breakpoint callback.
        """
        log_path = self.qemu_log_path or (RUN_DIR / "qemu.log")
        marker = "VIEWTASK patched (qemu-side"
        deadline = time.monotonic() + timeout
        text = ""
        while time.monotonic() < deadline:
            proc = self.proc
            if proc is not None and proc.poll() is not None:
                raise RuntimeError(
                    f"QEMU exited before the ViewTask patch (rc={proc.returncode});"
                    f" see {log_path}"
                )
            try:
                text = log_path.read_text(errors="replace")
            except OSError:
                text = ""
            if marker in text:
                for line in text.splitlines():
                    if marker in line:
                        self.log("QEMU", line.strip()[:220], "dim")
                        break
                self.log("VIEWTASK", "patched (qemu-side)", "ok")
                return
            time.sleep(0.05)
        # The stock patch only exists for the stock firmware.  Any other
        # image (vendor variant, custom build, future dump) must still run:
        # if the guest is already rendering frames, boot it as-is.
        if self.frame_seq > 2:
            self.log(
                "VIEWTASK",
                f"patch did not apply in {timeout:.0f}s — starting the image "
                "as-is (no stock patch)",
                "warn",
            )
            return
        raise RuntimeError(
            "ViewTask qemu-side patch did not happen"
            f" within {timeout:.0f}s; see {log_path}"
        )

    def _apply_gdb_task_patch(self) -> None:
        if not PATCH_SOURCE.is_file():
            raise RuntimeError(f"GDB patch script missing: {PATCH_SOURCE}")
        script = PATCH_SOURCE.read_text()
        script = re.sub(
            r"target remote\s+:\d+", f"target remote :{self.gdb_port}", script, count=1
        )
        # A broken/stale connection must not stall startup for 10 seconds.
        script = script.replace("set remotetimeout 10", "set remotetimeout 3", 1)
        generated = RUN_DIR / "m2_tasks_local.gdb"
        generated.write_text(script)
        gdb = self._gdb_command()

        self._wait_gdb_listening()
        self.log("GDB", f"patching tasks on :{self.gdb_port} (waiting for boot)", "dim")
        cmd = [*gdb, "-q", "-batch", "-x", str(generated)]
        patch_log = RUN_DIR / "patch.log"

        text = ""
        rc = -1
        for attempt in range(1, 4):
            try:
                with patch_log.open("wb") as out:
                    self._gdb_proc = subprocess.Popen(
                        cmd,
                        cwd=str(ROOT),
                        stdout=out,
                        stderr=subprocess.STDOUT,
                        env=self._gdb_env(),
                    )
                    try:
                        rc = self._gdb_proc.wait(timeout=60)
                    except subprocess.TimeoutExpired:
                        self._gdb_proc.kill()
                        rc = -9
                    finally:
                        self._gdb_proc = None
            except OSError as exc:
                raise RuntimeError(f"cannot run GDB: {exc}") from exc

            text = ""
            try:
                text = patch_log.read_text(errors="replace")
            except OSError:
                pass
            if "VIEWTASK patched type=0" in text:
                break
            transient = "Connection timed out" in text or "Connection refused" in text
            if not transient or attempt == 3:
                break
            self.log("GDB", f"gdbstub not ready (attempt {attempt}), retrying", "warn")
            time.sleep(0.6)
            self._wait_gdb_listening()

        for line in text.strip().splitlines()[-12:]:
            if line.strip():
                self.log("GDB", line.strip()[:220], "dim")
        if "VIEWTASK patched type=0" not in text:
            detail = ""
            proc = self.proc
            if proc is not None and proc.poll() is not None:
                detail = f" (QEMU rc={proc.returncode})"
            raise RuntimeError(
                "ViewTask patch failed" + detail + f"; see {patch_log}"
            )
        self.log("GDB", f"ViewTask patched (gdb rc={rc})", "ok")

    def _kill_qemu(self, proc: subprocess.Popen | None = None) -> None:
        if proc is None:
            proc = self.proc
        if self.proc is proc:
            self.proc = None
        if proc is not None and proc.poll() is None:
            try:
                proc.terminate()
                proc.wait(timeout=2.0)
            except (OSError, subprocess.TimeoutExpired):
                try:
                    proc.kill()
                    proc.wait(timeout=2.0)
                except (OSError, subprocess.TimeoutExpired):
                    pass
        pump = self._qemu_pump
        if pump is not None:
            if pump.is_alive():
                pump.join(timeout=1.0)
            self._qemu_pump = None
        if getattr(self, "_qemu_log", None):
            try:
                self._qemu_log.close()
            except OSError:
                pass
            self._qemu_log = None

    def stop(self) -> None:
        with self.lock:
            if self.state == "stopped" and self.proc is None:
                return
            self.state = "stopping"
        self.stopping = True
        self.stop_event.set()

        gdb = self._gdb_proc
        if gdb is not None and gdb.poll() is None:
            try:
                gdb.kill()
            except OSError:
                pass

        self._kill_qemu()

        audio, self.audio = self.audio, None
        if audio is not None:
            try:
                audio.stop()
            except Exception:  # noqa: BLE001 - never block shutdown
                pass
            self.audio_port = 0

        if self.capture_thread and self.capture_thread.is_alive():
            self.capture_thread.join(timeout=5.0)
        self.capture_thread = None

        with self.lock:
            if self.qmp:
                self.qmp.close()
                self.qmp = None
            self.frame_png = None
            self.frame_raw = None
            self.frame_seq += 1
            self.frame_times.clear()
            self.last_frame_at = 0.0
            self.capture_error = ""
            self.state = "stopped"
            self.stopping = False
            self.pressed_keys.clear()
            self.sd_attached = False
            self.audio_qom_path = ""
        try:
            os.unlink(self.qmp_path)
        except (OSError, TypeError):
            pass
        self.log("QEMU", "stopped", "warn")

    def stop_async(self) -> bool:
        if self.state in ("stopped", "stopping"):
            return False
        return self._spawn_op(self.stop, "stop")

    def _restart_worker(self) -> None:
        self.stop()
        self.start()

    def restart_async(self) -> bool:
        if self.state in ("starting", "stopping"):
            return False
        return self._spawn_op(self._restart_worker, "restart")

    def shutdown(self) -> None:
        with self.lock:
            self.state = "stopping"
        self.stop()
        thread = self._op_thread
        if thread is not None and thread.is_alive() and thread is not threading.current_thread():
            thread.join(timeout=3.0)

    # -- frame capture ---------------------------------------------------

    def _capture_loop(self) -> None:
        fb_path = Path("/dev/shm/sl6801-gui-fb-%d.bin" % os.getpid())
        if not os.access("/dev/shm", os.W_OK):
            fb_path = RUN_DIR / "fb.bin"
        self.log("LCD", f"frame capture at {self.fps_target} fps", "dim")
        next_t = time.monotonic()
        failures = 0
        while not self.stop_event.is_set():
            now = time.monotonic()
            if now < next_t:
                if self.stop_event.wait(next_t - now):
                    break
                continue
            proc = self.proc
            if proc is not None and proc.poll() is not None:
                if self.state == "running":
                    self.log("QEMU", f"QEMU exited (rc={proc.returncode})", "error")
                    with self.lock:
                        self.state = "error"
                        self.error = f"QEMU exited with rc={proc.returncode}"
                break
            try:
                assert self.qmp is not None
                self.qmp.execute(
                    "pmemsave",
                    {"val": FB_ADDR, "size": FB_BYTES, "filename": str(fb_path)},
                )
                raw = fb_path.read_bytes()
                png = rgb565_to_png(raw)
                now2 = time.monotonic()
                with self.lock:
                    self.frame_raw = raw
                    self.frame_png = png
                    self.frame_seq += 1
                    self.frame_times.append(now2)
                    self.last_frame_at = now2
                    self.capture_error = ""
                failures = 0
            except (QmpError, OSError, ValueError) as exc:
                failures += 1
                if failures in (1, 30, 300):
                    self.capture_error = str(exc)
                    self.log("LCD", f"frame capture error: {exc}", "warn")
                if failures > 30 and self.stop_event.wait(0.2):
                    break

            now = time.monotonic()
            next_t += 1.0 / self.fps_target
            if next_t < now - 0.5:  # fell behind, resync instead of bursting
                next_t = now + 1.0 / self.fps_target
            if self.stop_event.is_set():
                break
        try:
            fb_path.unlink()
        except OSError:
            pass

    def measured_fps(self) -> float:
        now = time.monotonic()
        with self.lock:
            times = [t for t in self.frame_times if now - t <= 2.0]
        if len(times) < 2:
            return 0.0
        span = max(0.001, times[-1] - times[0])
        return round((len(times) - 1) / span, 1)

    # -- actions ---------------------------------------------------------

    def screenshot(self) -> dict:
        with self.lock:
            png = self.frame_png
            seq = self.frame_seq
        if not png:
            raise RuntimeError("no frame captured yet")
        name = "gui_" + time.strftime("%Y%m%d_%H%M%S") + ".png"
        path = SCREENSHOT_DIR / name
        tmp = path.with_suffix(".png.tmp")
        tmp.write_bytes(png)
        os.replace(tmp, path)
        shot = {
            "name": name,
            "path": str(path),
            "rel": os.path.relpath(path, ROOT),
            "url": f"/shot/{name}",
            "frame_seq": seq,
            "bytes": len(png),
        }
        with self.lock:
            self.last_screenshot = shot
        self.log("SHOT", f"saved {shot['rel']} ({len(png)} B)", "ok")
        return shot

    def dump_state(self) -> dict:
        """Describe the two files the emulator needs (flash + mask ROM)."""
        def one(path: Path, kind: str) -> dict:
            try:
                st = path.stat()
            except OSError:
                return {
                    "kind": kind,
                    "path": str(path),
                    "name": path.name,
                    "size": 0,
                    "ok": False,
                }
            return {
                "kind": kind,
                "path": str(path),
                "name": path.name,
                "size": st.st_size,
                "ok": path.is_file(),
            }

        flash = one(self.flash_path, "flash")
        rom = one(self.rom_path, "rom")
        missing = [item["kind"] for item in (flash, rom) if not item["ok"]]
        return {"flash": flash, "rom": rom, "missing": missing}

    def load_rom(self, data: bytes, filename: str) -> dict:
        """Persist an uploaded mask ROM (0x5C000 bytes) and restart QEMU."""
        expected = 0x5C000
        if len(data) != expected:
            raise ValueError(
                f"mask ROM must be {expected} bytes (0x5C000), got {len(data)}"
            )
        DUMP_DIR.mkdir(parents=True, exist_ok=True)
        path = DUMP_DIR / "rom.bin"
        tmp = path.with_suffix(".bin.tmp")
        tmp.write_bytes(data)
        os.replace(tmp, path)
        with self.lock:
            self.rom_path = path
        self.log("FW", f"loaded mask ROM {path.name} ({len(data)} B)", "ok")
        accepted = False
        if self.state in ("running", "starting"):
            accepted = self.restart_async()
        elif self.state in ("stopped", "error"):
            accepted = self.start_async()
        return {"rom": self.dump_state()["rom"], "restart": accepted}

    def load_firmware(self, data: bytes, filename: str) -> dict:
        """Persist an uploaded flash image or mask ROM and restart QEMU."""
        if not data:
            raise ValueError("empty firmware image")
        if len(data) > 16 * 1024 * 1024:
            raise ValueError("firmware too large (max 16 MiB)")
        if len(data) == 0x5C000:
            return self.load_rom(data, filename)
        safe = re.sub(r"[^A-Za-z0-9._-]", "_", (filename or "firmware.bin"))[:64]
        safe = safe or "firmware.bin"
        if len(data) == 0x200000:
            DUMP_DIR.mkdir(parents=True, exist_ok=True)
            path = DUMP_DIR / "dump.bin"
        else:
            path = RUN_DIR / f"firmware-{safe}"
        tmp = path.with_suffix(path.suffix + ".tmp")
        tmp.write_bytes(data)
        try:
            validation = validate_flash_image(tmp)
        except ValueError:
            try:
                tmp.unlink()
            except OSError:
                pass
            raise
        os.replace(tmp, path)
        with self.lock:
            self.flash_path = path
            self.fw = self._firmware_info()
            self.last_validation = validation
            # New image: drop the stale NV overlay so it is seeded from this flash.
            try:
                (RUN_DIR / "flash-nv.bin").unlink()
            except FileNotFoundError:
                pass
        self.log("FW", f"loaded {safe} ({len(data)} B); restarting with it", "ok")
        accepted = False
        if self.state in ("running", "starting"):
            accepted = self.restart_async()
        elif self.state in ("stopped", "error"):
            accepted = self.start_async()
        return {"fw": self.fw, "restart": accepted, "validation": validation}

    @staticmethod
    def _cst_gesture(start: tuple[int, int] | None,
                     end: tuple[int, int]) -> int:
        """Return a CST816D gesture code for a completed swipe/tap.

        The stock driver computes swipe direction itself from the sensor
        coordinates and ignores register 0x00, but keeping the register
        plausible makes the model easier to compare with the datasheet.
        """
        if start is None:
            return TOUCH_GESTURE_TAP
        dx = end[0] - start[0]
        dy = end[1] - start[1]
        if abs(dx) < TOUCH_TAP_SLOP and abs(dy) < TOUCH_TAP_SLOP:
            return TOUCH_GESTURE_TAP
        if abs(dx) >= abs(dy):
            return 0x04 if dx > 0 else 0x03   # right / left
        return 0x02 if dy > 0 else 0x01       # down / up

    def touch_event(self, x, y, action: str) -> dict:
        """Inject a CST816D touch event (down/move/up) via QOM hooks.

        ``x``/``y`` are logical screen coordinates (0..127, 0..159) as seen
        in the framebuffer.  The CST816D driver mirrors X before handing the
        point to LVGL, so the value written to the sensor register is
        ``128 - x``.
        """
        action = action if action in ("down", "move", "up", "cancel") else "move"
        try:
            x = max(0, min(FB_W - 1, int(x)))
            y = max(0, min(FB_H - 1, int(y)))
        except (TypeError, ValueError) as exc:
            raise ValueError("touch x/y must be integers") from exc

        # Sensor-space coordinate: tp_hor(128) - raw_x is what LVGL receives.
        raw_x = FB_W - x
        raw_y = y
        pressed = action in ("down", "move")

        with self.lock:
            touch_enabled = bool(self.switches.get("touch", True))
        if not touch_enabled:
            with self.lock:
                self.touch = {
                    "x": x, "y": y, "pressed": False, "gesture": 0,
                    "action": action, "injected": False,
                    "note": "touch injection is OFF",
                }
                snapshot = dict(self.touch)
            return snapshot

        injected = False
        note = "TODO HW: touch QOM hooks are not available"
        qmp = self.qmp
        with self._touch_lock:
            if action in ("move", "up"):
                self._touch_auto_active = False
                if self._touch_auto_timer is not None:
                    self._touch_auto_timer.cancel()
                    self._touch_auto_timer = None
            start = self._touch_start_raw
            last = self._touch_last_raw
            if action == "down":
                self._touch_down_at = time.monotonic()
                self._touch_start_raw = (raw_x, raw_y)
                self._touch_last_raw = (raw_x, raw_y)
                gesture = 0
            elif action == "up":
                # A pointer click can be shorter than one 20 ms CST816D poll.
                # Keep the finger logically down for a minimum time so the
                # driver (and LVGL) see both the pressed and released states.
                elapsed = time.monotonic() - self._touch_down_at
                if elapsed < TOUCH_MIN_HOLD_S:
                    time.sleep(TOUCH_MIN_HOLD_S - elapsed)
                gesture = self._cst_gesture(start, (raw_x, raw_y))
            else:
                self._touch_last_raw = (raw_x, raw_y)
                gesture = 0

            if qmp is not None:
                try:
                    # A quick flick can arrive as one down + up pair.  Feed
                    # the driver several intermediate move samples so both
                    # the CST816D swipe logic and LVGL's gesture detector see
                    # real motion, not a teleport.  app.js already sends move
                    # events for a real drag, so only fill the missing tail.
                    if (action == "up" and start is not None and last is not None
                            and last != (raw_x, raw_y)
                            and (abs(raw_x - start[0]) >= TOUCH_TAP_SLOP
                                 or abs(raw_y - start[1]) >= TOUCH_TAP_SLOP)):
                        dx = raw_x - last[0]
                        dy = raw_y - last[1]
                        steps = max(2, min(8, max(abs(dx), abs(dy)) // 6))
                        for i in range(1, steps):
                            ix = last[0] + round(dx * i / steps)
                            iy = last[1] + round(dy * i / steps)
                            qmp.execute("qom-set", {"path": "/machine", "property": "touch-x", "value": ix})
                            qmp.execute("qom-set", {"path": "/machine", "property": "touch-y", "value": iy})
                            qmp.execute("qom-set", {"path": "/machine", "property": "touch-gesture", "value": gesture})
                            qmp.execute("qom-set", {"path": "/machine", "property": "touch-pressed", "value": True})
                            time.sleep(0.012)
                    qmp.execute("qom-set", {"path": "/machine", "property": "touch-x", "value": raw_x})
                    qmp.execute("qom-set", {"path": "/machine", "property": "touch-y", "value": raw_y})
                    qmp.execute("qom-set", {"path": "/machine", "property": "touch-gesture", "value": gesture})
                    qmp.execute("qom-set", {"path": "/machine", "property": "touch-pressed", "value": pressed})
                    if (action == "up" and elapsed > TOUCH_LONG_PRESS_S
                            and gesture == TOUCH_GESTURE_TAP):
                        # The firmware already turned the press into
                        # LONG_PRESSED and will not emit SHORT_CLICKED on
                        # release, so buttons ignored a normal mouse click.
                        # Re-inject a crisp tap at the same point.
                        time.sleep(0.03)
                        qmp.execute("qom-set", {"path": "/machine", "property": "touch-x", "value": raw_x})
                        qmp.execute("qom-set", {"path": "/machine", "property": "touch-y", "value": raw_y})
                        qmp.execute("qom-set", {"path": "/machine", "property": "touch-pressed", "value": True})
                        time.sleep(0.05)
                        qmp.execute("qom-set", {"path": "/machine", "property": "touch-pressed", "value": False})
                    injected = True
                    note = ""
                    if action == "down":
                        # Most mouse clicks last 100-200 ms, which the
                        # firmware turns into LONG_PRESSED; buttons only act
                        # on SHORT_CLICKED.  Release the synthetic finger
                        # after a crisp tap unless a move arrives first.
                        self._touch_auto_active = True
                        if self._touch_auto_timer is not None:
                            self._touch_auto_timer.cancel()
                        self._touch_auto_timer = threading.Timer(
                            TOUCH_TAP_MS, self._touch_auto_release)
                        self._touch_auto_timer.daemon = True
                        self._touch_auto_timer.start()
                except QmpError as exc:
                    note = f"touch QOM hook unavailable: {exc}"
            self._touch_last_raw = (raw_x, raw_y)
            if action == "up":
                self._touch_start_raw = None

        with self.lock:
            self.touch = {
                "x": x, "y": y, "pressed": pressed, "gesture": gesture,
                "action": action, "injected": injected, "note": note,
                "raw_x": raw_x, "raw_y": raw_y,
            }
            snapshot = dict(self.touch)
        if action in ("down", "up"):
            self.log(
                "TOUCH",
                f"{action} @ screen {x},{y} (sensor {raw_x},{raw_y})"
                + (" (injected)" if injected else " (state only)"),
                "dim",
            )
        return snapshot

    def _apply_saved_switches(self) -> None:
        """Push persisted PMU/jack switches into QEMU after boot.

        Switch handlers update QOM only when the user moves a control, so a
        restart would otherwise start from the machine defaults.  Battery,
        charging and the headphone jack are cheap to re-apply; backlight is
        intentionally left to the firmware (it restores its own brightness).
        """
        with self.lock:
            values = (
                ("pmu-battery-code", int(self.switches.get("battery", 85) or 0)),
                ("pmu-vbus", bool(self.switches.get("charging", True))),
                ("jack-present", bool(self.switches.get("headphones", False))),
                ("usb-host", bool(self.switches.get("usb_host", False))),
            )
        applied = []
        for prop, value in values:
            try:
                self._qom_set(prop, value)
                applied.append(prop)
            except Exception as exc:  # noqa: BLE001 - never block boot
                self.log("HW", f"saved {prop} not applied: {exc}", "dim")
        if applied:
            self.log("HW", "applied saved: " + ", ".join(applied), "dim")

    def _qom_path(self, prop: str) -> str:
        """Resolve the object that owns ``prop``.

        Machine properties live on /machine; ``audio-volume`` belongs to the
        ``-device sl6801-audio,id=snd0`` instance, which QEMU parks under
        /machine/peripheral/snd0 (or an anonymous/unattached child).
        """
        if prop != "audio-volume":
            return "/machine"
        if self.audio_qom_path:
            return self.audio_qom_path
        qmp = self.qmp
        if qmp is None:
            raise RuntimeError("QEMU is not running")
        for base in ("/machine/peripheral", "/machine/peripheral-anon",
                     "/machine/unattached", "/machine"):
            try:
                items = qmp.execute("qom-list", {"path": base})
            except Exception:  # noqa: BLE001 - path may not exist
                continue
            for item in items or []:
                kind = str(item.get("type", ""))
                if (item.get("name") == "snd0"
                        or kind == "sl6801-audio"
                        or kind.endswith("<sl6801-audio>")):
                    self.audio_qom_path = base + "/" + item["name"]
                    return self.audio_qom_path
        raise RuntimeError("audio device is not attached")

    def _qom_set(self, prop: str, value) -> None:
        qmp = self.qmp
        if qmp is None:
            raise RuntimeError("QEMU is not running")
        qmp.execute("qom-set", {"path": self._qom_path(prop),
                                "property": prop, "value": value})

    def _qom_get(self, prop: str):
        qmp = self.qmp
        if qmp is None:
            raise RuntimeError("QEMU is not running")
        return qmp.execute("qom-get", {"path": self._qom_path(prop),
                                       "property": prop})

    def backlight_state(self) -> dict:
        """Read the live backlight state from QEMU (firmware or GUI writes)."""
        with self.lock:
            fallback = int(self.switches.get("backlight", 100) or 0)
        try:
            level = int(self._qom_get("backlight-level"))
            on = bool(self._qom_get("backlight-on"))
        except (RuntimeError, QmpError, OSError, ValueError) as exc:
            return {
                "on": fallback > 0,
                "level": max(0, min(100, fallback)),
                "duty": max(0, min(100, fallback)) * 480,
                "period": 48000,
                "source": "state",
                "note": str(exc),
            }
        level = max(0, min(100, level))
        with self.lock:
            # Keep the fallback/persistent view in sync with firmware writes
            # without rewriting hw-state.json on every poll.
            self.switches["backlight"] = level
        return {
            "on": bool(on) and level > 0,
            "level": level,
            "duty": level * 480,
            "period": 48000,
            "source": "qom",
        }

    def _kadc_idle(self) -> int:
        """Key-ladder release level that keeps SD card-detect asserted.

        On this board the same ladder carries the card-detect switch: a
        running QEMU with an SD image holds channel 1 at 0x0F00.  Returning
        to 0x0FFF would look like "card removed" and the FIRM would unmount
        it, so release VOL keys to the card-present level when attached.
        """
        return KADC_SD_DETECT if self.sd_attached else KADC_IDLE

    def firmware_volume_manager(self) -> int | None:
        """Current main-context firmware volume (0..100), or None."""
        if self._is_t90026_firmware():
            return None
        try:
            raw = self.debug_mem_read(
                FW_VOLUME_MANAGER + FW_VOLUME_MANAGER_OFFSET, 4
            )
        except (RuntimeError, QmpError, OSError, ValueError, TypeError):
            return None
        value = int.from_bytes(raw, "little")
        return value if 0 <= value <= 100 else None

    def firmware_volume_state(self) -> int | None:
        """Player volume byte, or the manager when no media path is open.

        The QOM ``audio-volume`` getter mirrors the player byte but keeps its
        own fallback when ``*0x81CB5C == 0``, so on the home screen it cannot
        see the firmware VOL keys.  Read guest RAM directly instead: this is
        the same byte ``FUN_00d17054`` uses for the DSP gain.
        """
        if self._is_t90026_firmware():
            return None
        span = FW_AUDIO_PATH_PTR - FW_VOLUME_MANAGER + 4
        try:
            blob = self.debug_mem_read(FW_VOLUME_MANAGER, span)
        except (RuntimeError, QmpError, OSError, ValueError, TypeError):
            return None
        path = int.from_bytes(blob[-4:], "little")
        if path:
            try:
                raw = self.debug_mem_read(path + FW_AUDIO_VOLUME_OFFSET, 1)
            except (RuntimeError, QmpError, OSError, ValueError, TypeError):
                raw = b""
            if raw:
                return min(int(raw[0]), 100)
        off = FW_VOLUME_MANAGER_OFFSET
        value = int.from_bytes(blob[off : off + 4], "little")
        return value if 0 <= value <= 100 else None

    def set_firmware_volume(self, volume: int) -> bool:
        """Drive the firmware manager to *volume* through the KADC key path.

        The QOM ``audio-volume`` setter writes the player byte only while a
        media path is open and never updates ``0x81BBA8+0x2C``.  A later VOL
        key would then jump back to the old manager value, so reconcile the
        manager with real key pulses.  Returns True when it reached the
        (5-step) target.
        """
        target = max(
            0,
            min(100, int(round(int(volume) / FW_VOLUME_STEP)) * FW_VOLUME_STEP),
        )
        current = self.firmware_volume_manager()
        if current is None:
            return False
        if current == target:
            return True
        if (target - current) % FW_VOLUME_STEP:
            # Guest values are normally on the 5-step grid, but do not spin
            # forever if something else wrote an arbitrary byte.
            steps = int(round((target - current) / FW_VOLUME_STEP))
            target = current + steps * FW_VOLUME_STEP
        for _ in range(25):
            current = self.firmware_volume_manager()
            if current is None:
                return False
            if current == target:
                return True
            up = target > current
            raw = KADC_VOL_UP if up else KADC_VOL_DOWN
            before = current
            try:
                self._qom_set("kadc-raw-ch1", raw)
                time.sleep(KADC_KEY_HOLD_S)
            except (RuntimeError, QmpError):
                return False
            finally:
                try:
                    self._qom_set("kadc-raw-ch1", self._kadc_idle())
                except (RuntimeError, QmpError):
                    pass
            time.sleep(0.03)  # let the scanner see the release
            current = self.firmware_volume_manager()
            if current is None:
                return False
            if (up and current <= before) or (not up and current >= before):
                # Another context (BT/FM) is selected; keys do not move +0x2C.
                return False
        return self.firmware_volume_manager() == target

    def audio_volume_state(self) -> int:
        """Firmware volume when guest RAM is readable, else the GUI value."""
        with self.lock:
            fallback = int(self.switches.get("volume", 70) or 0)
        if self._is_t90026_firmware():
            return max(0, min(100, fallback))
        value = self.firmware_volume_state()
        if value is None:
            try:
                value = int(self._qom_get("audio-volume"))
            except (RuntimeError, QmpError, OSError, ValueError, TypeError):
                return max(0, min(100, fallback))
        volume = max(0, min(100, value))
        with self.lock:
            self.switches["volume"] = volume
        return volume

    def audio_state(self) -> dict:
        """Live host-audio state (speaker + PCM transport)."""
        volume = self.audio_volume_state()
        engine = self.audio
        if engine is None:
            with self.lock:
                enabled = bool(self.switches.get("audio"))
            return {
                "enabled": enabled,
                "volume": volume,
                "connected": False,
                "playing": False,
                "backend": None,
                "error": None if not enabled else "audio model not available",
                "rate": 48000,
                "channels": 2,
                "bits": 16,
                "seconds": 0.0,
                "bytes": 0,
                "wav": "",
                "wav_error": None,
                "listeners": 0,
                "ring_bytes": 0,
            }
        state = engine.status()
        state["volume"] = volume
        return state

    def debug_hmp(self, command: str) -> str:
        """Run one HMP command through QMP (M1 diagnostics)."""
        qmp = self.qmp
        if qmp is None:
            raise RuntimeError("QEMU is not running")
        command = str(command or "").strip()
        if not command or len(command) > 512:
            raise ValueError("command must be 1..512 characters")
        return str(
            qmp.execute("human-monitor-command", {"command-line": command})
        )

    def debug_mem_read(self, addr: int, length: int) -> bytes:
        """Read guest physical memory through QMP (M1 diagnostics).

        ``pmemsave`` writes to a host file, so the data is staged in the
        run directory and removed right after reading it back.
        """
        qmp = self.qmp
        if qmp is None:
            raise RuntimeError("QEMU is not running")
        if not isinstance(addr, int) or addr < 0 or addr > 0xFFFFFFFF:
            raise ValueError("addr must be a 32-bit physical address")
        if not isinstance(length, int) or not 1 <= length <= 0x10000:
            raise ValueError("length must be 1..65536")
        fd, path = tempfile.mkstemp(prefix="mem-", dir=str(RUN_DIR))
        os.close(fd)
        try:
            qmp.execute(
                "pmemsave",
                {"val": addr, "size": length, "filename": path},
            )
            with open(path, "rb") as handle:
                return handle.read(length)
        finally:
            try:
                os.unlink(path)
            except OSError:
                pass

    # -- SRAM ownership / conflict instrumentation ----------------------

    def _sram_qmp(self, command: str, arguments: dict | None = None) -> dict:
        qmp = self.qmp
        if qmp is None:
            raise RuntimeError("QEMU is not running")
        return qmp.execute(command, arguments or {})

    def sram_region_add(self, name: str, addr: int, size: int,
                        policy: str = "watch") -> dict:
        """Declare a named SRAM range.

        ``policy`` is ``watch``/``allow`` (track writes, never conflict) or
        ``guard`` (track and record a conflict on every overlapping write).
        """
        reply = self._sram_qmp("sl6801-sram-region-add", {
            "name": str(name),
            "addr": int(addr),
            "size": int(size),
            "policy": str(policy),
        })
        return reply.get("region", reply)

    def sram_region_set_policy(self, name: str, policy: str) -> dict:
        """Change an existing region's policy (e.g. watch -> guard)."""
        reply = self._sram_qmp("sl6801-sram-region-set", {
            "name": str(name),
            "policy": str(policy),
        })
        return reply.get("region", reply)

    def sram_region_remove(self, name: str) -> dict:
        """Remove a declared SRAM region (unmaps the overlay when empty)."""
        return self._sram_qmp("sl6801-sram-region-remove", {"name": str(name)})

    def sram_regions(self) -> list[dict]:
        """Return all declared SRAM regions with counters/last writer."""
        reply = self._sram_qmp("sl6801-sram-list")
        return list(reply.get("regions", []))

    def sram_status(self) -> dict:
        """Return global SRAM instrumentation counters and ring status."""
        reply = self._sram_qmp("sl6801-sram-list")
        return dict(reply.get("status", {}))

    def sram_conflicts(self) -> list[dict]:
        """Return the bounded ring of guard-region conflicts (oldest first)."""
        reply = self._sram_qmp("sl6801-sram-conflicts")
        return list(reply.get("conflicts", []))

    def sram_writes(self, region: str | None = None,
                    limit: int = 0) -> list[dict]:
        """Return recent instrumented SRAM writes (requires trace enabled)."""
        args: dict = {}
        if region:
            args["region"] = str(region)
        if limit and int(limit) > 0:
            args["limit"] = int(limit)
        reply = self._sram_qmp("sl6801-sram-writes", args)
        return list(reply.get("writes", []))

    def sram_clear(self, what: str = "all") -> dict:
        """Clear SRAM state: conflicts/writes/stats/regions/all."""
        return self._sram_qmp("sl6801-sram-clear", {"what": str(what)})

    def sram_config(self, trace: bool | None = None,
                    conflict_stop: bool | None = None) -> dict:
        """Enable/disable write-ring tracing and stop-at-first-conflict."""
        args: dict = {}
        if trace is not None:
            args["trace"] = bool(trace)
        if conflict_stop is not None:
            args["conflict_stop"] = bool(conflict_stop)
        reply = self._sram_qmp("sl6801-sram-config", args)
        return dict(reply.get("status", {}))

    def sram_set_trace(self, enabled: bool) -> dict:
        return self.sram_config(trace=bool(enabled))

    def sram_set_conflict_stop(self, enabled: bool) -> dict:
        return self.sram_config(conflict_stop=bool(enabled))

    def _set_power_switch(self, on: bool, note: str = "") -> bool:
        """Update the simulated DEVICE POWER rail and persist it.

        The C model has no rail QOM property, so this switch is a GUI/state
        contract.  A POWER key press uses it to lift the ``POWER OFF``
        overlay; see :meth:`press_key`.  Returns True when the value changed.
        """
        on = bool(on)
        with self.lock:
            if bool(self.switches.get("power", True)) == on:
                return False
            self.switches["power"] = on
            self._save_switches()
        suffix = f" ({note})" if note else ""
        self.log(
            "HW",
            f"power = {'ON' if on else 'OFF'}{suffix}",
            "info" if on else "dim",
        )
        return True

    def _resume_paused_guest(self) -> str:
        """Wake a paused VM before injecting the power key, if needed."""
        qmp = self.qmp
        if qmp is None:
            return ""
        try:
            reply = qmp.execute("query-status")
        except (RuntimeError, QmpError):
            return ""
        if str((reply or {}).get("status", "")) != "paused":
            return ""
        try:
            qmp.execute("cont")
        except (RuntimeError, QmpError) as exc:
            return f"resume failed: {exc}"
        return "resumed paused guest"

    def _power_wake_level(self) -> int:
        """Backlight level to restore after the wake press (100 if asleep)."""
        try:
            level = int(self._qom_get("backlight-level"))
        except (RuntimeError, QmpError, OSError, ValueError, TypeError):
            with self.lock:
                level = int(self.switches.get("backlight", 100) or 0)
        return max(0, min(100, level)) or 100

    def _restore_wake_backlight(self) -> None:
        """Undo the firmware's short-press backlight toggle on wake."""
        with self.lock:
            level = self._wake_backlight
            self._wake_backlight = None
        if level is None:
            return
        try:
            self._qom_set("backlight-level", level)
        except (RuntimeError, QmpError) as exc:
            self.log("KEY", f"POWER wake: backlight restore failed: {exc}", "warn")
            return
        with self.lock:
            self.switches["backlight"] = level
        self.log("KEY", f"POWER wake: backlight restored to {level}%", "dim")

    def _schedule_wake_restore(self, delay: float = 0.12) -> None:
        with self.lock:
            if self._wake_backlight is None:
                return
        threading.Timer(delay, self._restore_wake_backlight).start()

    def press_key(self, key: str, action: str) -> dict:
        key = (key or "").strip().lower()[:32]
        action = action if action in ("down", "up", "press") else "press"
        if not key:
            raise ValueError("empty key")

        with self.lock:
            if action in ("down", "press"):
                self.pressed_keys.add(key)
            if action == "up":
                self.pressed_keys.discard(key)
            self.last_key = key

        injected = False
        note = ""
        wake_note = ""
        if key == "power" and action in ("down", "press"):
            # The POWER key is the physical way out of the simulated rail-off
            # state: re-arm the switch, persist it and return it in the key
            # response so the UI drops the POWER OFF overlay immediately.
            wake_note = self._resume_paused_guest()
            with self.lock:
                power_off = self.switches.get("power") is False
            if power_off:
                # The rail was off only in the GUI: the guest is still running.
                # Keep its backlight level so the injected short press cannot
                # leave it on the SLEEP overlay.
                level = self._power_wake_level()
                with self.lock:
                    self._wake_backlight = level
                self._set_power_switch(True, "POWER key wake")
            elif wake_note:
                self.log("KEY", f"POWER: {wake_note}", "info")
        try:
            if key == "power":
                value = "press" if action in ("down", "press") else "release"
                self._qom_set("power-button", value)
                injected = True
                if action == "press":
                    threading.Timer(
                        0.18,
                        lambda: self._power_release(),
                    ).start()
                elif action == "down":
                    # Safety net if the UI never sends the matching up event.
                    self._schedule_wake_restore(2.0)
                else:
                    self._schedule_wake_restore(0.2)
            elif self._is_key_only_firmware() and key == "ok":
                # Keys-only SELECT is a short POWER press.
                if action in ("down", "press"):
                    self._qom_set("power-button", "press")
                    threading.Timer(
                        KEY_ONLY_SELECT_HOLD_S,
                        self._power_release,
                    ).start()
                else:
                    self._power_release()
                injected = True
            elif self._is_t90026_firmware() and key in ("left", "right"):
                if action in ("down", "press"):
                    self._t90026_gpio_set(key)
                else:
                    self._t90026_gpio_release(key)
                injected = True
                if action == "press":
                    threading.Timer(
                        KADC_KEY_HOLD_S,
                        lambda k=key: self._t90026_gpio_release(k),
                    ).start()
            elif self._is_t90026_firmware() and key in T90026_KADC_KEYS:
                idle = self._kadc_idle()
                raw = T90026_KADC_KEYS[key] if action in ("down", "press") else idle
                self._qom_set("kadc-raw-ch1", raw)
                injected = True
                if action == "press":
                    threading.Timer(
                        KADC_KEY_HOLD_S,
                        lambda k=key, i=idle: self._key_release(k, i),
                    ).start()
            elif self._is_key_only_firmware() and key in KADC_KEY_ONLY_KEYS:
                idle = self._kadc_idle()
                raw = (
                    KADC_KEY_ONLY_KEYS[key]
                    if action in ("down", "press")
                    else idle
                )
                self._qom_set("kadc-raw-ch1", raw)
                injected = True
                if action == "press":
                    threading.Timer(
                        KADC_KEY_HOLD_S,
                        lambda k=key, i=idle: self._key_release(k, i),
                    ).start()
            elif key in KADC_NAV_KEYS:
                # LEFT -> keycode 0x42 (PREV), RIGHT/OK -> 0x43 (NEXT).
                # Release to the card-detect level when the SD card is in,
                # otherwise the firmware sees "card removed" on key-up.
                idle = self._kadc_idle()
                raw = (
                    KADC_NAV_KEYS[key]
                    if action in ("down", "press")
                    else idle
                )
                self._qom_set("kadc-raw-ch1", raw)
                injected = True
                if action == "press":
                    threading.Timer(
                        KADC_KEY_HOLD_S,
                        lambda k=key, i=idle: self._key_release(k, i),
                    ).start()
            elif key in KADC_VOLUME_KEYS:
                # The ladder emits keycode 0x20 (VOL+) / 0x36 (VOL-) from the
                # sample windows above; hold long enough for one scan event.
                idle = self._kadc_idle()
                raw = (
                    KADC_VOLUME_KEYS[key]
                    if action in ("down", "press")
                    else idle
                )
                self._qom_set("kadc-raw-ch1", raw)
                injected = True
                if action == "press":
                    threading.Timer(
                        KADC_KEY_HOLD_S,
                        lambda: self._key_release(key, idle),
                    ).start()
            else:
                note = ("no keycode mapping yet (POWER, LEFT/RIGHT, OK and VOL +/- are wired)")
        except (RuntimeError, QmpError) as exc:
            note = f"injection failed: {exc}"

        with self.lock:
            if injected:
                self.key_injection_ok = True
                self.key_note = ""
            elif self.key_injection_ok is not True:
                self.key_injection_ok = False
                self.key_note = note

        self.log(
            "KEY",
            f"{key} {action} " + ("(injected)" if injected else f"(state only: {note})"),
            "dim" if not injected else "info",
        )
        with self.lock:
            snapshot = dict(self.switches)
        return {
            "key": key,
            "action": action,
            "pressed": sorted(self.pressed_keys),
            "injected": injected,
            "note": note,
            "switches": snapshot,
        }

    def _touch_auto_release(self) -> None:
        """Release a still synthetic finger after TOUCH_TAP_MS.

        The firmware maps a press longer than ~100 ms to LONG_PRESSED and
        never emits SHORT_CLICKED, so a normal mouse click did nothing on
        player/button pages.  This makes every still tap a crisp tap.
        """
        if not self._touch_auto_active:
            return
        qmp = self.qmp
        if qmp is None:
            return
        with self._touch_lock:
            if not self._touch_auto_active:
                return
            self._touch_auto_active = False
            try:
                qmp.execute("qom-set", {"path": "/machine",
                                        "property": "touch-pressed",
                                        "value": False})
            except QmpError:
                return
        if isinstance(self.touch, dict):
            self.touch["pressed"] = False

    def _power_release(self) -> None:
        try:
            self._qom_set("power-button", "release")
        except (RuntimeError, QmpError):
            return
        with self.lock:
            self.pressed_keys.discard("power")
        self._schedule_wake_restore(0.2)

    def _key_release(self, key: str, raw: int) -> None:
        try:
            self._qom_set("kadc-raw-ch1", raw)
        except (RuntimeError, QmpError):
            return
        with self.lock:
            self.pressed_keys.discard(key)

    def _t90026_gpio_set(self, key: str) -> None:
        value = T90026_GPIO_LEFT if key == "left" else T90026_GPIO_RIGHT
        self._qom_set("gpio-in-value3", value)
        self._qom_set("gpio-in-mask3", T90026_GPIO_BIT)

    def _t90026_gpio_release(self, key: str) -> None:
        try:
            self._qom_set("gpio-in-mask3", 0)
            self._qom_set("gpio-in-value3", 0)
        except (RuntimeError, QmpError):
            return
        with self.lock:
            self.pressed_keys.discard(key)

    def set_switch(self, name: str, value) -> dict:
        name = (name or "").strip()
        if name not in DEFAULT_SWITCHES:
            raise ValueError(f"unknown switch '{name}'")

        # Dedicated hardware module (hw/<name>.py) gets the first chance.
        try:
            result = apply_hw_switch(self, name, value)
        except ModuleNotFoundError:
            result = None
        if result is not None:
            norm = result.get("value", value)
            applied = bool(result.get("applied", True))
            note = str(result.get("note", ""))
            shown = str(result.get("shown", norm))
            with self.lock:
                self.switches[name] = norm
                self._save_switches()
                snapshot = dict(self.switches)
            self.log(
                "HW",
                f"{name} = {shown}" + ("" if applied else f" ({note or 'state only'})"),
                "info" if applied else "dim",
            )
            extra = {
                k: v
                for k, v in result.items()
                if k not in ("value", "shown", "applied", "todo", "switches")
            }
            return {
                "switches": snapshot,
                "applied": applied,
                "todo": not applied,
                **extra,
            }

        if name == "power":
            if isinstance(value, str):
                value = value.strip().lower() in ("1", "true", "on", "yes")
            self._set_power_switch(bool(value))
            with self.lock:
                snapshot = dict(self.switches)
            return {"switches": snapshot, "applied": False, "todo": True}

        if name == "sd_card":
            if isinstance(value, str):
                value = value.strip().lower() in ("1", "true", "on", "yes")
            on = bool(value)
            with self.lock:
                self.switches["sd_card"] = on
                snapshot = dict(self.switches)
                self._save_switches()
            if on:
                image = sdcard.ensure_image(RUN_DIR / "sd.img")
                note = f"128 MiB FAT32 {image.name}; restart QEMU to attach"
                self.log("HW", f"sd_card = ON ({note})", "info")
            else:
                note = "restart QEMU to detach"
                self.log("HW", "sd_card = OFF (restart to detach)", "dim")
            return {
                "switches": snapshot,
                "applied": True,
                "note": note,
            }

        with self.lock:
            if name == "battery":
                try:
                    code = int(value)
                except (TypeError, ValueError) as exc:
                    raise ValueError("battery must be an integer code 0..127") from exc
                if not 0 <= code <= 127:
                    raise ValueError("battery code must be in 0..127")
                self.switches["battery"] = code
                shown = f"0x{code:02X} / {battery_mv(code):.0f} mV / {battery_percent(code):.0f}%"
            elif name == "rtc":
                text = str(value).strip().replace(" ", "T")
                if not re.fullmatch(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}(:\d{2})?", text):
                    raise ValueError("rtc must look like YYYY-MM-DD HH:MM[:SS]")
                self.switches["rtc"] = text
                shown = text.replace("T", " ")
            else:
                if isinstance(value, str):
                    value = value.strip().lower() in ("1", "true", "on", "yes")
                self.switches[name] = bool(value)
                shown = "ON" if self.switches[name] else "OFF"
            snapshot = dict(self.switches)
            self._save_switches()
        self.log("HW", f"{name} = {shown} (state only, TODO HW hook)", "dim")
        return {"switches": snapshot, "applied": False, "todo": True}

    # -- status ----------------------------------------------------------

    def status(self) -> dict:
        with self.lock:
            state = self.state
            proc = self.proc
            pid = proc.pid if proc is not None else None
            uptime = max(0.0, time.time() - self.started_at) if self.started_at else 0.0
            seq = self.frame_seq
            has_frame = self.frame_png is not None
            last_shot = self.last_screenshot
            switches = dict(self.switches)
            logs = list(self.logs)[-300:]
            log_seq = self.log_seq
            pressed = sorted(self.pressed_keys)
            error = self.error or self.capture_error
            started = self.started_at
            fw = dict(self.fw)
            validation = dict(self.last_validation)
            touch = dict(self.touch)
            dumps = self.dump_state()
        state_label = {
            "stopped": "STOPPED",
            "starting": "BOOTING",
            "running": "RUNNING",
            "stopping": "STOPPING",
            "error": "ERROR",
        }.get(state, state.upper())
        batt = switches.get("battery", 85)
        code = int(batt) if isinstance(batt, (int, float)) else 85
        return {
            "ok": state in ("running", "starting"),
            "state": state,
            "state_label": state_label,
            "version": APP_VERSION,
            "error": error,
            "qemu_pid": pid,
            "gdb_port": self.gdb_port,
            "qmp": Path(self.qmp_path).name if self.qmp_path else "",
            "uptime_s": round(uptime, 1),
            "fps": self.measured_fps() if state == "running" else 0.0,
            "fps_target": self.fps_target,
            "frame_seq": seq,
            "has_frame": has_frame,
            "frame_age_s": round(time.monotonic() - self.last_frame_at, 2)
            if self.last_frame_at
            else None,
            "screen": {"w": FB_W, "h": FB_H, "format": "RGB565LE"},
            "fw": fw,
            "dumps": dumps,
            "validation": validation,
            "touch": touch,
            "rtc_host": _host_rtc_iso(),
            "rtc_start": datetime.fromtimestamp(started).strftime("%Y-%m-%dT%H:%M:%S")
            if started
            else "",
            "switches": switches,
            "battery": {
                "code": code,
                "hex": f"0x{code:02X}",
                "mv": round(battery_mv(code), 1),
                "percent": round(battery_percent(code), 1),
            },
            "backlight": self.backlight_state(),
            "audio": self.audio_state(),
            "keys": {
                "last": self.last_key,
                "pressed": pressed,
                "hw_injection": self.key_injection_ok is True,
                "note": self.key_note,
            },
            "logs": logs,
            "log_seq": log_seq,
            "last_screenshot": last_shot,
        }


# --------------------------------------------------------------------------
# CLI helper (used by server.py and ad-hoc tests)
# --------------------------------------------------------------------------


def main() -> int:
    import argparse

    ap = argparse.ArgumentParser(description="SL6801 emulator runner (CLI probe)")
    ap.add_argument("--seconds", type=float, default=0, help="stop after N seconds")
    ap.add_argument("--fps", type=int, default=DEFAULT_FPS)
    ap.add_argument("--shot", action="store_true", help="save a screenshot after boot")
    args = ap.parse_args()

    emu = Emulator(fps=args.fps, autostart=False)
    try:
        emu.start()
        t0 = time.time()
        while args.seconds and time.time() - t0 < args.seconds:
            time.sleep(0.5)
            st = emu.status()
            print(
                f"state={st['state']} fps={st['fps']} seq={st['frame_seq']} "
                f"uptime={st['uptime_s']}s"
            )
        if args.shot:
            print(emu.screenshot())
        return 0
    finally:
        emu.shutdown()


if __name__ == "__main__":
    sys.exit(main())
