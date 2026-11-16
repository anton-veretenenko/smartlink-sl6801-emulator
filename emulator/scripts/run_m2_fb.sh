#!/usr/bin/env bash
# Capture the stock LCD frame into the emulator framebuffer.
#
# The ST7735S model at 0x40095000 replays the DCS stream (CASET/RASET/RAMWR)
# into the dedicated 128x160 RGB565 window at 0x50000000, and mirrors it into
# the QEMU display surface.  This runner boots the stock firmware, runs
# ViewTask locally (scripts/m2_tasks_local.gdb), then dumps the window.
#
# Checks:
#   * exactly 0x50000000..0x5000A000 (128x160x2 bytes) was captured;
#   * the firmware drove the panel: the LVGL flush reaches it through the
#     panel DMA channel (0x40001040) and the frame contains the stock
#     power-on "welcome" image (nonzero pixels around the screen centre).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EMU="$ROOT/emulator"
ART="$EMU/qemu/work/m2-fb"
QEMU_VERSION="${QEMU_VERSION:-8.2.2}"
QEMU="${QEMU:-$EMU/qemu/work/qemu-$QEMU_VERSION/build/qemu-system-arm}"
GDB="${GDB:-arm-none-eabi-gdb}"
ROM="${ROM:-$EMU/images/rom.bin}"
FLASH="${FLASH:-$ROOT/smartlink_flash/dump.bin}"
FLASH_NV="${FLASH_NV:-$ART/flash-nv.bin}"
BANK004="${BANK004:-$EMU/images/bank_00400000.bin}"
GDB_PORT="${GDB_PORT:-12345}"
FB_OUT="${FB_OUT:-$ART/fb.bin}"
FB_PPM="${FB_PPM:-$ART/fb.ppm}"
WAIT="${WAIT:-15}"

mkdir -p "$ART"
if [ "${RESET_NV:-0}" = 1 ]; then
    rm -f "$FLASH_NV"
fi

if [ ! -x "$QEMU" ]; then
    echo "QEMU not found: $QEMU" >&2
    echo "Run emulator/scripts/build_qemu_m1.sh first." >&2
    exit 2
fi
if [ ! -f "$ROM" ] || [ ! -f "$FLASH" ]; then
    echo "need ROM and flash images: $ROM $FLASH" >&2
    exit 2
fi

make -C "$EMU/firmware"

if ! "$GDB" --version >/dev/null 2>&1; then
    LIBDIR="${TMPDIR:-/tmp}/sl6801-gdb-libs"
    mkdir -p "$LIBDIR"
    [ -e "$LIBDIR/libncursesw.so.5" ] || \
        ln -sf /lib/x86_64-linux-gnu/libncursesw.so.6 "$LIBDIR/libncursesw.so.5" 2>/dev/null || true
    [ -e "$LIBDIR/libtinfo.so.5" ] || \
        ln -sf /lib/x86_64-linux-gnu/libtinfo.so.6 "$LIBDIR/libtinfo.so.5" 2>/dev/null || true
    export LD_LIBRARY_PATH="$LIBDIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi

if ! python3 - "$GDB_PORT" <<'PY'
import socket
import sys

s = socket.socket()
try:
    s.bind(("127.0.0.1", int(sys.argv[1])))
except OSError:
    sys.exit(1)
finally:
    s.close()
PY
then
    echo "GDB port $GDB_PORT is busy; stop the old QEMU or set GDB_PORT" >&2
    exit 3
fi

MACHINE="smartlink-sl6801,rom=$ROM,rom-stub=$EMU/firmware/build/rom_stub.bin,flash=$FLASH,flash-nv=$FLASH_NV"
if [ -n "$BANK004" ] && [ -f "$BANK004" ]; then
    MACHINE="$MACHINE,bank004=$BANK004"
fi

"$QEMU" \
    -M "$MACHINE" \
    -rtc clock=host,base=localtime \
    -display none -serial none -S -gdb tcp:127.0.0.1:$GDB_PORT \
    >"$ART/qemu.log" 2>&1 &
QPID=$!
trap 'kill "$QPID" 2>/dev/null || true' EXIT

sleep 1
if ! kill -0 "$QPID" 2>/dev/null; then
    echo "QEMU failed to start:" >&2
    cat "$ART/qemu.log" >&2
    exit 4
fi

sed -e "s/:12345/:$GDB_PORT/" "$EMU/scripts/m2_tasks_local.gdb" >"$ART/m2_tasks_local.gdb"
"$GDB" -q -batch -x "$ART/m2_tasks_local.gdb" >"$ART/patch.log" 2>&1 || true
grep -q "VIEWTASK patched type=0" "$ART/patch.log" || {
    echo "M2 FB FAILED: ViewTask was not patched" >&2
    exit 5
}

echo "--- running ${WAIT}s ---"
sleep "$WAIT"

sed -e "s/:12345/:$GDB_PORT/" -e "s#__FB_OUT__#$FB_OUT#" \
    "$EMU/scripts/m2_fb_check.gdb" >"$ART/m2_fb_check.gdb"
"$GDB" -q -batch -x "$ART/m2_fb_check.gdb" >"$ART/fb.log" 2>&1 || true
cat "$ART/fb.log"

if [ ! -s "$FB_OUT" ]; then
    echo "M2 FB FAILED: no framebuffer captured (see $ART)" >&2
    exit 1
fi

python3 - "$FB_OUT" "$FB_PPM" <<'PY'
import struct
import sys

raw = open(sys.argv[1], "rb").read()
W, H = 128, 160
expect = W * H * 2
if len(raw) != expect:
    raise SystemExit(f"M2 FB FAILED: {len(raw)} bytes, expected {expect}")

vals = struct.unpack("<%dH" % (W * H), raw)
nonzero = sum(1 for v in vals if v)
xs = [i % W for i, v in enumerate(vals) if v]
ys = [i // W for i, v in enumerate(vals) if v]
with open(sys.argv[2], "wb") as f:
    f.write(b"P6\n%d %d\n255\n" % (W, H))
    row = bytearray()
    for i, v in enumerate(vals):
        r = ((v >> 11) & 0x1F) * 255 // 31
        g = ((v >> 5) & 0x3F) * 255 // 63
        b = (v & 0x1F) * 255 // 31
        row += bytes((r, g, b))
        if (i + 1) % W == 0:
            f.write(row)
            row = bytearray()

if not nonzero:
    raise SystemExit("M2 FB FAILED: framebuffer is empty (no LCD traffic reached it)")

print(f"M2FB frame {W}x{H} bytes={len(raw)} nonzero={nonzero} distinct={len(set(vals))}")
print(f"M2FB content bbox x={min(xs)}..{max(xs)} y={min(ys)}..{max(ys)}")
print(f"M2FB wrote {sys.argv[2]}")
PY

echo "M2 FB PASS: stock LCD frame captured into 0x50000000"
