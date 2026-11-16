#!/usr/bin/env bash
# M2 UI bring-up experiment.
#
# Runs the stock firmware past LCD init and mailbox setup, then applies the
# minimal single-core workaround: mailbox buffers are pre-set and the software
# task monitor is skipped so it does not declare ViewTask dead.  This is not
# the final AMP/context-2 model; it is a probe for how far context 0 can go.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EMU="$ROOT/emulator"
ART="$EMU/qemu/work/m2-ui"
QEMU_VERSION="${QEMU_VERSION:-8.2.2}"
QEMU="${QEMU:-$EMU/qemu/work/qemu-$QEMU_VERSION/build/qemu-system-arm}"
GDB="${GDB:-arm-none-eabi-gdb}"
ROM="${ROM:-$EMU/images/rom.bin}"
FLASH="${FLASH:-$ROOT/smartlink_flash/dump.bin}"
# Mutable NOR/NV image (PSMP settings).  The first run seeds it from FLASH;
# later runs keep the programmed values.  Set RESET_NV=1 for a clean image.
FLASH_NV="${FLASH_NV:-$ART/flash-nv.bin}"
# Optional second code bank (context 2).  See run_m2.sh.
BANK004="${BANK004:-$EMU/images/bank_00400000.bin}"
GDB_PORT="${GDB_PORT:-12345}"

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
    -display none -serial none -gdb tcp:127.0.0.1:$GDB_PORT \
    >"$ART/qemu.log" 2>&1 &
QPID=$!
trap 'kill "$QPID" 2>/dev/null || true' EXIT

# Let the guest reach the mailbox/task-monitor stage before patching.
sleep 3
if ! kill -0 "$QPID" 2>/dev/null; then
    echo "QEMU failed to start:" >&2
    cat "$ART/qemu.log" >&2
    exit 4
fi
sed -e "s/:12345/:$GDB_PORT/" "$EMU/scripts/m2_ui_bringup.gdb" >"$ART/m2_ui_bringup.gdb"
"$GDB" -q -batch -x "$ART/m2_ui_bringup.gdb" >"$ART/gdb.log" 2>&1 || true
cat "$ART/gdb.log"
# Let the detached guest continue through USB/media/page init.
sleep 6
echo "--- QEMU console (ROM printf) ---"
cat "$ART/qemu.log" || true

echo "M2 UI bring-up log: $ART/gdb.log"
echo "QEMU console:        $ART/qemu.log"
exit 0
