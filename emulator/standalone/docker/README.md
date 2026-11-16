# Reproducible Linux build in Docker

This directory builds the SL6801 standalone GUI from the current working
tree in a throw-away Ubuntu container. The build scripts in `emulator/standalone/`
and `emulator/scripts/` are used **unmodified**; everything here is
orchestration and verification.

- Primary target: **Ubuntu 20.04**, glibc **2.31**. That is the oldest glibc
  current Electron/Chromium builds support, so the result runs on 20.04,
  22.04, 24.04 and most other x86_64 distributions.
- Artifacts: PyInstaller onedir + single-file Electron AppImage.
- Nothing is written into the repository except `emulator/standalone/docker/out/`
  (gitignored). The source tree is copied to `/tmp/opencode/...` first.

---

## Quick start

```bash
# Ubuntu 20.04 build (default)
emulator/standalone/docker/build.sh

# Output
emulator/standalone/docker/out/ubuntu-20.04/
  SL6801-Station-x86_64.AppImage   150 MiB
  sl6801-gui-onedir.tar.gz          45 MiB
  SHA256SUMS  manifest.txt  toolchain.txt  base-image.txt  build.log

# Smoke-test in clean Ubuntu 20.04 and 22.04 containers
emulator/standalone/docker/test.sh
```

Optional Ubuntu 22.04 build (for comparison; the resulting binary requires
glibc 2.35 and therefore is **not** backward compatible with 20.04). The
Dockerfile supports `BASE_IMAGE=ubuntu:22.04`, but that combination was not
exercised in the recorded run below:

```bash
BASE_IMAGE=ubuntu:22.04 emulator/standalone/docker/build.sh
BASE_IMAGE=ubuntu:22.04 TEST_BASES="ubuntu:22.04" emulator/standalone/docker/test.sh
```

---

## What the container does

`emulator/standalone/docker/build.sh`:

1. builds the toolchain image from `Dockerfile` (`ubuntu:20.04` by default);
2. rsyncs the working tree to `/tmp/opencode/sl6801-docker/<name>/src`,
   excluding `.git`, host-built QEMU trees, previous `emulator/standalone/dist`,
   `emulator/standalone/.cache` and the 1.2 GiB ARM toolchain (only
   `arm-none-eabi-gdb` is copied);
3. runs `build-sl6801` inside the container as the host UID/GID;
4. copies the artifacts and manifests back to `emulator/standalone/docker/out/<name>/`;
5. removes the container (`docker run --rm`) and the scratch tree.

Inside the container (`build-in-container.sh`):

| Step | Command | Result |
|---|---|---|
| 1 | `emulator/scripts/build_qemu_m1.sh` | in-tree QEMU 8.2.2 (`emulator/qemu/work`) |
| 2 | `emulator/scripts/build_qemu_portable.sh` | portable QEMU + bundled non-glibc libraries |
| 3 | `PYI_VENV=/tmp/pyi-venv emulator/standalone/build.sh` | onedir bundle (Qt-free, stdlib HTTP UI) |
| 4 | `emulator/standalone/appimage/build_appimage.sh` | Electron 45.2.3 AppImage |

The portable QEMU build is added on top of the required `build_qemu_m1.sh`
because `emulator/standalone/build.sh` prefers `emulator/qemu/portable`: it bundles
glib/gio/gobject/libfdt/etc. (12 shared libraries) and keeps the clean
runtime dependency list small. Without it the bundle would need
`libglib2.0-0` and friends installed on the target machine.

The image installs: `build-essential`, `ninja-build`, `pkg-config`,
`python3`, `python3-venv`, `python3-pip`, `libglib2.0-dev`, `zlib1g-dev`,
`libfdt-dev`, `git`, `curl`, `file`, `patch`, `rsync`, `unzip`,
`squashfs-tools`, `imagemagick`, `libfuse2`, `xz-utils`. QEMU 8.2 needs
meson >= 0.63 while 20.04 ships 0.53, so the image installs
**meson 1.3.2** from PyPI. `ninja` comes from apt.

`emulator/standalone/build.sh` is not edited. Its default `PYI_VENV=/tmp/opencode/pyi-venv`
is overridden with `PYI_VENV=/tmp/pyi-venv`; the venv is pre-created with
`pyinstaller==6.22.3` and `pillow==10.4.0` (see
`pyinstaller-requirements.txt`) so the script's own "install if missing"
branch is skipped.

