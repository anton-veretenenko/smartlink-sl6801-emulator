**English** · [Русский](README.ru.md)

# Standalone GUI

Two packaging levels:

1. **PyInstaller onedir** — the directory `emulator/standalone/dist/sl6801-gui/` with Python modules,
   QEMU, images and web assets (GDB optional). Used as the backend.
2. **A single AppImage file with an embedded browser (Electron)** — the recommended
   option for launching with a double click, without a system browser and without Python
   on the user's machine.

---

## 1. AppImage + embedded Chromium (main option)

### Why Electron and not pywebview/Tauri

| Option | Browser | "Single file" | Verdict |
|---|---|---|---|
| **Electron** | Chromium inside Electron | yes, AppImage ~152 MiB | **chosen** |
| pywebview + PyInstaller | WebKitGTK (system `libwebkit2gtk-4.1`) | only with `linuxdeploy-plugin-gtk`; drags in GTK/WebKit, hundreds of MB, WebKit/GTK versions must match the system | fragile |
| Tauri 2 | system WebKitGTK | no: WebKitGTK is not bundled, on Linux a system webview is still required anyway | does not fit "everything in one" |
| CEF / pycef | Chromium inside | yes, but the bindings are old, Python version support lags behind | not chosen |

Electron provides a predictable Chromium (independent of the system browser and
WebKitGTK), packages into a single AppImage and is well documented.
Python/QEMU remain a sidecar process — exactly the same PyInstaller bundle.

### Build

```bash
./emulator/standalone/appimage/build_appimage.sh
```

What is needed on the build machine:

- `curl`, `unzip`, `mksquashfs` (the `squashfs-tools` package);
- a working `emulator/standalone/dist/sl6801-gui/sl6801-gui` (if it is missing, the script
  calls `emulator/standalone/build.sh`);
- internet access for the first download of Electron and appimagetool (they are placed in
  `emulator/standalone/.cache/`, a repeat build works offline);
- for the icon: `inkscape` or ImageMagick (`convert`).

Variables:

```bash
ELECTRON_VERSION=45.2.3   # Electron version
SL6801_CACHE=...          # cache dir (default emulator/standalone/.cache)
KEEP_APPDIR=1             # keep the staged AppDir for debugging
SKIP_BACKEND_BUILD=1      # do not rebuild the PyInstaller bundle
```

Result:

```
emulator/standalone/dist/SL6801-Station-x86_64.AppImage   (~151 MiB)
```

The public build **does not contain** `rom.bin` / `dump.bin` /
`bank_00400000.bin`: on the first launch the GUI shows a
**Bring your own dump** window (two files + drag-n-drop). For a personal build with
dumps: `SL6801_BUNDLE_DUMPS=1 ./emulator/standalone/build.sh`; do not publish such an
AppImage in a public release.

AppImage composition (uncompressed AppDir ~418 MiB):

| Component | Size | Note |
|---|---:|---|
| Electron 45.2.3 (Chromium) | ~275 MiB | the browser itself + ICU, ffmpeg, SwiftShader |
| Python/Pillow backend (without QEMU) | ~41 MiB | Python runtime, Pillow, `server.py`, `runner.py`, hw modules |
| `bin/qemu-system-arm` + `qemu-portable/` | ~85 MiB | portable build (`emulator/qemu/portable`) + `LD_LIBRARY_PATH` wrapper |
| `bin/gdb` + ncurses | ~11 MiB | ViewTask boot patch |
| images/firmware/web assets | ~3.5 MiB | rom.bin, bank_00400000.bin, dump.bin, rom_stub.bin, static |

Structure:

```
AppDir/
  AppRun
  smartlink-sl6801.desktop
  smartlink-sl6801.png
  .DirIcon
  usr/bin/smartlink-sl6801 -> ../lib/smartlink-sl6801/electron
  usr/lib/smartlink-sl6801/                 # Electron runtime
  usr/lib/smartlink-sl6801/resources/app/   # main.js, preload.js, splash.html, package.json
  usr/lib/smartlink-sl6801/resources/backend/  # PyInstaller onedir + QEMU
  usr/share/applications/...
  usr/share/icons/hicolor/256x256/apps/...
```

### Running

```bash
chmod +x SL6801-Station-x86_64.AppImage
./SL6801-Station-x86_64.AppImage          # or double-click
```

If the system has no FUSE (container, minimal installation):

```bash
./SL6801-Station-x86_64.AppImage --appimage-extract-and-run
```

`--appimage-extract-and-run` unpacks the AppImage into
`/tmp/appimage_extracted_*` (~409 MiB) and **does not delete** the directory after exit —
it can be removed manually. A normal FUSE launch mounts squashfs into
`/tmp/.mount_*` and unmounts automatically.

