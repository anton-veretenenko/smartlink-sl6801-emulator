#!/usr/bin/env bash
# Build a single-file AppImage with an embedded Chromium UI for SL6801.
#
#   ./emulator/standalone/appimage/build_appimage.sh
#
# Optional environment variables:
#   ELECTRON_VERSION=45.2.3
#   SL6801_CACHE=/path/to/cache        (default: emulator/standalone/.cache)
#   KEEP_APPDIR=1                      keep the staged AppDir for debugging
#   SKIP_BACKEND_BUILD=1               reuse emulator/standalone/dist/sl6801-gui
#
# Result: emulator/standalone/dist/SL6801-Station-x86_64.AppImage
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
STANDALONE="$ROOT/emulator/standalone"
DIST="$STANDALONE/dist"
BACKEND="$DIST/sl6801-gui"
BUILD="$STANDALONE/build/appimage"
APPDIR="$BUILD/AppDir"
CACHE="${SL6801_CACHE:-$STANDALONE/.cache}"
ELECTRON_VERSION="${ELECTRON_VERSION:-45.2.3}"
APPIMAGE="$DIST/SL6801-Station-x86_64.AppImage"
APPDIR_BIN="$APPDIR/usr/lib/smartlink-sl6801"
ELECTRON_SRC="$CACHE/electron-v${ELECTRON_VERSION}-linux-x64"
# Prefer pre-downloaded runtime/tool from the host tools/ directory (mounted
# into Docker as /opt/tools/...).  Fall back to the local cache, then download.
ELECTRON_ZIP="${ELECTRON_ZIP:-$CACHE/electron-v${ELECTRON_VERSION}-linux-x64.zip}"
APPIMAGETOOL="${APPIMAGETOOL:-$CACHE/appimagetool-x86_64.AppImage}"

log() { printf '[appimage] %s\n' "$*"; }
die() { printf '[appimage] error: %s\n' "$*" >&2; exit 1; }

need() { command -v "$1" >/dev/null 2>&1 || die "missing tool: $1"; }
need curl
need unzip
need mksquashfs

mkdir -p "$CACHE" "$BUILD" "$DIST"

# ---------------------------------------------------------------------------
# 1. Python/QEMU backend (PyInstaller onedir)
# ---------------------------------------------------------------------------
if [ ! -x "$BACKEND/sl6801-gui" ]; then
    if [ "${SKIP_BACKEND_BUILD:-0}" = "1" ]; then
        die "backend missing: $BACKEND/sl6801-gui"
    fi
    log "backend missing; running emulator/standalone/build.sh"
    "$STANDALONE/build.sh"
fi
[ -x "$BACKEND/sl6801-gui" ] || die "backend is not executable: $BACKEND/sl6801-gui"

