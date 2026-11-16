#!/usr/bin/env bash
# Runs *inside* the Docker build container.
#
# The host helper (emulator/standalone/docker/build.sh) makes a throw-away copy of
# the repository under /work/src and mounts its output directory at
# /work/out.  Nothing is written back into the checked-out tree.
#
# Steps:
#   1. emulator/scripts/build_qemu_m1.sh        (in-tree QEMU, 8.2.2)
#   2. emulator/scripts/build_qemu_portable.sh  (QEMU + bundled glib/gio/...)
#   3. PYI_VENV=/tmp/pyi-venv emulator/standalone/build.sh
#   4. emulator/standalone/appimage/build_appimage.sh    (Electron + AppImage)
#   5. collect AppImage, onedir tarball, manifest, checksums
set -euo pipefail

SRC="${SRC:-/work/src}"
OUT="${OUT:-/work/out}"
PYI_VENV="${PYI_VENV:-/tmp/pyi-venv}"
export PYI_VENV
export PATH="$HOME/.local/bin:/usr/local/bin:$PATH"
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1700000000}"
export APPIMAGE_EXTRACT_AND_RUN=1
export ELECTRON_VERSION="${ELECTRON_VERSION:-45.2.3}"
export QEMU_VERSION="${QEMU_VERSION:-8.2.2}"
# Pre-downloaded runtimes/tools are mounted read-only from the host tools/
# directory by emulator/standalone/docker/build.sh.  Nothing is downloaded
# inside the image.
export ELECTRON_ZIP="/opt/tools/electron-runtime/electron-v${ELECTRON_VERSION}-linux-x64.zip"
export APPIMAGETOOL="/opt/tools/appimagetool/appimagetool-x86_64.AppImage"
export QEMU_TARBALL="/opt/tools/qemu/qemu-${QEMU_VERSION}.tar.xz"
# Always rebuild QEMU from the mounted source tarball with fresh patches.
export FRESH_QEMU=1

log() { printf '\n[build] === %s ===\n' "$*"; }

[ -d "$SRC/emulator/standalone" ] || { echo "missing source tree at $SRC" >&2; exit 1; }
if [ ! -d "$SRC/tools/arm-toolchain" ]; then
    echo "[build] note: tools/arm-toolchain absent; GDB is optional (INCLUDE_GDB=0)" >&2
fi
mkdir -p "$OUT" "$HOME" /tmp/opencode/lib

# Pre-create the PyInstaller venv with pinned versions.  emulator/standalone/build.sh
# only installs "pyinstaller pillow" when "$VENV/bin/pyinstaller" is absent,
# so this makes the Python half of the bundle reproducible without editing
# emulator/standalone/build.sh.
if [ ! -x "$PYI_VENV/bin/pyinstaller" ]; then
    log "creating pinned PyInstaller venv at $PYI_VENV"
    python3 -m venv "$PYI_VENV"
    "$PYI_VENV/bin/pip" install -q --upgrade "pip==24.0"
    "$PYI_VENV/bin/pip" install -q -r /opt/sl6801-compat/pyi-requirements.txt
fi

# ARM GNU toolchain GDB was linked against the ncurses 5 sonames.  On a
# ncurses 6 system the ABI is compatible; emulator/standalone/build.sh copies the
# compatibility files from /tmp/opencode/lib.
for lib in ncursesw tinfo; do
    so6="/lib/x86_64-linux-gnu/lib${lib}.so.6"
    [ -e "$so6" ] && ln -sf "$so6" "/tmp/opencode/lib/lib${lib}.so.5"
done

cd "$SRC"

log "toolchain"
{
    . /etc/os-release
    echo "base image     : $PRETTY_NAME"
    echo "python         : $(python3 --version 2>&1)"
    python3 -c 'import platform; print("glibc         :", platform.libc_ver()[1])'
    printf 'gcc            : '; cc --version | head -1
    printf 'meson          : '; meson --version
    printf 'ninja          : '; ninja --version
    printf 'ninja jobs     : '; nproc
} | tee "$OUT/toolchain.txt"

