#!/usr/bin/env bash
# Build a self-contained (portable) QEMU for the SL6801 machine.
#
# The result is a directory with:
#
#   bin/qemu-system-arm     the real binary
#   lib/*.so*               bundled non-glibc shared libraries
#   share/qemu/pc-bios/     keymaps (QEMU data dir, used through -L)
#   run-qemu.sh             wrapper that sets LD_LIBRARY_PATH
#   deps.txt                ldd of the final binary inside the bundle
#
# glibc, libm, libpthread, libdl, librt, libresolv and the dynamic loader
# are deliberately NOT bundled: shipping them is not ABI-safe.  Everything
# else (glib, gobject, gio, gmodule, zlib, libffi, pcre2, libmount,
# libselinux, ...) is copied from the host.
#
# Usage:
#   emulator/scripts/build_qemu_portable.sh
#   PORTABLE_DIR=/tmp/qemu-portable emulator/scripts/build_qemu_portable.sh
#   QEMU_BUILD_DIR=/tmp/qemu-build  emulator/scripts/build_qemu_portable.sh
#
# Environment:
#   QEMU_VERSION   default 8.2.2
#   WORK           default emulator/qemu/work
#   QEMU_BUILD_DIR default <src>/build-portable (isolated from the regular
#                  emulator/qemu/work/qemu-8.2.2/build tree)
#   PORTABLE_DIR   default emulator/qemu/portable
#   JOBS           default: nproc
#   FORCE_CONFIGURE=1  reconfigure even if the option stamp matches
#   SL6801_SYNC_SOURCES=0  do not copy emulator/qemu/smartlink_*.c into the
#                          source tree (useful for building a pristine tree)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EMU="$ROOT/emulator"
QEMU_VERSION="${QEMU_VERSION:-8.2.2}"
WORK="${WORK:-$EMU/qemu/work}"
SRC="$WORK/qemu-$QEMU_VERSION"
TARBALL="$WORK/qemu-$QEMU_VERSION.tar.xz"
PATCH="$EMU/qemu/0001-smartlink-sl6801.patch"
BUILD_DIR="${QEMU_BUILD_DIR:-$SRC/build-portable}"
PORTABLE_DIR="${PORTABLE_DIR:-$EMU/qemu/portable}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"

log() { printf '[portable] %s\n' "$*"; }
die() { printf '[portable] ERROR: %s\n' "$*" >&2; exit 1; }

# --------------------------------------------------------------------------
# Toolchain
# --------------------------------------------------------------------------
if ! command -v meson >/dev/null 2>&1 || ! command -v ninja >/dev/null 2>&1; then
    log "installing meson/ninja into ~/.local (user level)"
    python3 -m pip install --user --break-system-packages meson ninja
fi
export PATH="$HOME/.local/bin:$PATH"

command -v cc >/dev/null || die "no C compiler (cc) in PATH"
command -v pkg-config >/dev/null || die "no pkg-config in PATH"
command -v ldd >/dev/null || die "no ldd in PATH"
pkg-config --exists glib-2.0 || die "glib-2.0 development files not found"

# --------------------------------------------------------------------------
# Source tree
# --------------------------------------------------------------------------
mkdir -p "$WORK"
if [ ! -d "$SRC" ]; then
    if [ -n "${QEMU_TARBALL:-}" ] && [ -f "$QEMU_TARBALL" ]; then
        log "using QEMU $QEMU_VERSION source from $QEMU_TARBALL"
        cp -a "$QEMU_TARBALL" "$TARBALL"
    elif [ -f "$ROOT/tools/qemu/qemu-$QEMU_VERSION.tar.xz" ]; then
        log "using QEMU $QEMU_VERSION source from tools/qemu/"
        cp -a "$ROOT/tools/qemu/qemu-$QEMU_VERSION.tar.xz" "$TARBALL"
    elif [ -f "/opt/tools/qemu/qemu-$QEMU_VERSION.tar.xz" ]; then
        log "using QEMU $QEMU_VERSION source from /opt/tools/qemu/"
        cp -a "/opt/tools/qemu/qemu-$QEMU_VERSION.tar.xz" "$TARBALL"
    elif [ ! -f "$TARBALL" ]; then
        log "downloading QEMU $QEMU_VERSION"
        curl -L --fail --retry 3 -o "$TARBALL" \
            "https://download.qemu.org/qemu-$QEMU_VERSION.tar.xz"
    fi
    log "extracting QEMU $QEMU_VERSION"
    tar -xf "$TARBALL" -C "$WORK"
    ( cd "$SRC" && patch -p1 < "$PATCH" )
fi

# Keep the build tree in sync with the in-repo machine model.
if [ "${SL6801_SYNC_SOURCES:-1}" = "1" ]; then
    for src in "$EMU"/qemu/smartlink_*.c; do
        name="$(basename "$src")"
        cp "$src" "$SRC/hw/arm/$name"
        if ! grep -q "'$name'" "$SRC/hw/arm/meson.build"; then
            printf "arm_ss.add(when: 'CONFIG_SMARTLINK_SL6801', if_true: files('%s'))\n" \
                "$name" >> "$SRC/hw/arm/meson.build"
        fi
    done
