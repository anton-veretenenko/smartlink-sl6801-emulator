**English** · [Русский](README.ru.md)

# SL6801 GUI — Retro-Future Emulator Console

A local web panel for the Smartlink SL6801 emulator on QEMU. One screen:
the live device framebuffer, a panel of physical buttons, a panel of
hardware switches, QEMU control and screenshots.

**Style:** dark background `#070b14`, neon cyan/magenta/amber/green, a grid in
the background, monospace typography, chunky buttons and segmented toggles.

**No CRT effects, on purpose:** the device screen is a clean, sharp
rectangle, nearest-neighbour upscaling, only a thin neon frame.
No scanlines, vignette, noise, glare or "bulge" over the pixels.

---

## Launch

```bash
./gui
```

The script in the repository root:

1. checks QEMU and, if it is missing, invokes
   `emulator/scripts/build_qemu_m1.sh` (QEMU is already built in this tree);
2. checks Python 3 and Pillow;
3. starts the backend on `http://127.0.0.1:8765/`;
4. opens the browser via `webbrowser`/`xdg-open`, if it is available;
5. brings up QEMU and patches ViewTask via GDB;
6. on Ctrl-C stops the backend and QEMU cleanly.

Useful options:

```bash
./gui --no-open                  # start without a browser
./gui --no-autostart             # GUI without starting QEMU
./gui --port 8770                # different HTTP port
./gui --fps 24                   # frame capture rate
./gui --fresh-nv                 # delete the flash-nv overlay before boot
SL6801_GUI_NO_BROWSER=1 ./gui    # same as --no-open
```

The backend can also be started directly:

```bash
python3 emulator/gui/server.py --no-open --no-autostart
```

QEMU uses a **dedicated GDB port 12500** (12501… if it is taken),
the QMP socket `emulator/gui/run/qmp.sock` and flash-NV
`emulator/gui/run/flash-nv.bin`. This does not conflict with other runs.

---

## Structure

```
gui                                  # entry point (chmod +x), wrapper over server.py
emulator/gui/
├── README.md                        # this file
├── server.py                        # stdlib HTTP server + JSON API
├── runner.py                        # QEMU lifecycle, GDB patch, QMP→PNG
├── static/
│   ├── index.html                   # the single page
│   ├── styles.css                   # neon theme, grid, buttons, toggles
│   └── app.js                       # 30 fps canvas, status, SD browser
├── .gitignore                       # run/, __pycache__/
└── run/                             # runtime: qemu.log, patch.log, qmp.sock,
                                     # flash-nv.bin, hw-state.json (created automatically)
```

Screenshots are saved to `emulator/screenshots/gui_YYYYMMDD_HHMMSS.png`
(native 128×160, PNG, no upscaling).

---

## What actually works (verified)

- **Live 128×160 screen** from `0x50000000` via QMP `pmemsave` at 30 fps
  (measured: `fps=30.0`, `frame_age≈0.01 s`), PNG without JPEG artefacts,
  nearest-neighbour in the browser.
- **Boot:** QEMU comes up, the GDB script `emulator/scripts/m2_tasks_local.gdb`
  automatically retargets itself to the chosen port, ViewTask is patched into a
  local CPU0 task (`VIEWTASK patched type=0`), and the firmware reaches the
  UI. The clock is visible on the screen: `21:24`, `2026-11-06`, `SAT` — they match the
  host RTC.
- **Start / Stop / Restart** from the UI and the API; a repeated restart during
  boot is ignored (operations are serialised), and after a stop the QEMU process
  really does disappear.
- **Screenshot** — the PNG is saved to `emulator/screenshots/` and served
  back to the UI (`/shot/<name>.png`).
- **Buttons:** Power, Reset, Up/Down/Left/Right, OK, Back, Menu, Vol+/Vol−
  with a raised press effect and neon glow; keyboard: arrows, Enter,
  Esc, M, +/−, Space. Presses are logged by the backend and available through the API.
- **Switches:** Charging/VBUS, Battery (slider, PMU code `0x2E`),
  Backlight (slider, PWM3 `0x40084000`, brightness 0–100 %),
  Headphones, Touch injection, RTC time, UI legend, USB host, SD card,
  Device power. The state is kept on the backend (`run/hw-state.json`) and
  shown in the UI.