### Where data is written

The AppImage is mounted read-only, therefore all mutable paths are redirected into
the user directory:

```
$XDG_DATA_HOME/sl6801/            (default ~/.local/share/sl6801)
  run/           flash-nv.bin, qmp.sock, qemu.log, patch.log, m2_tasks_local.gdb
  emulator/      writable EMU root; screenshots/gui_*.png
  logs/          backend-*.log (stdout/stderr backend), shell.log
  downloads/     files saved from the UI
  window.json    window size/position
```

Overrides that the Electron launcher sets for the backend:

- `GUI_RUN_DIR=$DATA_DIR/run`
- `SL6801_EMU=$DATA_DIR/emulator`

`entry.py` uses `os.environ.setdefault()`, so these values
override the paths inside squashfs. QEMU, ROM, the flash image and static files
are read directly from the mounted AppImage.

### Embedded browser behaviour

- The UI opens in an Electron `BrowserWindow` (`http://127.0.0.1:<random>/`),
  the system browser is not launched: the backend starts with `--no-open`,
  `window.open`/`will-navigate` are restricted to the backend origin.
- The backend is started with `--port 0`; Electron parses the line `GUI URL : ...`
  from stdout and only then loads the page.
- Screenshots/recordings from the UI are saved through the **native Electron dialog**
  (`preload.js` → `window.slShell.saveFile` → IPC `sl-save-file` →
  `dialog.showSaveDialog`), and not through `<a download>` and not through
  `showSaveFilePicker`. The dialog opens with the name `sl6801-*.png/.webm`
  and a type filter; cancellation returns `{canceled:true}`. If the bridge
  is unavailable (regular browser, `./gui`), the previous
  `showSaveFilePicker` is used, then `<a download>`.
  For automated tests without a dialog: `SL6801_SAVE_TEST=/tmp/dir` — files are written
  there directly, without showing a window.
- Other downloads (`<a download>` in a regular browser, log export)
  are still handled by `will-download` and end up in `downloads/`.
- Window 1500×1000, the position is saved in `window.json`.
- GPU is disabled by default (`--disable-gpu`): the UI is DOM + a 128×160 frame,
  software rendering is more stable on VMs/old drivers.
  To enable hardware acceleration:
  `SL6801_GPU=1 ./SL6801-Station-x86_64.AppImage`.
- Closing the window terminates the backend and QEMU; if it hangs, after 8 s
  a `SIGKILL` is sent to the whole process group.

### Verification (this machine, 2026-11-08)

Verified from `/tmp` with a clean `HOME`, without access to the repository:

- The AppImage was built, size **152 MiB** (159 357 432 bytes).
- Launch: the window opened, the UI rendered, `/api/status` → `running`,
  **30.0 fps**, `frame_seq` grows.
- Buttons via real clicks in the window: **STOP** → `stopped`; **START** →
  `running`, 30 fps; **RESTART** → `running`, 30 fps.
- The renderer contains `typeof window.slShell.saveFile === "function"`
  (checked via CDP).
- IPC check: `saveBlobAs(new Blob(...), ...)` returned `"saved"`, the file
  appeared in `SL6801_SAVE_TEST=/tmp/sl-save-test`; the entry in `shell.log`
  `save(test): ...`.
- **SCREENSHOT** with `SL6801_SAVE_TEST=/tmp/sl-save-test` →
  `/tmp/sl-save-test/sl6801-*.png` (a valid 128×160 PNG); without the env
  a **native GTK "Save file" dialog** opens, saving writes the file
  into `$XDG_DATA_HOME/sl6801/downloads/` (verified).
- The server-side copy of the frame is still written to
  `$XDG_DATA_HOME/sl6801/emulator/screenshots/gui_*.png`.
- Logs: `$XDG_DATA_HOME/sl6801/logs/backend-*.log`, `shell.log`;
  QEMU logs in `run/`.
- The system browser was not launched (the process tree contains only
  `electron`/`sl6801-gui`/`qemu-system-arm`).
- Regular browser mode: `window.slShell === undefined`,
  `showSaveFilePicker` is present; a `saveBlobAs` call went to the picker
  (`suggestedName`/`types` passed), on cancellation — `"canceled"`;
  without the picker — the `<a download>` branch (`"downloaded"`).
- Closing the window: `backend exit code=0`, `electron`/`sl6801-gui`/QEMU
  exited, there are no "hanging" processes.
- Read-only squashfs simulation: the AppDir tree was set to `chmod -R a-w`;
  the application started, QEMU ran at 30 fps, the screenshot was written into
  the user directory — there are no attempts to write inside the AppDir.