# ---------------------------------------------------------------------------
# 2. Electron runtime (Chromium + Node)
# ---------------------------------------------------------------------------
if [ ! -f "$ELECTRON_SRC/electron" ]; then
    if [ ! -s "$ELECTRON_ZIP" ]; then
        # Never download into a read-only tools mount.
        case "$ELECTRON_ZIP" in
            /opt/tools/*) ELECTRON_ZIP="$CACHE/electron-v${ELECTRON_VERSION}-linux-x64.zip" ;;
        esac
        log "downloading Electron $ELECTRON_VERSION (~100 MB)"
        if ! curl -fL --retry 3 \
            -o "$ELECTRON_ZIP.part" \
            "https://github.com/electron/electron/releases/download/v${ELECTRON_VERSION}/electron-v${ELECTRON_VERSION}-linux-x64.zip"; then
            rm -f "$ELECTRON_ZIP.part"
            die "could not download Electron $ELECTRON_VERSION.
  Get electron-v${ELECTRON_VERSION}-linux-x64.zip from
  https://github.com/electron/electron/releases/tag/v${ELECTRON_VERSION}
  and re-run with ELECTRON_ZIP=/path/to/electron-v${ELECTRON_VERSION}-linux-x64.zip"
        fi
        mv "$ELECTRON_ZIP.part" "$ELECTRON_ZIP"
    fi
    log "unpacking Electron from $ELECTRON_ZIP"
    rm -rf "$ELECTRON_SRC"
    mkdir -p "$ELECTRON_SRC"
    unzip -q "$ELECTRON_ZIP" -d "$ELECTRON_SRC"
fi
[ -x "$ELECTRON_SRC/electron" ] || die "Electron unpack failed: $ELECTRON_SRC/electron"

# ---------------------------------------------------------------------------
# 3. appimagetool
# ---------------------------------------------------------------------------
if [ ! -x "$APPIMAGETOOL" ]; then
    case "$APPIMAGETOOL" in
        /opt/tools/*) APPIMAGETOOL="$CACHE/appimagetool-x86_64.AppImage" ;;
    esac
    log "downloading appimagetool (~10 MB)"
    if ! curl -fL --retry 3 \
        -o "$APPIMAGETOOL.part" \
        "https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage"; then
        rm -f "$APPIMAGETOOL.part"
        die "could not download appimagetool.
  Get appimagetool-x86_64.AppImage from
  https://github.com/AppImage/appimagetool/releases (continuous)
  and re-run with APPIMAGETOOL=/path/to/appimagetool-x86_64.AppImage"
    fi
    mv "$APPIMAGETOOL.part" "$APPIMAGETOOL"
    chmod +x "$APPIMAGETOOL"
fi

# ---------------------------------------------------------------------------
# 4. Icon
# ---------------------------------------------------------------------------
ICON_SRC="$STANDALONE/appimage/smartlink-sl6801.svg"
ICON_PNG="$STANDALONE/appimage/smartlink-sl6801.png"
if [ ! -f "$ICON_PNG" ] || [ "$ICON_SRC" -nt "$ICON_PNG" ]; then
    if command -v inkscape >/dev/null 2>&1; then
        inkscape "$ICON_SRC" --export-type=png --export-width=256 \
            --export-filename="$ICON_PNG" >/dev/null 2>&1
    elif command -v convert >/dev/null 2>&1; then
        convert -background none "$ICON_SRC" -resize 256x256 "$ICON_PNG"
    else
        die "cannot rasterise $ICON_SRC (install inkscape or imagemagick)"
    fi
fi
[ -f "$ICON_PNG" ] || die "icon generation failed"

# ---------------------------------------------------------------------------
# 5. Stage AppDir
# ---------------------------------------------------------------------------
log "staging $APPDIR"
rm -rf "$APPDIR"
mkdir -p \
    "$APPDIR/usr/bin" \
    "$APPDIR/usr/lib/smartlink-sl6801/resources/app" \
    "$APPDIR/usr/lib/smartlink-sl6801/resources/backend" \
    "$APPDIR/usr/share/applications" \
    "$APPDIR/usr/share/icons/hicolor/256x256/apps"

# Electron runtime
cp -a "$ELECTRON_SRC/." "$APPDIR_BIN/"
# Replace Electron's default app with ours.
rm -f "$APPDIR_BIN/resources/default_app.asar" "$APPDIR_BIN/resources/app.asar"

# Our launcher
cp "$STANDALONE/electron/package.json" "$APPDIR_BIN/resources/app/package.json"
cp "$STANDALONE/electron/main.js" "$APPDIR_BIN/resources/app/main.js"
cp "$STANDALONE/electron/preload.js" "$APPDIR_BIN/resources/app/preload.js"
cp "$STANDALONE/electron/splash.html" "$APPDIR_BIN/resources/app/splash.html"

# Python backend + QEMU + images + GDB
log "copying backend"
cp -a "$BACKEND/." "$APPDIR_BIN/resources/backend/"
rm -rf \
    "$APPDIR_BIN/resources/backend/run" \
    "$APPDIR_BIN/resources/backend/_internal/data/gui/run"

# Wrapper on PATH (AppRun execs the real binary)
ln -sf ../lib/smartlink-sl6801/electron "$APPDIR/usr/bin/smartlink-sl6801"

# Desktop entry + icon
install -m 0755 "$STANDALONE/appimage/AppRun" "$APPDIR/AppRun"
install -m 0644 "$STANDALONE/appimage/smartlink-sl6801.desktop" \
    "$APPDIR/smartlink-sl6801.desktop"
install -m 0644 "$STANDALONE/appimage/smartlink-sl6801.desktop" \
    "$APPDIR/usr/share/applications/smartlink-sl6801.desktop"
install -m 0644 "$ICON_PNG" "$APPDIR/smartlink-sl6801.png"
install -m 0644 "$ICON_PNG" \
    "$APPDIR/usr/share/icons/hicolor/256x256/apps/smartlink-sl6801.png"
ln -sfn smartlink-sl6801.png "$APPDIR/.DirIcon"

# Sanity checks: no absolute symlinks, AppRun executable for everyone.
chmod -R a+rX "$APPDIR"
chmod 0755 "$APPDIR/AppRun" "$APPDIR/usr/lib/smartlink-sl6801/electron"

# ---------------------------------------------------------------------------
# 6. Build the AppImage
# ---------------------------------------------------------------------------
rm -f "$APPIMAGE"
log "building AppImage (this takes a while)"
(
    cd "$BUILD"
    # appimagetool itself is an AppImage; extracting is more portable than
    # relying on FUSE being available in the build environment.
    APPIMAGE_EXTRACT_AND_RUN=1 ARCH=x86_64 "$APPIMAGETOOL" \
        --comp zstd --no-appstream "$APPDIR" "$APPIMAGE"
)

[ -f "$APPIMAGE" ] || die "AppImage was not produced"
chmod +x "$APPIMAGE"

if [ "${KEEP_APPDIR:-0}" != "1" ]; then
    rm -rf "$APPDIR"
fi

SIZE="$(du -h "$APPIMAGE" | cut -f1)"
log "done: $APPIMAGE ($SIZE)"
log "run:  $APPIMAGE"
log "no-FUSE fallback: $APPIMAGE --appimage-extract-and-run"
