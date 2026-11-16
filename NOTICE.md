# Third-party components

This project builds on open-source work. The emulator's own code is
Apache-2.0 ([`LICENSE`](LICENSE)); documentation, screenshots and the GIF are
CC BY 4.0 ([`LICENSE-docs`](LICENSE-docs)).

## smartlink_flash (dumping tool)

Our dump instructions use a fork of
[`smartlink_flash`](https://github.com/ilyakurdyukov/smartlink_flash) by
**Ilya Kurdyukov** (`ilyakurdyukov`), with USB timeout/retry handling and
chunked helpers added on top. The upstream repository does not ship a
`LICENSE` file; the source headers carry the "AS IS" disclaimer and the
original authorship is kept in the files. Fork:
[`anton-veretenenko/smartlink_flash`](https://github.com/anton-veretenenko/smartlink_flash).

## QEMU machine model (GPL-2.0)

`emulator/qemu/smartlink_sl6801.c`, `smartlink_audio.c` and
`smartlink_sd.c` are a machine model for QEMU and are therefore licensed
under the **GNU GPL v2** (see the QEMU license and `COPYING` in the QEMU
fork). The published branch is
[`anton-veretenenko/qemu`](https://github.com/anton-veretenenko/qemu),
branch `sl6801-machine`, based on QEMU `v8.2.2`.

The GUI, the Python runner, the docs and the build scripts are
Apache-2.0 / CC BY 4.0 as described above.

| Component | Used for | License |
|---|---|---|
| QEMU | emulator core / machine model | GPL-2.0 |
| Ghidra | reverse engineering | Apache-2.0 |
| OGhidra / OGhidraMCP fork | Ghidra MCP server | BSD-3-Clause (LLNL) |
| smartlink_flash fork | USB boot-ROM dumper | see upstream repository |
| Electron | desktop shell | MIT; Chromium/third-party notices included |
| Python | backend runtime | PSF-2.0 |
| Pillow | screenshots / PNG | HPND |
| PyInstaller | Python bundle | GPL-2.0 with bootloader exception |
| ARM GNU Toolchain (`arm-none-eabi-gdb`) | GDB patch path | GPL-3.0 with runtime exception |
| appimagetool / AppImage runtime | packaging | MIT / see AppImage project |

The vendor firmware, mask ROM and extracted codec blobs are **not** covered
by these licenses and are not redistributed here.
