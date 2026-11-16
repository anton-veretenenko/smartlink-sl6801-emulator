#!/usr/bin/env bash
# M2 bring-up: real mask ROM -> bootloader -> FIRM -> main_init.
#
# The CPU still uses the small synthetic reset stub (it copies the bootloader
# into SRAM), but low ROM calls are served by emulator/images/rom.bin instead
# of the M1 HLE stubs.  The bootloader builds its own FIRM boot context from
# the flash partition table via the ROM flash-read API; no GDB patching is
# needed.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EMU="$ROOT/emulator"
ART="$EMU/qemu/work/m2"
QEMU_VERSION="${QEMU_VERSION:-8.2.2}"
QEMU="${QEMU:-$EMU/qemu/work/qemu-$QEMU_VERSION/build/qemu-system-arm}"
GDB="${GDB:-arm-none-eabi-gdb}"
ROM="${ROM:-$EMU/images/rom.bin}"
FLASH="${FLASH:-$ROOT/smartlink_flash/dump.bin}"
# Mutable NOR/NV image (PSMP settings).  The first run seeds it from FLASH;
# later runs keep the programmed values.  Set RESET_NV=1 for a clean image.
FLASH_NV="${FLASH_NV:-$ART/flash-nv.bin}"
# Optional second code bank (context 2).  The dump currently in the repo is
# all 0x00/0xFF (taken before the stock firmware populated the bank), so the
# machine will warn and ignore it; a valid re-dump plugs in automatically.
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
sed -e "s/:12345/:$GDB_PORT/" "$EMU/scripts/m2_boot.gdb" >"$ART/m2_boot.gdb"
"$GDB" -q -batch -x "$ART/m2_boot.gdb" >"$ART/gdb.log" 2>&1 || true
cat "$ART/gdb.log"
# Let the detached guest continue through RTOS/peripheral init.
sleep 2
echo "--- QEMU console (ROM printf) ---"
cat "$ART/qemu.log" || true

ok=1
if ! grep -q "M2 RESET pc=0x10000400" "$ART/gdb.log"; then
    echo "MISSING/incorrect M2 RESET (expected pc=0x10000400)" >&2
    ok=0
fi
for milestone in "M2 CTX" "M2 BOOTLOADER" "M2 FIRM" "M2 MAIN" "M2 HEAP"; do
    if ! grep -q "$milestone" "$ART/gdb.log"; then
        echo "MISSING milestone: $milestone" >&2
        ok=0
    fi
done
if ! grep -q "init channel 1 ok." "$ART/qemu.log"; then
    echo "MISSING RTOS milestone: init channel 1 ok." >&2
    ok=0
fi
if ! grep -q "master_mbox" "$ART/qemu.log"; then
    echo "MISSING mailbox milestone: master_mbox" >&2
    ok=0
fi

if [ "$ok" -ne 1 ]; then
    echo "M2 FAILED (see $ART/gdb.log and $ART/qemu.log)" >&2
    exit 1
fi
echo "M2 PASS: real ROM -> bootloader -> FIRM -> main_init -> heap -> RTOS -> mailbox"
