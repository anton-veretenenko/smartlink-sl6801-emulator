#!/usr/bin/env python3
"""Simple UI smoke test: tap the launcher and verify the screen changed.

It starts its own GUI/QEMU (or uses ``--url``), waits for the launcher
page, records a small pixel block over the "applications" icon, taps it through
the public ``/api/touch`` endpoint and asserts that the same block changed.

No browser, no GDB and no agent tooling are involved: the test only talks
to the GUI HTTP API and reads the 128x160 PNG frame.

Usage:
    python3 emulator/tests/ui_launcher_test.py --start
    python3 emulator/tests/ui_launcher_test.py --url http://127.0.0.1:8765

Exit code 0 = PASS, 1 = FAIL.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

try:
    from PIL import Image
except ImportError:  # pragma: no cover - GUI itself requires Pillow
    print("Pillow is required: python3 -m pip install Pillow", file=sys.stderr)
    raise SystemExit(2)

ROOT = Path(__file__).resolve().parents[2]
GUI = ROOT / "gui"

# Launcher page 1: the music icon is red at this point; the applications
# icon (bottom-right) is blue.  A tap on it must change that block (the
# stock app list).  The folder icon is avoided because it depends on
# storage detection and may intentionally keep the screen unchanged.
PAGE1_MARK = (10, 40)
TAP_BLOCK = (72, 104, 120, 148)  # x0, y0, x1, y1 (exclusive)
TAP_CENTER = (96, 120)


def api(url: str, path: str, payload=None, timeout: float = 5.0):
    data = None
    headers = {}
    if payload is not None:
        data = json.dumps(payload).encode()
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url + path, data=data, headers=headers)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read() or b"{}")


def frame(url: str) -> Image.Image:
    with urllib.request.urlopen(url + "/api/frame", timeout=5) as resp:
        return Image.open(io.BytesIO(resp.read())).convert("RGB")


def block_hash(img: Image.Image, box) -> str:
    return hashlib.md5(img.crop(box).tobytes()).hexdigest()


def pixel(img: Image.Image, x: int, y: int):
    return img.getpixel((x, y))


def is_page1(img: Image.Image) -> bool:
    r, g, b = pixel(img, *PAGE1_MARK)
    return r > 180 and g < 120 and b < 150


def is_page2(img: Image.Image) -> bool:
    r, g, b = pixel(img, *PAGE1_MARK)
    return b > 150 and r < 120


def wait_launcher(url: str, timeout: float) -> Image.Image:
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        try:
            img = frame(url)
        except (urllib.error.URLError, OSError):
            time.sleep(0.5)
            continue
        last = img
        if is_page1(img):
            return img
        if is_page2(img):
            # page 2 -> page 1: swipe to the right
            for action, x in (("down", 20), ("move", 50), ("move", 80), ("up", 108)):
                send_touch(url, x, 80, action)
                time.sleep(0.05)
            time.sleep(1.0)
            img = frame(url)
            if is_page1(img):
                return img
        # Do not inject input during boot: the stock UI shows a welcome /
        # splash screen for a while, and stray taps can leave it in a dialog.
        time.sleep(0.5)
    if last is None:
        raise SystemExit("FAIL: no frame received")
    last.save("/tmp/opencode/ui_test_fail.png")
    raise SystemExit(
        "FAIL: launcher not reached; mark pixel=%r; frame saved to "
        "/tmp/opencode/ui_test_fail.png" % (pixel(last, *PAGE1_MARK),)
    )


def send_touch(url: str, x: int, y: int, action: str) -> None:
    try:
        api(url, "/api/touch", {"x": x, "y": y, "action": action})
    except urllib.error.URLError:
        pass


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start_gui(port: int):
    run_dir = Path(tempfile.mkdtemp(prefix="sl6801-ui-test-"))
    env = dict(os.environ)
    env["GUI_RUN_DIR"] = str(run_dir)
    env["GUI_AUDIO_DEVICE"] = "0"
    proc = subprocess.Popen(
        [str(GUI), "--no-open", "--no-autostart", "--port", str(port)],
        cwd=str(ROOT),
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )
    return proc, run_dir


def main() -> int:
    ap = argparse.ArgumentParser(description="SL6801 launcher touch smoke test")
    ap.add_argument("--url", help="existing GUI backend, e.g. http://127.0.0.1:8765")
    ap.add_argument("--start", action="store_true", help="start ./gui and QEMU for the test")
    ap.add_argument("--timeout", type=float, default=75.0, help="seconds to wait for the launcher")
    ap.add_argument("--keep", action="store_true", help="keep screenshots in /tmp")
    args = ap.parse_args()

    proc = None
    run_dir = None
    url = args.url
    try:
        if not url:
            args.start = True
        if args.start:
            port = free_port()
            proc, run_dir = start_gui(port)
            url = f"http://127.0.0.1:{port}"
            print(f"started GUI on {url} (run dir {run_dir})", flush=True)
            deadline = time.time() + 20
            while time.time() < deadline:
                try:
                    api(url, "/api/status")
                    break
                except (urllib.error.URLError, OSError):
                    time.sleep(0.25)
            try:
                api(url, "/api/control", {"action": "start"})
            except urllib.error.URLError as exc:
                raise SystemExit(f"FAIL: cannot start QEMU: {exc}")
        else:
            print(f"using GUI at {url}", flush=True)
            try:
                st = api(url, "/api/status")
            except urllib.error.URLError as exc:
                raise SystemExit(f"FAIL: GUI not reachable: {exc}")
            if st.get("state") != "running":
                api(url, "/api/control", {"action": "start"})

        # The touch switch is a Hardware Bay setting; make it deterministic.
        api(url, "/api/switch", {"name": "touch", "value": True})

        img = wait_launcher(url, args.timeout)
        before_hash = block_hash(img, TAP_BLOCK)
        before_pixel = pixel(img, *TAP_CENTER)
        print(f"launcher page 1, apps pixel={before_pixel} block={before_hash[:10]}", flush=True)

        # Pure tap (no move): the backend holds the finger for >=100 ms so the
        # firmware's 20 ms CST816D poll always sees both down and up.
        send_touch(url, TAP_CENTER[0], TAP_CENTER[1], "down")
        time.sleep(0.12)
        send_touch(url, TAP_CENTER[0], TAP_CENTER[1], "up")
        time.sleep(1.6)

        after = frame(url)
        after_hash = block_hash(after, TAP_BLOCK)
        after_pixel = pixel(after, *TAP_CENTER)
        changed = before_hash != after_hash
        print(f"after tap: apps pixel={after_pixel} block={after_hash[:10]}", flush=True)

        if not args.keep:
            pass
        else:
            out = Path("/tmp/opencode")
            out.mkdir(parents=True, exist_ok=True)
            img.save(out / "ui_test_before.png")
            after.save(out / "ui_test_after.png")
            print("screenshots: /tmp/opencode/ui_test_before.png /tmp/opencode/ui_test_after.png")

        if changed:
            print("PASS: launcher screen changed after tap")
            return 0
        print("FAIL: launcher screen did not change")
        return 1
    finally:
        if proc is not None:
            try:
                api(url, "/api/control", {"action": "stop"}, timeout=3)
            except Exception:
                pass
            try:
                proc.terminate()
                proc.wait(timeout=5)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass
        if run_dir is not None:
            shutil.rmtree(run_dir, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