### Docker / FUSE notes

Docker usually has no `/dev/fuse`, so the build always sets
`APPIMAGE_EXTRACT_AND_RUN=1`. appimagetool extracts itself and creates the
squashfs without mounting anything. The resulting AppImage is likewise
tested with `APPIMAGE_EXTRACT_AND_RUN=1` (or `--appimage-extract-and-run`).

---

## Actual build result (2026-11-08)

Built from this working tree on an x86_64 host with Docker 27.1.1.

```
base image   : Ubuntu 20.04.6 LTS
base digest  : ubuntu@sha256:8feb4d8ca5354def3d8fce243717141ce31e2c428701f6682bd2fafe15388214
source commit: b807da1e0d35703d0b0d5499e6781528ba28a81c (+ dirty working tree)
gcc          : 9.4.0
python       : 3.8.10
glibc        : 2.31
meson        : 1.3.2
ninja        : 1.10.0
QEMU         : 8.2.2
Electron     : 45.2.3
PyInstaller  : 6.22.3
Pillow       : 10.4.0
```

| Artifact | Bytes | Human |
|---|---:|---:|
| `SL6801-Station-x86_64.AppImage` | **157 231 608** | 150.0 MiB |
| `sl6801-gui-onedir.tar.gz` | **47 053 735** | 44.9 MiB |
| `sl6801-gui/` (unpacked onedir) | **141 609 218** | 135.1 MiB |

SHA-256:

```
2ebd9d3fe81337bdb53814ce920f95853f2b586e2120b1d8198edbb885ebe7ad  SL6801-Station-x86_64.AppImage
18391b987685d6934a3bb1b7f1a536db8f52738d1a06a630e08e5b25835e2ee8  sl6801-gui-onedir.tar.gz
```

The AppImage contains Electron/Chromium (~275 MiB uncompressed), the
backend (~135 MiB) and the portable QEMU (~112 MiB); squashfs+zstd brings
it down to 150 MiB. The current `emulator/standalone/build.sh` omits GDB by default
(`INCLUDE_GDB=0`) because QEMU patches ViewTask itself, which saves another
~11 MiB compared to the earlier GDB-inclusive bundle.

### Shared-library / glibc check

`manifest.txt` records `ldd` of the bundled QEMU. (The manifest is written
inside the build image, which has system glib installed, so its `ldd` lines
show the system paths. The clean-container log
`test-*-backend.log` shows the same binary resolving every non-glibc
library from `bin/qemu-portable/lib`.) In the bundle, QEMU is a wrapper
(`bin/qemu-system-arm`) that sets
`LD_LIBRARY_PATH=$HERE/qemu-portable/lib`, so the real binary resolves:

```
libfdt.so.1, libz.so.1, libgio-2.0.so.0, libgobject-2.0.so.0,
libglib-2.0.so.0, libgmodule-2.0.so.0, libmount.so.1,
libselinux.so.1, libffi.so.7, libpcre.so.3, libblkid.so.1,
libpcre2-8.so.0
```

`libc`, `libm`, `libpthread`, `libdl`, `libutil`, `libresolv` and the
dynamic loader come from the target system (bundling glibc is not
ABI-safe). **`libasound` is absent** — QEMU is configured with
`--disable-alsa/--disable-pa/--disable-jack/--disable-oss`, which also
drops the other host-audio backends.

Maximum required glibc symbol version:

```
sl6801-gui/sl6801-gui   GLIBC_2.14
qemu-system-arm         GLIBC_2.30
```

Electron/Chromium itself is the component that effectively pins the
minimum to glibc 2.31; that is exactly why the build base is 20.04.

---

## Smoke tests in clean containers

`emulator/standalone/docker/test.sh` builds a minimal runtime image
(`Dockerfile.test`, no compilers, no repo, no host Python/Qt/GTK) and runs
the artifact from `/tmp`. For each artifact directory it tests the recorded
build base plus `ubuntu:22.04` (forward compatibility).

A test performs:

1. copy/unpack the artifact into `/tmp` and start it from a clean cwd;
2. `GET /api/status` and an explicit idle state (backend) or running state
   (AppImage autostarts);
