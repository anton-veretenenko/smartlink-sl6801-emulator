# Build and run

There are two ways to build the AppImage:

- **Docker** — one command, reproducible, Ubuntu 20.04 / glibc 2.31; the
  result runs on 20.04, 22.04, 24.04 and most x86_64 distributions.
  Recommended for anything you share or publish.
- **Native** — the same scripts on the host; needed if you want to work on
  the emulator itself (`./gui`, QEMU rebuilds, GDB).

## Prerequisites

**Docker path:** Docker (any recent version) and network access on the first
build. Nothing else: the image brings gcc, meson, ninja, Python, PyInstaller
and squashfs-tools.

**Native path:**

- Linux x86_64, Python 3.11+, GNU Make, `arm-none-eabi-gcc` + `objcopy`
  (for the ROM stub; taken from `PATH`, or point `TOOLCHAIN=` at a
  toolchain directory, e.g.
  `TOOLCHAIN=/opt/arm-gnu-toolchain-13.3 ./emulator/standalone/build.sh`)
- `curl`, `unzip`, `squashfs-tools` for the AppImage
- network access on the first build (QEMU, Electron and appimagetool are
  downloaded once and cached)

Both paths need a **dump of your own device**; vendor firmware/ROM are not
in this repo.

## Where the dependencies come from

Nothing third-party is committed. Both paths download QEMU, Electron and
appimagetool once and keep them in git-ignored directories.

| Dependency | Version | Fetched from | Native cache | Docker cache |
|---|---|---|---|---|
| QEMU source | 8.2.2 | `download.qemu.org` | `emulator/qemu/work/` | `tools/qemu/` |
| Electron runtime | 45.2.3 | GitHub `electron/electron` releases | `emulator/standalone/.cache/` | `tools/electron-runtime/` |
| appimagetool | continuous | GitHub `AppImage/appimagetool` | `emulator/standalone/.cache/` | `tools/appimagetool/` |

QEMU is built from the upstream `8.2.2` tarball plus the patch in
`emulator/qemu` (the patch is what the published fork branch contains). To
build from the fork instead:

```bash
QEMU_GIT=https://github.com/anton-veretenenko/qemu QEMU_REF=sl6801-machine \
    ./emulator/scripts/build_qemu_m1.sh
```

That mode clones the branch and skips the patch; it needs the QEMU
submodules, so it downloads more than the tarball. QEMU is rebuilt from the
tarball on every Docker build. Native builds also need `gcc`, `make`, `meson` and
`ninja` (the script installs `meson`/`ninja` into `~/.local` when missing)
and about 1.5 GB of disk in `emulator/qemu/work/`.

A failed download stops the build with the URL and the variable to point at
a local copy (`QEMU_TARBALL=`, `ELECTRON_ZIP=`, `APPIMAGETOOL=`).

Remove `emulator/qemu/work/`, `emulator/standalone/.cache/`,
`emulator/standalone/{build,dist}/`, `tools/` and
`emulator/standalone/docker/out/` to reclaim the space.

## 1. Dump your player

```bash
git clone https://github.com/anton-veretenenko/smartlink_flash
cd smartlink_flash
make
# bootloader mode: power off, hold the boot key, plug USB
# chunked, resumable, with USB retries
sudo python3 dump_chunks.py --out dump.bin --start 0 --end 0x200000
```

You also need the mask ROM (it is inside the SoC, not in the flash dump):

```bash
sudo ./smtlink_dump init read_mem 0 0x5C000 rom.bin
# or in card-reader mode:
sudo ./smtlink_dump --id 301a:2801 read_mem 0 0x5C000 rom.bin
```

`bank_00400000.bin` is not required. Do not commit any of these files.

## 2. Run the emulator (development)

```bash
./gui                 # starts the HTTP server + QEMU
./gui --port 8793 --no-open
```

This is the native path: it uses `emulator/qemu/work/qemu-8.2.2` and builds
QEMU on first use.

## 3. Build the AppImage

### Option A — Docker (recommended)

```bash
./emulator/standalone/docker/build.sh
```

The script builds the toolchain image once (Ubuntu 20.04 with gcc, meson,
ninja, Python, PyInstaller and `gcc-arm-none-eabi`), copies the working tree
into a scratch dir, downloads QEMU/Electron/appimagetool into `tools/` on the
host, mounts them read-only into the container, rebuilds QEMU from the patch
and writes artifacts to `emulator/standalone/docker/out/<image>/`:

```
SL6801-Station-x86_64.AppImage
SL6801-Station-x86_64.AppImage.sha256
sl6801-gui.tar.gz            # onedir PyInstaller bundle
manifest.txt
```

Useful knobs: `BASE_IMAGE=ubuntu:22.04`, `REBUILD_IMAGE=1`, `NO_CACHE=1`,
`JOBS=…`, `KEEP_WORK=1`, `OUT_DIR=…`.

### Option B — native

```bash
./emulator/standalone/build.sh
./emulator/standalone/appimage/build_appimage.sh
```

Both options produce the same BYOD AppImage: it contains no `rom.bin`,
`dump.bin` or `bank_00400000.bin`; the user provides them on first run.

## 4. First run without dumps

The GUI opens the **Bring your own dump** dialog. Select both files or drag
them onto the window. Sizes:

- `dump.bin` — `2,097,152` bytes (2 MiB SPI NOR);
- `rom.bin` — `376,832` bytes (`0x5C000` mask ROM).

`bank_00400000.bin` is not required.

The files are copied to the emulator data directory
(`~/.local/share/sl6801/.../dumps/`). For a personal build with dumps
embedded:

```bash
SL6801_BUNDLE_DUMPS=1 ./emulator/standalone/build.sh
```

Keep such an image private.

## 5. Tests

```bash
python3 emulator/tests/ui_launcher_test.py        # needs a running emulator
./emulator/standalone/docker/test.sh              # AppImage smoke test in Docker
```

See the script headers for details.
