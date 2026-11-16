#!/usr/bin/env python3
"""SL6801 GUI backend: stdlib HTTP server for the retro-futuristic console.

Routes
------
GET  /                     single-page app
GET  /static/<file>        css/js assets
GET  /api/status           emulator + hardware state (JSON)
GET  /api/dumps            flash/mask-ROM paths and missing state
GET  /api/frame            latest framebuffer PNG (X-Frame-Seq header)
GET  /api/log              recent log lines (JSON; ?limit=&after=)
GET  /api/debug/mem?addr=0x81CB84&len=16   guest memory (diagnostics)
GET  /api/debug/hmp?command=info%20status  QEMU HMP passthrough (diagnostics)
GET  /shot/<name>.png      saved screenshot from emulator/screenshots/
POST /api/control          {"action": "start"|"stop"|"restart"|"screenshot"}
POST /api/key              {"key": "up", "action": "down"|"up"|"press"}
POST /api/switch           {"name": "charging", "value": true}
GET  /api/sd?path=/Music   virtual SD listing + stats
GET  /api/sd/image         raw FAT32 image download
POST /api/sd/mkdir         {"path": "/", "name": "Music"}
POST /api/sd/delete        {"path": "/Music", "name": "song.mp3"}
POST /api/sd/upload        raw bytes, query path=<dir>&name=<file>
POST /api/sd/format        {} (recreate FAT32 in place)

No third-party web framework and no WebSocket: the browser polls
/api/frame at ~30 fps, which is well within the measured QMP budget and
keeps every pixel bit-exact (PNG, no JPEG artefacts).
"""

from __future__ import annotations

import argparse
import json
import mimetypes
import os
import re
import signal
import subprocess
import sys
import threading
import time
import shutil
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import unquote, urlparse

from runner import (
    GUI_DIR,
    RUN_DIR,
    QEMU,
    HTTP_PORT_BASE,
    LOG_MAX_BYTES,
    Emulator,
    SCREENSHOT_DIR,
)
import sdcard

STATIC_DIR = GUI_DIR / "static"
MAX_BODY = 64 * 1024
#: Raw SD uploads are memory-backed in the GUI, so keep a sane ceiling.
MAX_SD_UPLOAD = 64 * 1024 * 1024
SD_STATS_KEYS = ("capacity", "used", "free", "image_size", "cluster_size")
#: Serialize card mutations (format must not race an upload/delete).
SD_OP_LOCK = threading.Lock()


class GuiServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, handler, emu: Emulator):
        super().__init__(addr, handler)
        self.emu = emu