- **DEVICE POWER / POWER:** OFF shows the `POWER OFF` placeholder; pressing
  `POWER` in the Input Console returns `switches.power=true`, persists
  `hw-state.json`, removes the placeholder and injects PMU `press`/`release`.
  The `ON` switch in the Hardware Bay also removes the placeholder (state-only,
  there is no separate QOM rail property in the C model).
- **Indicators:** RUNNING/STOPPED/BOOTING/ERROR, fps, uptime, host RTC,
  QEMU PID, GDB port, frame seq/age, firmware version/hash (the placeholder
  `STOCK dump.bin`, SHA-256 of the first 12 hex), last screenshot.
- **Adaptive layout:** two columns on the desktop, one on narrow screens;
  verified at 1440×1180 and 420×1300.
- **Virtual SD card (UI):** a full-width `VIRTUAL SD CARD` panel
  between the top blocks and `Telemetry & Log` (visible only when
  SD CARD is on): the `ATTACHED / PENDING RESTART` status,
  used/free/cluster, breadcrumb, entering and leaving folders, creating a folder,
  deleting with confirmation, formatting, drag-n-drop file upload,
  downloading the image (`IMAGE`) and auto-refresh every 2.5 s.
- **Offline:** no CDN, no Node/Tauri, only the Python stdlib + Pillow.

---

## Video recording

The fifth button in **MAIN CONTROL** is `● REC / CAPTURE SCREEN`. It records
exactly the device screen: the `#screen` canvas (128×160) →

```js
canvas.captureStream(24) → MediaRecorder
```

The available codecs are tried in order: `video/webm;codecs=vp9`,
`video/webm;codecs=vp8`, then `video/webm`. Chunks are collected into a `Blob`,
and on STOP:

- if the browser supports `window.showSaveFilePicker`, a dialog opens
  with the name `sl6801-YYYYMMDD-HHMMSS.webm`;
- otherwise the file is downloaded via `<a download>`;
- the name and size are shown in a toast.

While recording the button becomes `■ STOP REC` with a red pulse and a
timer (`● REC 00:12`). Recording is not allowed while QEMU is not `running` or
there is no frame (button disabled + toast on a direct call). On Stop/Restart of
the emulator the recording is stopped automatically and saved.

For diagnostics, after stopping, `window.__lastRecording =
{size, type, chunks}` is available. Verified in headless Chrome 156 (MediaRecorder and
`captureStream` available, VP9): a 128×160 recording, 31 frames in 2.3 s,
the `.webm` with an EBML header opens.

---

## Hardware switches: QOM-backed and state-only

Most hardware-bay switches now have a Python module under `hw/` that talks
to the device model via QOM (see `hw/README.md`).  State-only controls are
marked `TODO HW` in the UI.

| Switch | State | Effect |
|---|---|---|
| Charging / VBUS | implemented | QOM `pmu-vbus` (CPLD PMU VBUS bit) |
| Battery level | implemented | QOM `pmu-battery-code` (PMU `0x2E`) |
| Backlight | implemented | QOM `backlight-on` / `backlight-level` (PWM3) |
| Headphones | implemented | QOM `jack-present` plus jack event injection |
| Touch injection | implemented | QOM touch coordinates/gesture and `/api/touch` |
| RTC date/time | implemented | QOM `rtc-override` / `rtc-epoch`; clearing returns to the host clock |
| USB host | implemented | `hw/usb_host.py` → QOM `usb-host`; the emulated PC host sends SOF, enumerates the device and exposes the MSC BOT/SCSI chardev `usbhost0` (`GUI_USB_PORT`, default 18620) |
| SD card | implemented | FAT32 image, hot attach/eject and `/api/sd*` endpoints |
| Device power | state-only + POWER key wake | there is no rail/brown-out QOM property; `POWER` while OFF returns `power=ON`, persists state and injects PMU press/release |

**Buttons:** `POST /api/key` really injects POWER, ←/→ (PREV/NEXT),
OK and VOL+/−. POWER goes through the PMU `0x31` (`power-button`), the rest
through KADC channel 1 (`kadc-raw-ch1`): ← = `0x0700` → keycode `0x42`,
→/OK = `0x0020` → `0x43`, VOL+ = `0x0200` → `0x20`,
VOL− = `0x0300` → `0x36`; release — `0x0F00` with an SD card inserted
(card-detect), otherwise `0x0FFF`.  For the no-touch T90158 profile a
separate ladder is used; for T90026 `up/vol_up` is `0x0600` (`0x25`),
`down/vol_down` is `0x0020` (`0x45`), `left`/`right` are driven through
GPIO3.12 (`gpio-in-mask3`/`gpio-in-value3`: active-high `0x42` /
active-low `0x43`) and OK is a short POWER press.  The variant is selected
by FIRM size (`0x1950A0`, `0x194DE8`, `0x192B18`).  Up/Down/Menu/Back/Reset
depend on the active profile; see `docs/adc.md` and
`docs/input-audio-map.md` in the development tree.

