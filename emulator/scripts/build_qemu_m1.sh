#!/usr/bin/env bash
# Build the M1 QEMU machine **from source** with the SL6801 patches applied.
# Everything is placed under emulator/qemu/work/.
#
# The source tarball is taken from (in order):
#   * $QEMU_TARBALL (if set)
#   * tools/qemu/qemu-<version>.tar.xz
#   * /opt/tools/qemu/qemu-<version>.tar.xz   (Docker mount)
#   * downloaded from download.qemu.org (last resort)
#
# The source tree is re-extracted and re-patched whenever the patch or any
# smartlink_*.c changed, so a new patch can never be skipped.  Set
# FRESH_QEMU=1 to force a clean rebuild regardless.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EMU="$ROOT/emulator"
QEMU_VERSION="${QEMU_VERSION:-8.2.2}"
WORK="${WORK:-$EMU/qemu/work}"
SRC="$WORK/qemu-$QEMU_VERSION"
TARBALL="$WORK/qemu-$QEMU_VERSION.tar.xz"
PATCH="$EMU/qemu/0001-smartlink-sl6801.patch"
STAMP="$WORK/.qemu-$QEMU_VERSION.patch.sha256"

mkdir -p "$WORK"

if ! command -v meson >/dev/null 2>&1 || ! command -v ninja >/dev/null 2>&1; then
    echo "Installing meson/ninja into ~/.local (user-level)..."
    python3 -m pip install --user --break-system-packages meson ninja
fi
export PATH="$HOME/.local/bin:/usr/local/bin:$PATH"

# --------------------------------------------------------------------------
# Fresh source tree whenever the patch inputs change (or FRESH_QEMU=1).
# --------------------------------------------------------------------------
WANT_STAMP="$(
    { cat "$PATCH"; cat "$EMU"/qemu/smartlink_*.c; } 2>/dev/null | sha256sum | cut -d' ' -f1
)"
if [ "${FRESH_QEMU:-0}" = "1" ] || [ ! -d "$SRC" ] || \
   [ "$(cat "$STAMP" 2>/dev/null || true)" != "$WANT_STAMP" ]; then
    rm -rf "$SRC"

    if [ -n "${QEMU_GIT:-}" ]; then
        # Build straight from a git branch that already carries the machine
        # (e.g. our fork: QEMU_GIT=https://github.com/anton-veretenenko/qemu
        # QEMU_REF=sl6801-machine).  No patch is applied in this mode.
        REF="${QEMU_REF:-sl6801-machine}"
        echo "Cloning QEMU $REF from $QEMU_GIT..."
        if ! git clone --depth 1 --recurse-submodules --shallow-submodules \
                --branch "$REF" "$QEMU_GIT" "$SRC"; then
            rm -rf "$SRC"
            echo "ERROR: could not clone $QEMU_GIT ($REF)." >&2
            exit 1
        fi
    else
    # Resolve the tarball without hitting the network when tools/ has it.
    if [ -n "${QEMU_TARBALL:-}" ] && [ -f "$QEMU_TARBALL" ]; then
        echo "Using QEMU $QEMU_VERSION source from $QEMU_TARBALL"
        cp -a "$QEMU_TARBALL" "$TARBALL"
    elif [ -f "$ROOT/tools/qemu/qemu-$QEMU_VERSION.tar.xz" ]; then
        echo "Using QEMU $QEMU_VERSION source from tools/qemu/"
        cp -a "$ROOT/tools/qemu/qemu-$QEMU_VERSION.tar.xz" "$TARBALL"
    elif [ -f "/opt/tools/qemu/qemu-$QEMU_VERSION.tar.xz" ]; then
        echo "Using QEMU $QEMU_VERSION source from /opt/tools/qemu/"
        cp -a "/opt/tools/qemu/qemu-$QEMU_VERSION.tar.xz" "$TARBALL"
    elif [ ! -f "$TARBALL" ]; then
        echo "Downloading QEMU $QEMU_VERSION (~124 MB)..."
        if ! curl -L --fail --retry 3 -o "$TARBALL" \
            "https://download.qemu.org/qemu-$QEMU_VERSION.tar.xz"; then
            rm -f "$TARBALL"
            cat >&2 <<MSG
ERROR: could not download QEMU $QEMU_VERSION.
  Get it from https://download.qemu.org/qemu-$QEMU_VERSION.tar.xz and either
    - put it at tools/qemu/qemu-$QEMU_VERSION.tar.xz, or
    - re-run with QEMU_TARBALL=/path/to/qemu-$QEMU_VERSION.tar.xz