class Handler(BaseHTTPRequestHandler):
    server_version = "SL6801GUI/1.0"
    protocol_version = "HTTP/1.1"

    # -- helpers ---------------------------------------------------------

    def _headers(self, code: int, ctype: str, length: int) -> None:
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(length))
        self.send_header("Cache-Control", "no-store, max-age=0")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()

    def send_bytes(self, data: bytes, ctype: str, code: int = 200, extra: dict | None = None) -> None:
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store, max-age=0")
        self.send_header("X-Content-Type-Options", "nosniff")
        for key, value in (extra or {}).items():
            self.send_header(key, str(value))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)

    def send_json(self, obj, code: int = 200) -> None:
        data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_bytes(data, "application/json; charset=utf-8", code=code)

    def send_error_json(self, code: int, message: str) -> None:
        self.send_json({"ok": False, "error": message}, code=code)

    def read_json(self) -> dict:
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            raise ValueError("bad Content-Length")
        if length <= 0:
            return {}
        if length > MAX_BODY:
            raise ValueError("request body too large")
        raw = self.rfile.read(length)
        try:
            obj = json.loads(raw.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            raise ValueError(f"invalid JSON: {exc}") from exc
        if not isinstance(obj, dict):
            raise ValueError("JSON body must be an object")
        return obj

    @property
    def emu(self) -> Emulator:
        return self.server.emu  # type: ignore[attr-defined]

    # -- routing ---------------------------------------------------------

    def do_GET(self) -> None:  # noqa: N802
        path = unquote(urlparse(self.path).path)
        try:
            if path in ("/", "/index.html"):
                self._serve_file(STATIC_DIR / "index.html")
            elif path == "/api/sd":
                self._serve_sd()
            elif path == "/api/sd/image":
                self._serve_sd_image()
            elif path == "/api/sd/tree":
                # Legacy flat+nested snapshot kept for older GUI builds.
                with SD_OP_LOCK:
                    sdcard.ensure_image()
                    self.send_json(sdcard.snapshot())
            elif path == "/api/status":
                self.send_json(self.emu.status())
            elif path == "/api/dumps":
                self.send_json({"ok": True, **self.emu.dump_state()})
            elif path == "/api/log":
                query = self._sd_query()
                try:
                    limit = int(str(query.get("limit", "0")), 0)
                    after = int(str(query.get("after", "0")), 0)
                except ValueError:
                    limit, after = 0, 0
                logs = self.emu.recent_logs(0 if limit <= 0 else limit)
                if after > 0:
                    logs = [entry for entry in logs if entry.get("seq", 0) > after]
                self.send_json(
                    {
                        "ok": True,
                        "log_seq": self.emu.log_seq,
                        "retention_bytes": LOG_MAX_BYTES,
                        "logs": logs,
                    }
                )
            elif path == "/api/debug/mem":
                query = self._sd_query()
                addr = int(str(query.get("addr", "0")), 0)
                length = int(str(query.get("len", "16")), 0)
                data = self.emu.debug_mem_read(addr, length)
                self.send_json(
                    {
                        "ok": True,
                        "addr": addr,
                        "len": len(data),
                        "hex": data.hex(),
                        "words": [
                            int.from_bytes(data[i : i + 4], "little")
                            for i in range(0, len(data) - 3, 4)
                        ],
                    }
                )
            elif path == "/api/debug/hmp":
                query = self._sd_query()
                out = self.emu.debug_hmp(str(query.get("command", "")))
                self.send_json({"ok": True, "output": out})
            elif path == "/api/frame":
                self._serve_frame()
            elif path == "/api/audio":
                self.send_json({"ok": True, **self.emu.audio_state()})
            elif path == "/api/audio/wav":
                self._serve_audio_wav()
            elif path == "/ws/audio":
                self._serve_audio_websocket()
                return
            elif path.startswith("/static/"):
                self._serve_static(path[len("/static/") :])
            elif path.startswith("/shot/"):
                self._serve_screenshot(path[len("/shot/") :])
            elif path == "/favicon.ico":
                self.send_bytes(
                    self._favicon_svg(), "image/svg+xml", code=200
                )
            else:
                self.send_error_json(404, "not found")
        except BrokenPipeError:
            pass
        except sdcard.SdInvalidPath as exc:
            self.send_error_json(400, str(exc))
        except sdcard.SdNotFound as exc:
            self.send_error_json(404, str(exc))
        except sdcard.SdNoSpace as exc:
            self.send_error_json(507, str(exc))
        except sdcard.SdFormatError as exc:
            self.send_error_json(409, str(exc))
        except sdcard.SdError as exc:
            self.send_error_json(400, str(exc))
        except Exception as exc:  # noqa: BLE001 - keep the server alive
            self.send_error_json(500, str(exc))

    def do_HEAD(self) -> None:  # noqa: N802
        self.do_GET()

    def do_POST(self) -> None:  # noqa: N802
        path = unquote(urlparse(self.path).path)
        try:
            if path == "/api/firmware":
                self._handle_firmware()
                return
            if path == "/api/sd/upload":
                # Raw body, not JSON: must be handled before read_json().
                self._handle_sd_upload()
                return
            body = self.read_json()
            if path == "/api/touch":
                result = self.emu.touch_event(
                    body.get("x"), body.get("y"), str(body.get("action", "move"))
                )
                self.send_json({"ok": True, **result})
            elif path == "/api/control":
                self._handle_control(body)
            elif path == "/api/key":
                key = str(body.get("key", ""))
                action = str(body.get("action", "press"))
                self.send_json({"ok": True, **self.emu.press_key(key, action)})
            elif path == "/api/switch":
                name = str(body.get("name", ""))
                value = body.get("value")
                result = self.emu.set_switch(name, value)
                self.send_json({"ok": True, **result})
            elif path == "/api/sd/mkdir":
                self._handle_sd_mkdir(body)
            elif path == "/api/sd/delete":
                self._handle_sd_delete(body)
            elif path == "/api/sd/format":
                self._handle_sd_format()
            else:
                self.send_error_json(404, "not found")
        except ValueError as exc:
            self.send_error_json(400, str(exc))
        except RuntimeError as exc:
            self.send_error_json(409, str(exc))
        except sdcard.SdInvalidPath as exc:
            self.send_error_json(400, str(exc))
        except sdcard.SdNotFound as exc:
            self.send_error_json(404, str(exc))
        except sdcard.SdNoSpace as exc:
            self.send_error_json(507, str(exc))
        except sdcard.SdFormatError as exc:
            self.send_error_json(409, str(exc))
        except sdcard.SdError as exc:
            self.send_error_json(400, str(exc))
        except BrokenPipeError:
            pass
        except Exception as exc:  # noqa: BLE001
            self.send_error_json(500, str(exc))

    def _handle_firmware(self) -> None:
        length = int(self.headers.get("Content-Length") or 0)
        if length <= 0:
            raise ValueError("empty firmware body")
        if length > 16 * 1024 * 1024:
            self.send_error_json(413, "firmware too large (max 16 MiB)")
            return
        data = self.rfile.read(length)
        name = unquote(self.headers.get("X-Filename", "firmware.bin"))
        result = self.emu.load_firmware(data, name)
        self.send_json({"ok": True, **result})

    # -- virtual SD card -------------------------------------------------

    def _sd_query(self) -> dict[str, str]:
        """Decoded query-string parameters (last value wins)."""
        out: dict[str, str] = {}
        for part in urlparse(self.path).query.split("&"):
            if not part:
                continue
            key, _, value = part.partition("=")
            out[unquote(key)] = unquote(value)
        return out

    def _sd_attached(self) -> bool:
        # True only when the *running* QEMU was started with the card image.
        # The switch alone is not enough: attaching needs an emulator restart.
        return bool(getattr(self.emu, "sd_attached", False))

    @staticmethod
    def _sd_stats(data: dict | None = None) -> dict:
        info = data if data is not None else sdcard.stats()
        return {key: info[key] for key in SD_STATS_KEYS if key in info}

    @staticmethod
    def _sd_entry(data: dict) -> dict:
        path = str(data.get("path", ""))
        if path and not path.startswith("/"):
            path = "/" + path
        return {
            "name": data.get("name", ""),
            "path": path or "/",
            "is_dir": bool(data.get("is_dir")),
            "size": int(data.get("size", 0)),
            "mtime_iso": data.get("mtime_iso"),
        }

    @staticmethod
    def _sd_join(base: str, name: str) -> str:
        return "/" + name if base in ("", "/") else base.rstrip("/") + "/" + name

    @staticmethod
    def _sd_validate_name(name) -> str:
        if not isinstance(name, str):
            raise ValueError("file name must be a string")
        if not name or name in (".", ".."):
            raise ValueError("invalid file name")
        if "/" in name or "\\" in name or "\x00" in name:
            raise ValueError("file name must not contain '/', '\\' or NUL")
        if any(ord(ch) < 0x20 for ch in name):
            raise ValueError("file name contains control characters")
        if len(name) > 255:
            raise ValueError("file name too long (max 255)")
        return name

    @staticmethod
    def _sd_child(info: dict, name: str) -> dict | None:
        wanted = name.upper()
        for entry in info["entries"]:
            if entry.get("name", "").upper() == wanted:
                return entry
        return None

    def _serve_sd(self) -> None:
        rel = self._sd_query().get("path", "/") or "/"
        with SD_OP_LOCK:
            sdcard.ensure_image()
            info = sdcard.list_dir(rel)
            stats = self._sd_stats()
        attached = self._sd_attached()
        switched = bool(self.emu.switches.get("sd_card"))
        payload = {
            "ok": True,
            "attached": attached,
            "switch": switched,
            "restart_required": switched and not attached,
            "image": str(sdcard.image_path()),
            "path": info["path"],
            "parent": info["parent"],
            "entries": [self._sd_entry(entry) for entry in info["entries"]],
            "stats": stats,
        }
        if not attached:
            if switched:
                payload["note"] = "restart the emulator to attach the card"
            else:
                payload["note"] = "SD card is detached; restart the emulator to attach"
        self.send_json(payload)

    def _serve_sd_image(self) -> None:
        path = sdcard.ensure_image()
        try:
            size = path.stat().st_size
        except OSError:
            self.send_error_json(404, "SD image not found")
            return
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(size))
        self.send_header(
            "Content-Disposition", 'attachment; filename="sd.img"'
        )
        self.send_header("Cache-Control", "no-store, max-age=0")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()
        if self.command == "HEAD":
            return
        remaining = size
        with open(path, "rb") as fh:
            while remaining > 0:
                chunk = fh.read(min(1024 * 1024, remaining))
                if not chunk:
                    break
                self.wfile.write(chunk)
                remaining -= len(chunk)

    def _handle_sd_upload(self) -> None:
        query = self._sd_query()
        base = query.get("path", "/") or "/"
        try:
            length = int(self.headers.get("Content-Length", ""))
        except (TypeError, ValueError):
            length = -1
        if length < 0:
            self.close_connection = True
            raise ValueError("missing or invalid Content-Length")
        if length > MAX_SD_UPLOAD:
            # Do not read the body; close so the connection cannot desync.
            self.close_connection = True
            self.send_error_json(
                413,
                f"SD upload too large (max {MAX_SD_UPLOAD // (1024 * 1024)} MiB)",
            )
            return
        try:
            name = self._sd_validate_name(query.get("name", ""))
            # Resolve the destination directory before consuming the body.
            with SD_OP_LOCK:
                sdcard.ensure_image()
                info = sdcard.list_dir(base)
        except Exception:
            # The body was not consumed; do not reuse this connection.
            self.close_connection = True
            raise
        data = bytearray()
        remaining = length
        while remaining > 0:
            chunk = self.rfile.read(min(1024 * 1024, remaining))
            if not chunk:
                self.close_connection = True
                raise ValueError("truncated upload body")
            data.extend(chunk)
            remaining -= len(chunk)
        dest = self._sd_join(info["path"], name)
        with SD_OP_LOCK:
            entry = sdcard.add_file(dest, data)
        self.send_json({"ok": True, "entry": self._sd_entry(entry)})

    def _handle_sd_mkdir(self, body: dict) -> None:
        name = self._sd_validate_name(body.get("name", ""))
        base = str(body.get("path", "/") or "/")
        with SD_OP_LOCK:
            sdcard.ensure_image()
            info = sdcard.list_dir(base)
            child = self._sd_child(info, name)
            if child is not None:
                if not child["is_dir"]:
                    self.send_error_json(
                        409, f"a file named '{name}' already exists"
                    )
                    return
                self.send_json({"ok": True, "path": child["path"]})
                return
            entry = sdcard.mkdir(self._sd_join(info["path"], name))
        self.send_json({"ok": True, "path": self._sd_entry(entry)["path"]})

    def _handle_sd_delete(self, body: dict) -> None:
        name = self._sd_validate_name(body.get("name", ""))
        base = str(body.get("path", "/") or "/")
        with SD_OP_LOCK:
            sdcard.ensure_image()
            info = sdcard.list_dir(base)
            child = self._sd_child(info, name)
            if child is None:
                raise sdcard.SdNotFound(
                    f"not found: {self._sd_join(base, name)}"
                )
            sdcard.delete(child["path"])
        self.send_json({"ok": True})

    def _handle_sd_format(self) -> None:
        with SD_OP_LOCK:
            stats = sdcard.format_card()
        self.send_json({"ok": True, "stats": self._sd_stats(stats)})

    def _handle_control(self, body: dict) -> None:
        action = str(body.get("action", "")).strip().lower()
        emu = self.emu
        if action == "start":
            accepted = emu.start_async()
            self.send_json(
                {"ok": True, "accepted": accepted, "state": emu.status()["state"]},
                202 if accepted else 200,
            )
        elif action == "stop":
            accepted = emu.stop_async()
            self.send_json(
                {"ok": True, "accepted": accepted, "state": emu.status()["state"]},
                202 if accepted else 200,
            )
        elif action == "restart":
            accepted = emu.restart_async()
            self.send_json(
                {"ok": True, "accepted": accepted, "state": emu.status()["state"]},
                202 if accepted else 200,
            )
        elif action == "screenshot":
            shot = emu.screenshot()
            self.send_json({"ok": True, "screenshot": shot})
        else:
            raise ValueError(f"unknown action '{action}'")

    # -- static files ----------------------------------------------------

    def _serve_file(self, path: Path, ctype: str | None = None) -> None:
        try:
            data = path.read_bytes()
        except OSError:
            self.send_error_json(404, "not found")
            return
        if ctype is None:
            ctype = mimetypes.guess_type(path.name)[0] or "application/octet-stream"
        self.send_bytes(data, ctype)

    def _serve_static(self, rel: str) -> None:
        rel = rel.strip("/")
        parts = [p for p in rel.split("/") if p]
        if not parts or any(p.startswith(".") or p == ".." for p in parts):
            self.send_error_json(404, "not found")
            return
        if not rel.endswith((".css", ".js", ".html", ".svg", ".woff2", ".woff", ".png")):
            self.send_error_json(404, "not found")
            return
        base = STATIC_DIR.resolve()
        path = (STATIC_DIR / rel).resolve()
        if base != path and base not in path.parents:
            self.send_error_json(404, "not found")
            return
        self._serve_file(path)

    def _serve_screenshot(self, name: str) -> None:
        name = name.strip()
        if not re.fullmatch(r"[A-Za-z0-9_.-]+\.png", name):
            self.send_error_json(404, "not found")
            return
        self._serve_file(SCREENSHOT_DIR / name, "image/png")

    # -- audio -----------------------------------------------------------

    def _serve_audio_wav(self) -> None:
        engine = self.emu.audio
        if engine is None or not engine.wav_path.is_file():
            self.send_error_json(404, "no audio capture")
            return
        data = engine.wav_path.read_bytes()
        self.send_bytes(
            data,
            "audio/wav",
            extra={"Content-Disposition": 'attachment; filename="sl6801-audio.wav"'},
        )

    def _serve_audio_websocket(self) -> None:
        engine = self.emu.audio
        if engine is None:
            self.send_error_json(404, "audio is not running")
            return
        engine.serve_websocket(self)

    def _serve_frame(self) -> None:
        emu = self.emu
        with emu.lock:
            png = emu.frame_png
            seq = emu.frame_seq
            state = emu.state
        if png is None:
            self.send_response(204)
            self.send_header("Cache-Control", "no-store, max-age=0")
            self.send_header("X-Emu-State", state)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        self.send_bytes(
            png,
            "image/png",
            extra={"X-Frame-Seq": seq, "X-Emu-State": state},
        )

    @staticmethod
    def _favicon_svg() -> bytes:
        return (
            b'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">'
            b'<rect width="64" height="64" rx="8" fill="#070b14"/>'
            b'<rect x="10" y="10" width="44" height="44" rx="4" fill="none" '
            b'stroke="#22e6ff" stroke-width="3"/>'
            b'<path d="M20 26h24M24 34h16M28 42h8" stroke="#ff2bd6" stroke-width="3"/>'
            b"</svg>"
        )

    # -- silence access log ---------------------------------------------

    def log_message(self, fmt: str, *args) -> None:
        if os.environ.get("GUI_HTTP_LOG") == "1":
            sys.stderr.write("[http] " + (fmt % args) + "\n")


