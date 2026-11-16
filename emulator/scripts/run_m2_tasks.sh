#!/usr/bin/env bash
# Run ViewTask as a local CPU0 task and verify end-to-end delivery.
#
# This is the "M2 tasks local" experiment: the stock firmware creates
# ViewTask as a context-2 remote task, but the emulator has no usable
# context-2 bank yet.  m2_tasks_local.gdb turns the task into a regular
# CPU0 RTOS task and keeps a context-2 mailbox handle for it, so the stock
# relay trans_send_to_view can still queue UI messages.
#
# Checks:
#   * slot 1 of the task table has type 0 (local), a real CPU0 context,
#     entry 0x00CFB111 and a mailbox handle in TCB[+8];
#   * ViewTask is in the registered/fed masks;
#   * ViewTask's UI state machine is in state 2;
#   * a real message was delivered to the state-machine dispatch.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EMU="$ROOT/emulator"
ART="$EMU/qemu/work/m2-tasks"
QEMU_VERSION="${QEMU_VERSION:-8.2.2}"
QEMU="${QEMU:-$EMU/qemu/work/qemu-$QEMU_VERSION/build/qemu-system-arm}"
GDB="${GDB:-arm-none-eabi-gdb}"
ROM="${ROM:-$EMU/images/rom.bin}"
FLASH="${FLASH:-$ROOT/smartlink_flash/dump.bin}"
FLASH_NV="${FLASH_NV:-$ART/flash-nv.bin}"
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

# 1. Patch the remote-task create path and let the guest run.
sed -e "s/:12345/:$GDB_PORT/" "$EMU/scripts/m2_tasks_local.gdb" >"$ART/m2_tasks_local.gdb"
"$GDB" -q -batch -x "$ART/m2_tasks_local.gdb" >"$ART/patch.log" 2>&1 || true
cat "$ART/patch.log"
if ! grep -q "VIEWTASK patched type=0" "$ART/patch.log"; then
    echo "M2 TASKS FAILED: ViewTask descriptor was not patched" >&2
    exit 5
fi

# 2. Prove that a stock message reaches ViewTask's dispatcher.
sed -e "s/:12345/:$GDB_PORT/" "$EMU/scripts/m2_view_probe.gdb" >"$ART/m2_view_probe.gdb"
timeout 25 "$GDB" -q -batch -x "$ART/m2_view_probe.gdb" >"$ART/view.log" 2>&1 || true
cat "$ART/view.log"

# 3. Let the guest settle, then read the task table and UI state.
sleep 3
sed -e "s/:12345/:$GDB_PORT/" "$EMU/scripts/m2_tasks_check.gdb" >"$ART/m2_tasks_check.gdb"
"$GDB" -q -batch -x "$ART/m2_tasks_check.gdb" >"$ART/check.log" 2>&1 || true
cat "$ART/check.log"

echo "--- QEMU console (ROM printf) ---"
grep -v '^sl6801-mmio' "$ART/qemu.log" | tail -40 || true

ok=1
grep -q "M2VIEW MESSAGE" "$ART/view.log" || { echo "MISSING: no ViewTask message" >&2; ok=0; }
grep -q "M2TASK SLOT1 type=0 .*handle=" "$ART/check.log" || { echo "MISSING: ViewTask is not a local task with a handle" >&2; ok=0; }
grep -q "M2TASK ALIVE reg=00000003 fed=00000003" "$ART/check.log" || { echo "MISSING: ViewTask alive/fed bits" >&2; ok=0; }
grep -q "M2TASK STATE ui=2" "$ART/check.log" || { echo "MISSING: ViewTask UI state 2" >&2; ok=0; }
if grep -q "_trans_send_to_view cpu id is 0" "$ART/qemu.log"; then
    echo "UNEXPECTED: trans_send_to_view rejected CPU0" >&2
    ok=0
fi

if [ "$ok" -ne 1 ]; then
    echo "M2 TASKS FAILED (see $ART)" >&2
    exit 1
fi
echo "M2 TASKS PASS: ViewTask runs locally on CPU0 and receives stock view messages"