---

## First launch without dumps

The public build does not contain the vendor firmware. If `dump.bin` and
`rom.bin` are missing, the GUI shows the **Bring your own dump** window:
file selection or drag-n-drop. You need `dump.bin` (2 MiB) and `rom.bin`
(0x5C000); `bank_00400000.bin` is not required. Once both files are uploaded,
`START EMULATOR` appears.

## HTTP API

| Method | Path | Purpose |
|---|---|---|
| GET | `/api/status` | full JSON: state, fps, seq, switches, logs, fw, dumps, battery, backlight |
| GET | `/api/dumps` | state of `dump.bin`/`rom.bin`: path, size, missing |
| POST | `/api/firmware` | raw body: 2 MiB flash or 0x5C000 mask ROM; saves and restarts |
| GET | `/api/frame` | last PNG frame, `X-Frame-Seq` header; `204` if there is no frame |
| GET | `/api/log` | last 120 log lines |
| GET | `/api/sd?path=/Music` | folder listing + `attached/image/stats` |
| GET | `/api/sd/image` | download the SD card image |
| POST | `/api/sd/mkdir` | `{"path":"/Music","name":"Album"}` |
| POST | `/api/sd/delete` | `{"path":"/Music","name":"book.mp3"}` |
| POST | `/api/sd/format` | `{}` — recreate the FAT32 image |
| POST | `/api/sd/upload?path=/Music&name=book.mp3` | raw `application/octet-stream` |
| GET | `/shot/<name>.png` | saved screenshot |
| POST | `/api/control` | `{"action":"start"\|"stop"\|"restart"\|"screenshot"}` |
| POST | `/api/key` | `{"key":"up","action":"down"\|"up"\|"press"}` |
| POST | `/api/switch` | `{"name":"charging","value":true}`, battery — code 0..127, backlight — 0..100, rtc — `YYYY-MM-DD HH:MM:SS` |

Examples:

```bash
curl -s http://127.0.0.1:8765/api/status | python3 -m json.tool
curl -s -X POST -H 'Content-Type: application/json' \
     -d '{"action":"restart"}' http://127.0.0.1:8765/api/control
curl -s -X POST -H 'Content-Type: application/json' \
     -d '{"name":"battery","value":85}' http://127.0.0.1:8765/api/switch
curl -s -X POST -H 'Content-Type: application/json' \
     -d '{"name":"backlight","value":40}' http://127.0.0.1:8765/api/switch
curl -s -X POST -H 'Content-Type: application/json' \
     -d '{"action":"screenshot"}' http://127.0.0.1:8765/api/control
```

---

## Virtual SD card (UI)

The `VIRTUAL SD CARD` panel is full-width and sits between the top blocks
(`Hardware Bay` / screen / `Input Console`) and `Telemetry & Log`; on narrow
screens — after `Input Console` and before `Hardware Bay`/the telemetry.

What the panel can do:

- the panel is visible **only when the SD CARD switch is on**; when switched on,
  the GUI asks "Restart the emulator?", restarts the
  emulator if you agree, and leaves the switch OFF if you refuse; when switched off it asks
  the same way (refusing leaves the card attached);
- the `ATTACHED` / `PENDING RESTART` status and the `128 MiB` badge; while the
  restart is in progress — `PENDING RESTART` and the hint `restart the emulator to attach
  the card`;
- listing, upload, `+ FOLDER`, delete, `FORMAT` and `IMAGE` are available
  as soon as the switch is ON; the firmware will see the changes after a restart;
- a fill bar and the `used / capacity · free` line, the cluster size;
- a breadcrumb with clickable segments, `↑ UP`, `REFRESH`, `+ FOLDER`,
  `FORMAT` (with `confirm`);
- a folder/file list: name, size, date; a folder opens on click,
  every entry has a delete icon with confirmation; an empty folder
  shows `EMPTY FOLDER`;