log "QEMU (in-tree) via emulator/scripts/build_qemu_m1.sh"
QEMU_VERSION="${QEMU_VERSION:-8.2.2}" emulator/scripts/build_qemu_m1.sh

log "QEMU (portable) via emulator/scripts/build_qemu_portable.sh"
# The portable build is what emulator/standalone/build.sh prefers: it bundles
# glib/gio/gobject/etc. so the artifact runs in a bare container without
# libglib2.0-0 or the rest of QEMU's optional dependencies.
QEMU_VERSION="${QEMU_VERSION:-8.2.2}" \
JOBS="${JOBS:-$(nproc)}" \
PORTABLE_DIR="$SRC/emulator/qemu/portable" \
    emulator/scripts/build_qemu_portable.sh

log "PyInstaller onedir via emulator/standalone/build.sh"
PYI_VENV="$PYI_VENV" emulator/standalone/build.sh

log "AppImage via emulator/standalone/appimage/build_appimage.sh"
emulator/standalone/appimage/build_appimage.sh

BUNDLE="$SRC/emulator/standalone/dist/sl6801-gui"
APPIMAGE="$SRC/emulator/standalone/dist/SL6801-Station-x86_64.AppImage"
[ -x "$SRC/emulator/standalone/dist/sl6801-gui/sl6801-gui" ] || { echo "backend missing" >&2; exit 1; }
[ -f "$APPIMAGE" ] || { echo "AppImage missing" >&2; exit 1; }

log "manifest"
QEMU_REAL="$BUNDLE/bin/qemu-portable/bin/qemu-system-arm"
{
    echo "artifact       : sl6801-gui (PyInstaller onedir) + SL6801-Station-x86_64.AppImage"
    echo "electron       : $ELECTRON_VERSION"
    echo "qemu           : ${QEMU_VERSION:-8.2.2}"
    echo "source date    : $SOURCE_DATE_EPOCH"
    echo
    echo "== sizes =="
    du -sh "$BUNDLE" "$APPIMAGE" 2>/dev/null || true
    du -sb "$BUNDLE" "$APPIMAGE" 2>/dev/null || true
    echo
    echo "== qemu-system-arm dynamic dependencies =="
    LD_LIBRARY_PATH="$BUNDLE/bin/qemu-portable/lib" ldd "$QEMU_REAL" 2>&1 || true
    echo
    echo "ALSA: $(LD_LIBRARY_PATH="$BUNDLE/bin/qemu-portable/lib" ldd "$QEMU_REAL" 2>/dev/null | grep -c libasound || true) libasound entries"
    echo "bundled qemu libs: $(find "$BUNDLE/bin/qemu-portable/lib" -maxdepth 1 -type f -o -type l 2>/dev/null | wc -l)"
    echo
    echo "== launcher dynamic dependencies =="
    ldd "$BUNDLE/sl6801-gui" 2>&1 || true
    echo
    echo "== maximum required glibc symbol version =="
    for bin in "$BUNDLE/sl6801-gui" "$QEMU_REAL"; do
        printf '%s: ' "$(basename "$(dirname "$bin")")/$(basename "$bin")"
        objdump -T "$bin" 2>/dev/null \
            | grep -o 'GLIBC_[0-9][0-9.]*' | sort -Vu | tail -1 || echo unknown
    done
    echo
    echo "== appimagetool =="
    sha256sum "$APPIMAGETOOL" 2>/dev/null || true
    echo
    echo "== python packages =="
    "$PYI_VENV/bin/pip" freeze 2>/dev/null || true
} | tee "$OUT/manifest.txt"

log "collecting artifacts"
rm -f "$OUT/SL6801-Station-x86_64.AppImage" "$OUT/sl6801-gui-onedir.tar.gz"
cp "$APPIMAGE" "$OUT/SL6801-Station-x86_64.AppImage"
tar -C "$SRC/emulator/standalone/dist" -czf "$OUT/sl6801-gui-onedir.tar.gz" sl6801-gui
(
    cd "$OUT"
    sha256sum SL6801-Station-x86_64.AppImage sl6801-gui-onedir.tar.gz > SHA256SUMS
    ls -l SL6801-Station-x86_64.AppImage sl6801-gui-onedir.tar.gz
)

log "done"