def build_server(emu: Emulator, host: str, port: int) -> GuiServer:
    if port == 0:
        return GuiServer((host, 0), Handler, emu)
    for candidate in range(port, port + 40):
        try:
            return GuiServer((host, candidate), Handler, emu)
        except OSError:
            continue
    raise RuntimeError(f"no free HTTP port in {port}..{port + 39}")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="SL6801 retro-future GUI console")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=HTTP_PORT_BASE)
    ap.add_argument("--fps", type=int, default=30, help="capture rate (24-30 recommended)")
    ap.add_argument("--no-autostart", action="store_true", help="do not boot QEMU on startup")
    ap.add_argument("--no-open", action="store_true", help="do not open a browser")
    ap.add_argument("--app", action="store_true",
                    help="open a chromeless desktop window (Chrome/Chromium/Edge)")
    ap.add_argument("--fresh-nv", action="store_true", help="delete flash-nv.bin before boot")
    args = ap.parse_args(argv)

    if args.fresh_nv:
        try:
            (GUI_DIR / "run" / "flash-nv.bin").unlink()
        except OSError:
            pass

    if not QEMU.is_file():
        print(f"[gui] QEMU not built: {QEMU}", file=sys.stderr)
        print("[gui] run emulator/scripts/build_qemu_m1.sh (./gui does it)", file=sys.stderr)

    emu = Emulator(fps=args.fps, autostart=False)
    server = build_server(emu, args.host, args.port)
    port = server.server_address[1]
    url = f"http://{args.host}:{port}/"

    print("", flush=True)
    print("  ┌──────────────────────────────────────────────────────────┐", flush=True)
    print("  │  SL6801 // EMULATOR CONSOLE    RETRO-FUTURE DIAGNOSTIC   │", flush=True)
    print("  └──────────────────────────────────────────────────────────┘", flush=True)
    print(f"  GUI URL : {url}", flush=True)
    print(f"  QEMU    : {QEMU}", flush=True)
    print(f"  GDB port: {emu.gdb_port or 'auto from 12500'}", flush=True)
    print("  Ctrl-C  : stop GUI and QEMU", flush=True)
    print("", flush=True)

    if not args.no_autostart:
        emu.start_async()

    browser_proc: list[subprocess.Popen] = []

    def open_browser() -> None:
        if args.app:
            candidates = [
                "google-chrome", "google-chrome-stable", "chromium",
                "chromium-browser", "microsoft-edge", "brave-browser",
            ]
            exe = next((shutil.which(c) for c in candidates if shutil.which(c)), None)
            if exe:
                profile = RUN_DIR / "app-profile"
                profile.mkdir(parents=True, exist_ok=True)
                cmd = [
                    exe,
                    f"--app={url}",
                    f"--user-data-dir={profile}",
                    "--window-size=1500,1000",
                    "--no-first-run",
                    "--no-default-browser-check",
                    "--class=SL6801Emulator",
                ]
                browser_proc.append(subprocess.Popen(cmd))
                return
            print("[gui] no Chrome/Chromium/Edge found; falling back to browser tab",
                  file=sys.stderr)
        try:
            if not webbrowser.open(url):
                webbrowser.open_new_tab(url)
        except Exception:  # noqa: BLE001
            pass

    if not args.no_open:
        def opener() -> None:
            time.sleep(0.8)
            open_browser()

        threading.Thread(target=opener, name="browser", daemon=True).start()

    def terminate(_signum, _frame):
        raise SystemExit(0)

    signal.signal(signal.SIGTERM, terminate)
    signal.signal(signal.SIGINT, terminate)

    try:
        server.serve_forever(poll_interval=0.2)
    except (KeyboardInterrupt, SystemExit):
        pass
    finally:
        print("\n[gui] shutting down QEMU and backend...", flush=True)
        for proc in browser_proc:
            try:
                proc.terminate()
            except OSError:
                pass
        try:
            emu.shutdown()
        finally:
            server.server_close()
        print("[gui] done", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