fi

# --------------------------------------------------------------------------
# Configure options: no host audio, no optional network/crypto/block deps.
# --------------------------------------------------------------------------
CONFIGURE_OPTS=(
    --target-list=arm-softmmu
    --prefix="$PORTABLE_DIR"

    # Host audio: the SL6801 audio device is a chardev/PCM socket, not a
    # QEMU audiodev.  Removing these drops libasound (and friends).
    --disable-alsa --disable-jack --disable-oss --disable-pa
    --disable-pipewire --disable-sdl --disable-coreaudio --disable-dsound
    --disable-sndio --audio-drv-list=

    # UIs / display backends
    --disable-gtk --disable-vnc --disable-spice --disable-opengl
    --disable-curses --disable-dbus-display --disable-xkbcommon

    # Optional host libraries that bloat the dependency closure
    --disable-curl --disable-gnutls --disable-nettle --disable-gcrypt
    --disable-libssh --disable-libudev --disable-selinux --disable-attr
    --disable-seccomp --disable-capstone --disable-zstd --disable-lzo
    --disable-snappy --disable-bzip2 --disable-lzfse --disable-glusterfs
    --disable-libiscsi --disable-rbd --disable-libnfs --disable-blkio
    --disable-replication --disable-virtfs --disable-fuse --disable-fuse-lseek
    --disable-smartcard --disable-u2f --disable-libusb
    --disable-usb-redir --disable-auth-pam --disable-keyring
    --disable-libkeyutils --disable-numa --disable-mpath --disable-rdma
    --disable-pvrdma --disable-vhost-crypto --disable-vhost-kernel
    --disable-vhost-net --disable-vhost-user --disable-vhost-user-blk-server
    --disable-vhost-vdpa --disable-vduse-blk-export --disable-vfio-user-server
    --disable-netmap --disable-af-xdp --disable-vde --disable-l2tpv3
    --disable-linux-io-uring --disable-bpf --disable-libdw --disable-libpmem
    --disable-libdaxctl --disable-colo-proxy --disable-png --disable-gettext

    # Build products not needed by the emulator
    --disable-docs --disable-tools --disable-guest-agent --disable-pixman
    --disable-slirp --disable-werror
)

# libfdt: prefer the system one (libfdt.so.1 is bundled below); fall back to
# the internal dtc subproject when the headers are missing.
if pkg-config --exists fdt 2>/dev/null || [ -f /usr/include/libfdt.h ]; then
    CONFIGURE_OPTS+=(--enable-fdt=system)
else
    CONFIGURE_OPTS+=(--enable-fdt=internal)
fi

# Experimental: QEMU's --static adds plain -static to the link flags, but its
# meson dependencies are resolved without `pkg-config --static`.  This
# normally fails on glib's private deps (pcre2, ffi, mount, selinux, ...);
# keep it opt-in so the normal portable build stays reliable.
if [ "${QEMU_STATIC:-0}" = "1" ]; then
    CONFIGURE_OPTS+=(--static)
fi

OPT_STAMP="$(printf '%s\n' "${CONFIGURE_OPTS[@]}" | sha256sum | cut -d' ' -f1)"
MARKER="$BUILD_DIR/.sl6801-portable-options"

need_configure=0
if [ "${FORCE_CONFIGURE:-0}" = "1" ] || [ ! -f "$BUILD_DIR/build.ninja" ]; then
    need_configure=1
elif [ "$(cat "$MARKER" 2>/dev/null || true)" != "$OPT_STAMP" ]; then
    need_configure=1
fi

if [ "$need_configure" = "1" ]; then
    log "configuring (build dir: $BUILD_DIR)"
    if [ "$BUILD_DIR" = "$SRC/build" ]; then
        # QEMU's in-tree configure always re-creates ./build.  That is fine
        # here: the only thing it removes is generated output.
        ( cd "$SRC" && ./configure "${CONFIGURE_OPTS[@]}" )
    else
        mkdir -p "$BUILD_DIR"
        ( cd "$BUILD_DIR" && "$SRC/configure" "${CONFIGURE_OPTS[@]}" )
    fi
    printf '%s\n' "$OPT_STAMP" > "$MARKER"
else
    log "reusing existing configuration in $BUILD_DIR"
fi

log "building qemu-system-arm (-j$JOBS)"
ninja -C "$BUILD_DIR" -j "$JOBS" qemu-system-arm

BIN="$BUILD_DIR/qemu-system-arm"
[ -x "$BIN" ] || die "build did not produce $BIN"