- drag-n-drop of files onto the panel: files go one by one into the current
  folder (`POST /api/sd/upload`), then the list and the stats are refreshed;
  dropping firmware onto the device screen is still handled by a separate
  overlay and does not overlap with the SD panel;
- after every operation — a toast `ok`/`error`; every 2.5 s the panel quietly
  re-reads `GET /api/sd` to show changes made by
  the firmware;
- the `IMAGE` button downloads the current image via `GET /api/sd/image`.

Response of `GET /api/sd?path=/Music`:

```json
{
  "ok": true,
  "attached": true,
  "image": "/path/to/sd-card.img",
  "path": "/Music",
  "parent": "/",
  "entries": [
    {"name": "Album", "path": "/Music/Album", "is_dir": true,
     "size": 0, "mtime_iso": "2026-11-08T03:00:00"}
  ],
  "stats": {"capacity": 134217728, "used": 3407872, "free": 130809856,
            "image_size": 134217728, "cluster_size": 4096}
}
```

The backend returns `switch` (the switch), `attached` (the current QEMU really
started with the card) and `restart_required`; the panel shows `ATTACHED`
or `PENDING RESTART`. For the firmware to see the card, turn on `SD CARD`
and agree to the emulator restart.

---

## How frame capture works

1. QEMU starts with `-S` (the CPU is parked).
2. The backend connects to QMP (`unix:run/qmp.sock`) and waits for gdbstub.
3. The GDB batch script patches ViewTask and does `detach` — the CPU runs.
4. The capture thread every ~33 ms performs QMP `pmemsave` of the
   `0x50000000` region, 40960 bytes (128×160×2, RGB565 LE), converts it through
   a precomputed LUT to RGB888 and serves a PNG.
5. The browser polls `/api/frame` every 32 ms and draws into
   `<canvas width=128 height=160>` with `imageSmoothingEnabled = false`;
   CSS `image-rendering: pixelated`.

No external dependencies apart from Pillow (server side only).

---

## Stopping and cleanup

- `Ctrl-C` in the terminal running `./gui` → `server.py` receives SIGINT/SIGTERM,
  calls `Emulator.shutdown()`, kills QEMU (SIGTERM, then SIGKILL)
  and closes QMP.
- If the backend crashed, QEMU may stay behind; check:
  `pgrep -af qemu-system-arm` and, if needed, `pkill -f smartlink-sl6801`.
- Runtime files: `emulator/gui/run/` (can be deleted entirely, it is recreated).

---

## Final test results

Verified on this machine (2026-11-06):

| Check | Result |
|---|---|
| `./gui --port 8765` | came up, URL `http://127.0.0.1:8765/`, QEMU PID assigned |
| Boot + GDB patch | `VIEWTASK patched type=0`, state `starting → running` |
| Live screen | `fps=30.0`, `frame_seq` growing, host RTC clock on the screen |
| Start after Stop | `stopping → stopped → starting → running`, new PID |
| Restart | `stopping → starting → running`, new PID, frames started flowing |
| Double restart | the second request `accepted:false`, boot not broken |
| Screenshot | `emulator/screenshots/gui_20261106_212356.png`, 6168 B, 128×160 |
| Switch battery=110 | `0x6E / 4359 mV / 100%` |
| RTC `2026-11-06 12:34:56` | saved as `2026-11-06T12:34:56` |
| Invalid data | `400` (battery 999, unknown switch, unknown action) |
| Frame while stopped | `204` |
| Screenshot while stopped | `409 no frame captured yet` |
| Ctrl-C / SIGINT | backend and QEMU terminated, no processes left |
| UI (headless Chrome) | no console errors; 1440×1180 and 420×1300 |

Artefacts:

- `emulator/screenshots/gui_20261106_211655.png` — the clock after boot;
- `emulator/screenshots/gui_20261106_212356.png` — the final frame;
- `emulator/screenshots/console_desktop.png` — a screenshot of the whole UI (1440×1180);
- `emulator/screenshots/console_mobile.png` — the 420×1300 responsive layout.

### Virtual SD card panel (2026-11-08)

The UI was checked in headless Chrome 156 against a temporary mock server outside
the repository (the statics from `emulator/gui/static/` + an in-memory implementation of the
`/api/sd*` contract), to avoid depending on parallel work on the
backend.

