#!/usr/bin/env bash
# Build the standalone GUI bundle with PyInstaller.
#
#   ./emulator/standalone/build.sh
#
# Output: emulator/standalone/dist/sl6801-gui/sl6801-gui
# The bundle contains QEMU, mask ROM / flash images, the firmware patch script
# and the web UI assets.  GDB is only copied with INCLUDE_GDB=1 for the legacy
# SL6801_GDB_PATCH=1 fallback; QEMU patches ViewTask itself by default.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="$ROOT/emulator/standalone"
DIST="$OUT/dist/sl6801-gui"
VENV="${PYI_VENV:-/tmp/opencode/pyi-venv}"
QEMU="$ROOT/emulator/qemu/work/qemu-8.2.2/build/qemu-system-arm"
GDB="$ROOT/tools/arm-toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-arm-none-eabi/bin/arm-none-eabi-gdb"
LIBDIR="/tmp/opencode/lib"

# Always ensure QEMU is built from source with the current SL6801 patch.
# FRESH_QEMU=0 lets the script reuse an already-patched tree (Docker builds
# it first); on the host this re-extracts automatically when the patch or a
# smartlink_*.c file changed, so a new patch can never be skipped.
FRESH_QEMU=0 "$ROOT/emulator/scripts/build_qemu_m1.sh"

# The synthetic ROM stub is a build product, not a committed file.
if [ ! -s "$ROOT/emulator/firmware/build/rom_stub.bin" ]; then
    echo "[standalone] building rom_stub.bin"
    if ! make -C "$ROOT/emulator/firmware"; then
        echo "[standalone] failed to build rom_stub.bin; install arm-none-eabi-gcc" >&2
        echo "             (or pass TOOLCHAIN=/path/to/arm-none-eabi)" >&2
        exit 1
    fi
fi

if [ ! -x "$VENV/bin/pyinstaller" ]; then
    echo "[standalone] creating venv $VENV"
    python3 -m venv "$VENV"
    "$VENV/bin/pip" install -q --upgrade pip
    "$VENV/bin/pip" install -q pyinstaller pillow
fi

if [ ! -x "$QEMU" ] && [ ! -x "$ROOT/emulator/qemu/portable/bin/qemu-system-arm" ]; then
    echo "[standalone] QEMU is missing; build it first: emulator/scripts/build_qemu_m1.sh" >&2
    exit 1
fi

cd "$ROOT"
rm -rf "$OUT/build" "$OUT/dist"

PYI_ARGS=(
    --noconfirm --clean --onedir --name sl6801-gui
    --paths "$ROOT/emulator/gui"
    --distpath "$OUT/dist"
    --workpath "$OUT/build"
    --specpath "$OUT"
)

BUNDLE_DUMPS="${SL6801_BUNDLE_DUMPS:-0}"
DATA_ARGS=(
    --add-data "$ROOT/emulator/gui/static:data/gui/static"
    --add-data "$ROOT/emulator/gui/version.txt:data/gui"
    --add-data "$ROOT/emulator/scripts/m2_tasks_local.gdb:data/emulator/scripts"
    --add-data "$ROOT/emulator/tools/inspect_dump.py:data/emulator/tools"
    --add-data "$ROOT/emulator/firmware/build/rom_stub.bin:data/firmware"
)
if [ "$BUNDLE_DUMPS" = "1" ]; then
    for f in "$ROOT/emulator/images/rom.bin" "$ROOT/smartlink_flash/dump.bin"; do
        [ -s "$f" ] || { echo "[standalone] SL6801_BUNDLE_DUMPS=1 but $f is missing" >&2; exit 1; }
    done
    DATA_ARGS+=(
        --add-data "$ROOT/emulator/images/rom.bin:data/images"
        --add-data "$ROOT/smartlink_flash/dump.bin:data/flash"
    )
fi

for mod in charging battery rtc headphones backlight volume audio usb_host; do
    PYI_ARGS+=(--hidden-import "hw.$mod")
done

"$VENV/bin/pyinstaller" "${PYI_ARGS[@]}" "${DATA_ARGS[@]}" "$OUT/entry.py"

