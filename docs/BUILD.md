# Build and run

## Prerequisites

- Linux x86_64, Python 3.11+, GNU Make, `arm-none-eabi-gcc` 13.3
- `squashfs-tools`, `curl`, `unzip` for the AppImage
- QEMU built from the patched source in `emulator/qemu` (the build script
  does this)
- A **dump of your own device**; vendor firmware/ROM are not in this repo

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
