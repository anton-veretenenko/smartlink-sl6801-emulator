# Legal and publication scope

## Not affiliated

This is an independent research project. It is not affiliated with,
endorsed by, or supported by Shenzhen Shenju, Smartlink, Jointbees or any
player vendor. Names and trademarks belong to their owners.

## What we publish

- Our emulator, GUI and firmware source code.
- Our documentation, addresses, tables and screenshots of **our** software.
- Forks and patches for open-source tools (Ghidra MCP, smartlink_flash).
- Build scripts and release notes.

## What we do not publish

- The vendor mask ROM (`rom.bin`).
- Stock firmware dumps (`dump.bin`, FIRM).
- `bank_00400000.bin` or any extracted vendor code/data.
- Extracted codec blobs, fonts, images, sounds (`PICS`/`FONT`/`TONE`).
- SD images with commercial music.
- Ghidra project databases containing vendor code/strings.

## AppImage

The public AppImage does **not** embed `rom.bin`, `dump.bin` or
`bank_00400000.bin`. On first run it asks for the two files (file picker or
drag & drop) and stores them in the user's data directory. Personal builds
made with `SL6801_BUNDLE_DUMPS=1` must not be published. See

## User responsibility

Users must obtain firmware/ROM dumps from devices they own, in a way that is
legal in their jurisdiction. The project does not provide them.

## License

Code: Apache-2.0 (`LICENSE`). Documentation and screenshots: CC BY 4.0
(`LICENSE-docs`). Third-party components keep their own licenses; see
`NOTICE.md`.