# PyInstaller 6 keeps --add-data assets under _internal/; the entry point
# knows both layouts, but QEMU/GDB and run/ stay next to the executable.
DATA_DIR="$DIST/_internal/data"
[ -d "$DATA_DIR" ] || DATA_DIR="$DIST/data"
mkdir -p "$DIST/bin" "$DIST/run" "$DATA_DIR/gui/run"

# Prefer the portable QEMU build (bundles glib/gio/gobject and keeps the
# system dependency list small), but only when it actually matches the
# current machine ABI (e.g. runner passes viewtask-local=on).  Fall back to
# the in-tree build otherwise.
PORTABLE="$ROOT/emulator/qemu/portable"
PORTABLE_OK=0
if [ -x "$PORTABLE/bin/qemu-system-arm" ] && [ -d "$PORTABLE/lib" ]; then
    if LD_LIBRARY_PATH="$PORTABLE/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
        "$PORTABLE/bin/qemu-system-arm" -M smartlink-sl6801,help 2>/dev/null \
        | grep -q 'viewtask-local='; then
        if grep -aq 'shift and freq are mutually exclusive' \
                "$PORTABLE/bin/qemu-system-arm"; then
            PORTABLE_OK=1
        else
            echo "[standalone] portable QEMU is stale (no -icount freq); using in-tree build" >&2
        fi
    else
        echo "[standalone] portable QEMU is stale (no viewtask-local); using in-tree build" >&2
    fi
fi

if [ "$PORTABLE_OK" = "1" ]; then
    echo "[standalone] using portable QEMU from $PORTABLE"
    rm -rf "$DIST/bin/qemu-portable"
    mkdir -p "$DIST/bin/qemu-portable"
    cp -a "$PORTABLE/bin" "$PORTABLE/lib" "$DIST/bin/qemu-portable/"
    if [ -d "$PORTABLE/share" ]; then
        cp -a "$PORTABLE/share" "$DIST/bin/qemu-portable/"
    fi
    cat > "$DIST/bin/qemu-system-arm" <<'LAUNCHER'
#!/bin/sh
# Wrapper: keep bundled libs first, use the bundled QEMU data directory.
HERE="$(cd "$(dirname "$0")" && pwd)"
export LD_LIBRARY_PATH="$HERE/qemu-portable/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
if [ -d "$HERE/qemu-portable/share/qemu" ]; then
    exec "$HERE/qemu-portable/bin/qemu-system-arm" \
        -L "$HERE/qemu-portable/share/qemu" "$@"
fi
exec "$HERE/qemu-portable/bin/qemu-system-arm" "$@"
LAUNCHER
else
    echo "[standalone] using in-tree QEMU: $QEMU" >&2
    cp "$QEMU" "$DIST/bin/qemu-system-arm"
fi
chmod +x "$DIST/bin/qemu-system-arm"

if [ "$BUNDLE_DUMPS" = "1" ] && [ -s "$ROOT/emulator/images/bank_00400000.bin" ]; then
    cp "$ROOT/emulator/images/bank_00400000.bin" "$DATA_DIR/images/bank_00400000.bin"
fi

# GDB is no longer required: QEMU applies the ViewTask patch itself
# (viewtask-local=on).  Keep the legacy path behind an explicit opt-in.
if [ "${INCLUDE_GDB:-0}" = "1" ]; then
    if [ -x "$GDB" ]; then
        mkdir -p "$DIST/bin/gdb/lib"
        cp "$GDB" "$DIST/bin/gdb/arm-none-eabi-gdb"
        for lib in libncursesw.so.5 libtinfo.so.5; do
            if [ -f "$LIBDIR/$lib" ]; then
                cp "$LIBDIR/$lib" "$DIST/bin/gdb/lib/"
            fi
        done
        chmod +x "$DIST/bin/gdb/arm-none-eabi-gdb"
    else
        echo "[standalone] warning: INCLUDE_GDB=1 but arm-none-eabi-gdb not found" >&2
    fi
else
    echo "[standalone] GDB omitted (QEMU-side ViewTask patch)"
fi

echo
echo "[standalone] built: $DIST/sl6801-gui"
du -sh "$DIST" 2>/dev/null || true