- GDB is absent from the bundle (`bin/gdb` missing), the boot patch is executed
  QEMU-side (`VIEWTASK patched (qemu-side)`), the backend is 126 MiB instead of 137.

### Limitations and what remains

- **QEMU**: `emulator/standalone/build.sh` automatically takes the portable build from
  `emulator/qemu/portable` if it supports the current machine
  (`viewtask-local=` present in `-M smartlink-sl6801,help`), and
  wraps it into `bin/qemu-system-arm` with `LD_LIBRARY_PATH` pointing to
  `bin/qemu-portable/lib`. The current AppImage uses exactly the portable one:
  glibc/libm/the dynamic loader remain system, while glib/gio/gobject,
  libselinux, libmount, libffi, pcre2, z and `share/qemu` lie inside.
  If the portable build is outdated/not built, the script falls back to the in-tree QEMU from
  `emulator/qemu/work` (then system glib/curl/gnutls/alsa
  etc. are needed again). Sound in QEMU goes through `-chardev socket` into the GUI, therefore
  the absence of an ALSA driver in the portable QEMU does not hinder recording/spectrum.
- **glibc**: the binaries are built on Ubuntu 24.04 x86_64. On systems with an
  old glibc (< 2.39) a failure is possible; the AppImage must be built on the
  oldest target OS.
- **GDB** is no longer part of the bundle: ViewTask is patched inside QEMU
  (`viewtask-local=on`), the backend shrank by ~11 MiB. For the old
  fallback mode build the backend with `INCLUDE_GDB=1` and run with
  `SL6801_GDB_PATCH=1`; then `arm-none-eabi-gdb` + ncurses come back into
  `bin/gdb/`.
- **FUSE**: a normal AppImage launch requires `libfuse.so.2`/FUSE. In a
  container/minimal system use
  `--appimage-extract-and-run` (the unpack directory is not deleted).
- **Sandbox**: the AppImage is mounted with `nosuid`, therefore Chromium is launched
  with `--no-sandbox`. The renderer is isolated by `contextIsolation`, loads only
  the local backend; for a local UI this is acceptable.
- **GPU**: off by default; `SL6801_GPU=1` enables the hardware path.
- **Sound**: QEMU delivers PCM through a socket to the GUI process; audible
  playback requires working ALSA/PulseAudio in the system, but the QEMU binary
  no longer depends on it.
- **Wayland**: verified on X11; Electron is launched with
  `ELECTRON_OZONE_PLATFORM_HINT=auto`, on Wayland it should go through
  XWayland/ozone.

### Files

```
emulator/standalone/
  electron/main.js          # Electron shell: backend sidecar, window, IPC save, shutdown
  electron/preload.js       # contextBridge: window.slShell.saveFile
  electron/package.json
  electron/splash.html      # splash while the backend starts
  appimage/build_appimage.sh
  appimage/AppRun
  appimage/smartlink-sl6801.desktop
  appimage/smartlink-sl6801.svg
  appimage/smartlink-sl6801.png   # generated at build time
  dist/SL6801-Station-x86_64.AppImage
```

---

## 2. PyInstaller onedir (backend / debug option)

Building the directory:

```bash
./emulator/standalone/build.sh
```

The first launch creates the venv `/tmp/opencode/pyi-venv` (or `PYI_VENV=...`)
and installs `pyinstaller`, `pillow`.

Result:

```
emulator/standalone/dist/sl6801-gui/
  sl6801-gui            # launcher (server.py + runner + hw)
  _internal/            # Python, Pillow
  data/
    gui/static/         # HTML/CSS/JS
    images/             # rom.bin, bank_00400000.bin
    firmware/rom_stub.bin
    flash/dump.bin
    emulator/scripts/   # m2_tasks_local.gdb
    emulator/tools/     # inspect_dump.py
  bin/qemu-system-arm   # wrapper: portable QEMU + bundled libs
  bin/qemu-portable/    # bin/lib/share of the portable build
  run/                  # flash-nv, switches, screenshots, audio
```

`bin/gdb/` is absent by default (QEMU-side ViewTask patch); for the old
mode build with `INCLUDE_GDB=1`.

Launch:

```bash
./emulator/standalone/dist/sl6801-gui/sl6801-gui --no-open --port 8899
# then open http://127.0.0.1:8899/
```

Without `--no-open` the launcher opens the browser. The `--app` option (chromeless Chrome)
works as in a regular `./gui` — it is a separate mode, the AppImage does not
use it.

Limitations of the PyInstaller directory:

- QEMU depends on system libraries (glib, libasound, etc.);
- GDB is needed only for the ViewTask boot patch (not included by default);
- porting to another machine requires a compatible glibc/glib.
