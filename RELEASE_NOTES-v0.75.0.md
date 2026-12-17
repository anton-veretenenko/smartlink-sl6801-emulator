## SL6801 Station v0.75.0

Emulator for YP3/SL6801 MP3 players. Bring your own dump: the release
contains no vendor firmware or mask ROM.

### Added

- **SD protocol trace:** `SL6801_SD_TRACE_FILE=<path>` writes the SD trace
  directly to a file; `SL6801_SD_TRACE_DATA=1` adds full 512-byte block hex
  dumps.  Trace lines now include register read values, full CMD words with
  `RINTSTS`/`IDSTS`, `RESP0..3` responses, IDMAC `des0..des3`, and block
  read/write data headers.
- **SD card busy model:** after write data phases the card enters a busy /
  programming window (`SL6801_SD_WRITE_BUSY_MS`, default 5 ms).  `CMD13`
  reports Programming (7) with `READY_FOR_DATA=0` until busy ends, then
  TRAN/READY=1; other commands during busy time out with `RTO`.  `ACD` is
  retained only as an optional legacy latch for stock firmware compatibility.

### Fixed

- SD writes no longer appear complete the moment `DTO` is raised while the
  card is still programming.  The model now matches the SD busy / `CMD13`
  state machine; a write + readback + CRC test passes on FAT32, FAT16 and
  exFAT without relying on optional `ACD`.

### Known issues

- The public release does **not** include the vendor firmware, mask ROM or
  extracted codec blobs. Bring a dump of your own device.
- Bluetooth controller emulation is incomplete.
- AppImage needs FUSE; use `--appimage-extract-and-run` without FUSE.

### Verify

```bash
sha256sum -c SL6801-Station-x86_64.AppImage.sha256
```