# --------------------------------------------------------------------------
# Bundle layout
# --------------------------------------------------------------------------
log "assembling bundle in $PORTABLE_DIR"
mkdir -p "$PORTABLE_DIR/bin" "$PORTABLE_DIR/lib" "$PORTABLE_DIR/share/qemu"
install -m 0755 "$BIN" "$PORTABLE_DIR/bin/qemu-system-arm"

# QEMU data dir (keymaps).  Only keymaps are needed for -display none +
# QMP input; firmware blobs and option ROMs are not used by this machine.
rm -rf "$PORTABLE_DIR/share/qemu/pc-bios"
KM="$BUILD_DIR/pc-bios/keymaps"
if [ ! -d "$KM" ] || [ -z "$(ls -A "$KM" 2>/dev/null)" ]; then
    # Out-of-tree builds leave build/pc-bios/keymaps empty; the real files
    # live in the source tree.
    KM="$SRC/pc-bios/keymaps"
fi
if [ -d "$KM" ]; then
    mkdir -p "$PORTABLE_DIR/share/qemu/pc-bios/keymaps"
    cp -a "$KM/." "$PORTABLE_DIR/share/qemu/pc-bios/keymaps/"
fi

# --------------------------------------------------------------------------
# Recursively resolve and copy shared libraries, skipping glibc.
# --------------------------------------------------------------------------
is_system_lib() {
    case "$1" in
        linux-vdso.so.1|ld-linux*.so*|libc.so.6|libm.so.6|libpthread.so.0|\
        libdl.so.2|librt.so.1|libresolv.so.2|libutil.so.1|libanl.so.1|\
        libnsl.so.1|libthread_db.so.1|libcrypt.so.1)
            return 0 ;;
        *) return 1 ;;
    esac
}

declare -A seen=()
queue=("$PORTABLE_DIR/bin/qemu-system-arm")
copied=()

while [ "${#queue[@]}" -gt 0 ]; do
    obj="${queue[0]}"
    queue=("${queue[@]:1}")

    while IFS= read -r line; do
        # "libfoo.so.1 => /path/libfoo.so.1 (0x...)"
        case "$line" in
            *"=>"*) ;;
            *) continue ;;
        esac
        name="${line%% =>*}"
        name="${name//[$'\t ']/}"
        path="${line#*=> }"
        path="${path%% (*}"
        [ -n "$path" ] || continue
        [ -e "$path" ] || continue
        [ "$path" = "not" ] && continue
        is_system_lib "$name" && continue
        [ -n "${seen[$name]:-}" ] && continue

        seen[$name]=1
        install -m 0755 "$path" "$PORTABLE_DIR/lib/$name"
        copied+=("$name -> $path")
        queue+=("$PORTABLE_DIR/lib/$name")
    done < <(ldd "$obj" 2>/dev/null || true)
done

# Remove stale libraries from a previous bundle run.
for old in "$PORTABLE_DIR"/lib/*; do
    [ -e "$old" ] || continue
    b="$(basename "$old")"
    [ -n "${seen[$b]:-}" ] || rm -f "$old"
done

# --------------------------------------------------------------------------
# Wrapper
# --------------------------------------------------------------------------
cat > "$PORTABLE_DIR/run-qemu.sh" <<'WRAPPER'
#!/usr/bin/env bash
# Portable QEMU launcher.  Keeps the bundled libraries first in the search
# path; the dynamic loader and glibc still come from the host.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export LD_LIBRARY_PATH="$HERE/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
if [ -d "$HERE/share/qemu" ]; then
    exec "$HERE/bin/qemu-system-arm" -L "$HERE/share/qemu" "$@"
fi
exec "$HERE/bin/qemu-system-arm" "$@"
WRAPPER
chmod 0755 "$PORTABLE_DIR/run-qemu.sh"

# --------------------------------------------------------------------------
# Report
# --------------------------------------------------------------------------
{
    echo "# Generated by build_qemu_portable.sh on $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "# QEMU $QEMU_VERSION, $(cc --version | head -1)"
    echo
    echo "## bundled libraries"
    printf '%s\n' "${copied[@]}" | sort
    echo
    echo "## ldd inside the bundle"
    LD_LIBRARY_PATH="$PORTABLE_DIR/lib" ldd "$PORTABLE_DIR/bin/qemu-system-arm"
} > "$PORTABLE_DIR/deps.txt"

printf '\n'
log "done: $PORTABLE_DIR"
du -sh "$PORTABLE_DIR"
printf '\n'
LD_LIBRARY_PATH="$PORTABLE_DIR/lib" ldd "$PORTABLE_DIR/bin/qemu-system-arm"
printf '\n'
if LD_LIBRARY_PATH="$PORTABLE_DIR/lib" ldd "$PORTABLE_DIR/bin/qemu-system-arm" | grep -q 'libasound'; then
    die "libasound is still in the dependency list"
fi
log "libasound: absent"
log "run: $PORTABLE_DIR/run-qemu.sh -M smartlink-sl6801,..."