| Check | Result |
|---|---|
| `node --check app.js` | OK |
| Placement | the panel is below the top blocks and above `Telemetry & Log`; at 420 px — after `Input Console` |
| Listing / entering a folder | `/` → `Music` → `Album`, breadcrumb `/ / Music`, `↑ UP` back |
| `+ FOLDER` / delete | the folder is created and deleted, both actions with a toast |
| Drag-n-drop | 2 files uploaded one by one; a drop onto the SD does not show the firmware overlay |
| External changes | the auto-refresh every 2.5 s picked up a file created outside the panel |
| `FORMAT` | confirm, empty root, the `EMPTY FOLDER` message, toast |
| SD OFF | the panel is hidden; INSERT with a refused restart leaves the switch OFF |
| SD ON | restart confirmation, `PENDING RESTART` → `ATTACHED`, the panel is visible |
| EJECT | restart confirmation, the panel hides, switch OFF |
| JS errors | none (apart from the expected 404 `/ws/audio` from the mock server) |
| Adaptive | 1440×1600 and 420×1800, no horizontal scroll |

Artefacts:

- `emulator/screenshots/sd_panel_desktop_1440.png` — the panel on the desktop,
  with `/Music` open;
- `emulator/screenshots/sd_panel_mobile_420.png` — the 420 px responsive layout;
- `emulator/screenshots/sd_panel_ejected_1440.png` — the `EJECTED` state.

---

## Next steps

1. Route VBUS/battery/headphones/touch/RTC through machine properties
   (`-M ...,vbus=on,battery=0x55`) and QMP `qom-set`.
2. CST816D touch injection and a touch zone over the screen.
3. Long-press/repeat for the KADC buttons and RECORD, if that is confirmed.
4. Serialise the switch state into snapshot/replay.
5. Skins (`skin.json`) and hot reload — see `emulator/docs/ui-and-skins.md`.

---

## Firmware and touch (v1.1)

### Drag-and-drop firmware upload

Drag a `.bin`/`.dump`/`.img` onto the device screen (or anywhere in the window) —
the `DROP FIRMWARE` overlay appears. On release the file is saved to
`emulator/gui/run/`, QEMU restarts with that image, and in the telemetry
`FIRMWARE` shows the name of the uploaded file.

Limits: up to 16 MiB; an empty image (all `0x00/0xFF`) is rejected.
The choice lives until the GUI itself is restarted (on start
`smartlink_flash/dump.bin` is used again).

API: `POST /api/firmware` (raw body + the `X-Filename` header).

### Touch

A click and a drag across the screen become pointer events and go to
`POST /api/touch` as `{"x":0..127,"y":0..159,"action":"down|move|up"}`.
A neon touch marker is drawn on the screen.

In the QEMU model these map to CST816D registers through the QOM properties
`touch-x`, `touch-y`, `touch-gesture`, `touch-pressed`; until those properties
are added to the QEMU build, the events are marked as `state only`.

### Button injection (QOM)

- `POWER` → QOM `power-button` (`press`/`release`, auto-release after 180 ms).
  If `DEVICE POWER` was OFF, `POWER down/press` first sets
  `switches.power=true` (persist) and removes the `POWER OFF` placeholder; for
  QEMU in the `paused` state a QMP `cont` is sent before the injection.
  So that a short PMU press does not leave the panel in `SLEEP MODE`, after the release
  the previous backlight level is restored (100 %, if the screen was
  off). `POST /api/key` returns the current `switches`, so the UI
  updates the toggle and the overlay immediately, without waiting for the next `/api/status`.
- `OK` → QOM `kadc-raw-ch1` (`0x20` = press → keycode `0x43`, `0x0FFF` = released).
- The remaining buttons are only logged for now: their key-ADC thresholds/codes have not yet been
  mapped to names.

Check: `POST /api/key {"key":"ok","action":"press"}` → `injected: true`;
the IRQ3/PMU power event reaches the key manager. For the OFF → POWER scenario:
`POST /api/switch {"name":"power","value":false}` → `POST /api/key
{"key":"power","action":"down"}` → the response contains `switches.power=true`,
the overlay hides, then `action:"up"` sends `power-button=release`.

### Parallel instances

By default all runs use `emulator/gui/run/` (flash-nv, the QMP socket,
hw-state, screenshots). For several GUIs at once, set a separate
directory:

```bash
GUI_RUN_DIR=/tmp/sl6801-run2 ./gui --port 8802
```

Then each process has its own `qmp.sock`, `flash-nv.bin` and `hw-state.json`.
