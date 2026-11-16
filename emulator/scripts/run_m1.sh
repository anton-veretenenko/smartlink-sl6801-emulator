#!/usr/bin/env bash
# M1 acceptance run: bootloader -> FIRM reset -> main_init (M1 fallback path).
#
# Requires:
#   - QEMU built with emulator/scripts/build_qemu_m1.sh
#   - an ARM-capable GDB (arm-none-eabi-gdb, or GDB=...)
#   - the stock dump at smartlink_flash/dump.bin
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EMU="$ROOT/emulator"
ART="$EMU/qemu/work/m1"
QEMU_VERSION="${QEMU_VERSION:-8.2.2}"
QEMU="${QEMU:-$EMU/qemu/work/qemu-$QEMU_VERSION/build/qemu-system-arm}"
GDB="${GDB:-arm-none-eabi-gdb}"
DUMP="${DUMP:-$ROOT/smartlink_flash/dump.bin}"
GDB_PORT="${GDB_PORT:-12345}"

mkdir -p "$ART"

if [ ! -x "$QEMU" ]; then
    echo "QEMU not found: $QEMU" >&2
    echo "Run emulator/scripts/build_qemu_m1.sh first." >&2
    exit 2
fi
if [ ! -f "$DUMP" ]; then
    echo "dump not found: $DUMP" >&2
    exit 2
fi

make -C "$EMU/firmware"

python3 "$EMU/tools/patch_rom_calls.py" "$DUMP" \
    "$ART/dump_patched.bin" \
    --trampolines "$ART/trampolines.bin" \
    --map "$ART/rom_calls.json"

# Some prebuilt arm-none-eabi-gdb binaries need libncursesw.so.5 while modern
# distros ship .so.6.  Create a local compatibility symlink dir if needed.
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

"$QEMU" \
    -M "smartlink-sl6801,rom-stub=$EMU/firmware/build/rom_stub.bin,flash=$ART/dump_patched.bin,trampolines=$ART/trampolines.bin" \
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
sed "s/:12345/:$GDB_PORT/" "$EMU/scripts/m1_boot.gdb" >"$ART/m1_boot.gdb"
"$GDB" -q -batch -x "$ART/m1_boot.gdb" >"$ART/gdb.log" 2>&1 || true
cat "$ART/gdb.log"

ok=1
for milestone in bootloader firm-reset main-init; do
    if ! grep -q "MILESTONE $milestone" "$ART/gdb.log"; then
        echo "MISSING milestone: $milestone" >&2
        ok=0
    fi
done

if [ "$ok" -ne 1 ]; then
    echo "M1 FAILED (see $ART/gdb.log and $ART/qemu.log)" >&2
    exit 1
fi
echo "M1 PASS: bootloader -> FIRM reset -> main_init"