MSG
            exit 1
        fi
    fi

    echo "Extracting QEMU $QEMU_VERSION..."
    tar -xf "$TARBALL" -C "$WORK"
    echo "Applying SL6801 patch..."
    ( cd "$SRC" && patch -p1 < "$PATCH" )
    fi
    printf '%s\n' "$WANT_STAMP" > "$STAMP"
fi

# Keep the build tree in sync with the in-repo machine model.  The patch is
# only applied on a fresh extraction, so without this an edit to
# emulator/qemu/smartlink_sl6801.c would silently not be compiled.
# Any extra smartlink_*.c device (audio, SD, ...) is copied and appended to
# hw/arm/meson.build once.
for src in "$EMU"/qemu/smartlink_*.c; do
    name="$(basename "$src")"
    cp "$src" "$SRC/hw/arm/$name"
    if ! grep -q "'$name'" "$SRC/hw/arm/meson.build"; then
        printf "arm_ss.add(when: 'CONFIG_SMARTLINK_SL6801', if_true: files('%s'))\n" \
            "$name" >> "$SRC/hw/arm/meson.build"
    fi
done

# Non-interactive build only; the Qt/GTK frontends and host audio backends
# are not used by the headless standalone bundle.
CONFIGURE_OPTS=(
    --target-list=arm-softmmu
    --disable-gtk --disable-sdl --disable-vnc --disable-spice
    --disable-opengl --disable-curses --disable-docs --disable-tools
    --disable-guest-agent --disable-capstone --disable-pixman
    --disable-slirp --disable-libusb --disable-usb-redir --disable-werror
    # The SL6801 audio device is a chardev/PCM stream; QEMU's host audio
    # backends are not used.  This drops the libasound dependency.
    --disable-alsa --disable-pa --disable-jack --disable-oss
    --disable-pipewire --disable-sndio --disable-coreaudio --disable-dsound
)
# libfdt: QEMU 8.2 requires fdt for arm-softmmu and its dtc subproject is a
# git wrap (network fetch).  A dev package is often absent, so fall back to
# the libfdt sources bundled in roms/u-boot and expose that static library
# through CFLAGS/LDFLAGS.  --enable-fdt=disabled is not accepted for
# arm-softmmu, hence "system" with our prefix.
FDT_PREFIX="$WORK/libfdt"
if pkg-config --exists fdt 2>/dev/null || [ -f /usr/include/libfdt.h ]; then
    CONFIGURE_OPTS+=(--enable-fdt=system)
else
    LIBFDT_SRC="$SRC/roms/u-boot/scripts/dtc/libfdt"
    if [ ! -f "$LIBFDT_SRC/fdt.c" ]; then
        cat >&2 <<MSG
ERROR: libfdt sources are missing ($LIBFDT_SRC).
  Install the system package (libfdt-dev / libfdt-devel) or use a source tree
  with submodules (the official tarball, or QEMU_GIT with
  --recurse-submodules).
MSG
        exit 1
    fi
    if [ ! -f "$FDT_PREFIX/lib/libfdt.a" ]; then
        echo "Building libfdt from $LIBFDT_SRC"
        mkdir -p "$FDT_PREFIX/lib" "$FDT_PREFIX/include" "$FDT_PREFIX/obj"
        for f in fdt.c fdt_ro.c fdt_wip.c fdt_rw.c fdt_strerror.c \
                 fdt_empty_tree.c fdt_addresses.c fdt_overlay.c fdt_sw.c; do
            cc -O2 -fPIC -I"$LIBFDT_SRC" -c "$LIBFDT_SRC/$f" \
                -o "$FDT_PREFIX/obj/${f%.c}.o"
        done
        ar rcs "$FDT_PREFIX/lib/libfdt.a" "$FDT_PREFIX"/obj/*.o
        cp "$LIBFDT_SRC"/libfdt.h "$LIBFDT_SRC"/fdt.h \
           "$LIBFDT_SRC"/libfdt_env.h "$FDT_PREFIX/include/"
    fi
    export CFLAGS="-I$FDT_PREFIX/include ${CFLAGS:-}"
    export LDFLAGS="-L$FDT_PREFIX/lib ${LDFLAGS:-}"
    CONFIGURE_OPTS+=(--enable-fdt=system)
fi

if [ ! -f "$SRC/build/build.ninja" ]; then
    ( cd "$SRC" && ./configure "${CONFIGURE_OPTS[@]}" )
fi

ninja -C "$SRC/build" qemu-system-arm
echo "QEMU built from source: $SRC/build/qemu-system-arm"
