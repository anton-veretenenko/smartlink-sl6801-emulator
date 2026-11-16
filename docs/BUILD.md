# Build and run

## Prerequisites

- Linux x86_64, Python 3.11+, GNU Make, `arm-none-eabi-gcc` 13.3
  (for the ROM stub; the bundled toolchain path is used when present,
  otherwise `arm-none-eabi-gcc` from `PATH`)
- `curl`, `unzip`, `squashfs-tools` for the AppImage
- network access on the first build (QEMU, Electron and appimagetool are
  downloaded once and cached)
- A **dump of your own device**; vendor firmware/ROM are not in this repo

## Where the dependencies come from

Nothing third-party is committed to this repository. The build scripts fetch
what they need once and keep it in git-ignored directories:

| Dependency | Version | Fetched from | Cached at | Override |
|---|---|---|---|---|
| QEMU source | 8.2.2 | `download.qemu.org` | `emulator/qemu/work/qemu-8.2.2/` | `QEMU_TARBALL=/path/qemu-8.2.2.tar.xz` |
| Electron runtime | 45.2.3 | GitHub `electron/electron` releases | `emulator/standalone/.cache/` | `ELECTRON_ZIP=/path/electron-…zip` |
| appimagetool | continuous | GitHub `AppImage/appimagetool` | `emulator/standalone/.cache/` | `APPIMAGETOOL=/path/appimagetool-x86_64.AppImage` |

The QEMU tarball is also picked up from `tools/qemu/qemu-8.2.2.tar.xz` if you
pre-download it. The patch applied to QEMU lives in `emulator/qemu`; the
build needs `gcc`, `make`, `meson` and `ninja` (the script installs
`meson`/`ninja` into `~/.local` if they are missing) and about 1.5 GB of
disk in `emulator/qemu/work/`.

If a download fails, the script stops with the exact URL and the environment
variable to point at a local copy.

Remove `emulator/qemu/work/`, `emulator/standalone/.cache/`,
`emulator/standalone/{build,dist}/` to reclaim the space.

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

## 2. Emulator GUI (development)

```bash
./gui                 # starts the HTTP server + QEMU
./gui --port 8793 --no-open
```

## 3. Desktop bundle / AppImage

```bash
./emulator/standalone/build.sh
./emulator/standalone/appimage/build_appimage.sh
```

The shipped AppImage contains no `rom.bin`, `dump.bin` or
`bank_00400000.bin`: the user provides them on first run.

## 4. First run without dumps

If `dump.bin` / `rom.bin` are not bundled, the GUI opens the
**Bring your own dump** dialog. Select both files or drag them onto the
window. Sizes:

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
python3 emulator/tests/ui_launcher_test.py
```

The test needs a running emulator and a screen; see the script header.