3. `POST /api/control {"action":"start"}` when the backend starts idle;
4. wait for `state=running` and **fps >= 24** (target 30);
5. verify `frame_seq` advances over 2 s, `GET /api/frame` is a PNG;
6. `POST /api/control {"action":"screenshot"}` and verify the PNG exists;
7. `stop`, assert `state=stopped` and no `qemu-system-arm` process;
8. `start` again, verify 30 fps, `stop`;
9. for the AppImage, verify the Electron process is still alive.

Actual results (logs are kept as `out/ubuntu-20.04/test-*.log`):

| Container | Artifact | Start | FPS | Frames / 2 s | Screenshot | Pass |
|---|---|---|---:|---:|---|---|
| Ubuntu 20.04 | onedir backend | enabled | 30.6 → 30.0 | +62 | written | ✅ |
| Ubuntu 20.04 | AppImage (Xvfb) | autostart/restart | 30.7 → 30.0 | +62 | written | ✅ |
| Ubuntu 22.04 | onedir backend | enabled | 30.7 → 30.1 | +61 | written | ✅ |
| Ubuntu 22.04 | AppImage (Xvfb) | autostart/restart | 30.8 → 30.0 | +62 | written | ✅ |

Screenshots were 6.1 KiB PNGs at 128×160. Both artifacts used in these
tests were built once on 20.04. No QEMU or Electron process survived.
`test.sh` uses `docker run --rm`, labels its containers (`sl6801-test=1`)
and removes stale ones on start/exit.

Run it yourself:

```bash
emulator/standalone/docker/test.sh emulator/standalone/docker/out/ubuntu-20.04

# only one mode / one base
TEST_MODES=backend TEST_BASES="ubuntu:20.04" \
    emulator/standalone/docker/test.sh emulator/standalone/docker/out/ubuntu-20.04

# keep the runtime image for debugging
KEEP_TEST_IMAGES=1 emulator/standalone/docker/test.sh
```

AppImage under Xvfb uses `xvfb-run`; `Dockerfile.test` installs the GTK/
NSS/GTK-family runtime libraries Chromium needs, but none of them are
required by the PyInstaller backend test (that test runs in the same image
without using them).

---

## Reproducibility notes

Pinned or recorded:

- base image tag + digest (`base-image.txt`);
- QEMU `8.2.2` (`QEMU_VERSION`);
- Electron `45.2.3` (`ELECTRON_VERSION`);
- PyInstaller `6.22.3`, Pillow `10.4.0`;
- meson `1.3.2`, ninja from apt;
- `SOURCE_DATE_EPOCH=1700000000`.

Still floating:

- PyPI transitive dependencies of PyInstaller (resolved at build time,
  printed by `pip freeze` in `manifest.txt`);
- `appimagetool` uses the upstream `continuous` release. The build records
  its SHA-256 in `manifest.txt`
  (`e8c1169c4af66c3184d7ee110713d4be04befe671fa358e2c1591ee840553b03`
  for this run). To pin it, place a checked binary at
  `emulator/standalone/.cache/appimagetool-x86_64.AppImage` in the source copy; the
  build script reuses it;
- `ubuntu:20.04` tag: the digest is recorded, so a future tag move and a
  rebuild can be compared.

The AppImage is built with zstd squashfs. The build needs network access
for the QEMU tarball, Electron zip, appimagetool and the PyPI packages
(~1.2 GiB total). Expect ~10–15 minutes on 16 vCPUs and ~8 GiB free disk
for the scratch tree.

---

## Files

```
emulator/standalone/docker/
  Dockerfile                     build image (ubuntu:20.04 by default)
  Dockerfile.test                minimal runtime image for smoke tests
  build.sh                       host driver: image + source copy + container
  build-in-container.sh          QEMU x2, PyInstaller, AppImage, manifest
  test.sh                        host driver: clean containers + API tests
  test-in-container.sh           the actual Start/Stop/FPS test
  pyinstaller-requirements.txt   pinned PyInstaller/Pillow
  README.md                      this file
  windows-notes.md               Windows: what is real and what is not
  out/                           artifacts (gitignored)
```

No repository source files are modified by the build. The only paths
created in the checkout are `emulator/standalone/docker/out/`; the throw-away source
copy lives under `/tmp/opencode/sl6801-docker/` and is deleted afterwards.

For Windows see [`windows-notes.md`](windows-notes.md).
