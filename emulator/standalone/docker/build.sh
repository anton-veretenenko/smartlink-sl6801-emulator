#!/usr/bin/env bash
# Reproducible Linux build of the SL6801 standalone bundle, driven from the
# host but executed in a throw-away Ubuntu container.
#
#   emulator/standalone/docker/build.sh                 # ubuntu:20.04 (default)
#   BASE_IMAGE=ubuntu:22.04 emulator/standalone/docker/build.sh
#
# What it does:
#   1. reuses the toolchain image if it already exists (REBUILD_IMAGE=1 forces
#      a rebuild);
#   2. makes sure QEMU source, Electron and appimagetool are present in tools/
#      (downloading each only once, never inside the image);
#   3. rsyncs the working tree into /tmp/opencode/sl6801-docker/<name>/src
#      (no .git, no previous QEMU build trees, no bundled toolchain);
#   4. mounts tools/qemu, tools/electron-runtime and tools/appimagetool at
#      /opt/tools and always rebuilds QEMU from the source tarball with the
#      current SL6801 patch;
#   5. copies the AppImage, the onedir tarball, manifest and checksums into
#      emulator/standalone/docker/out/<name>/.
#
# Environment:
#   BASE_IMAGE=ubuntu:20.04      target/base image
#   IMAGE=...                    Docker image tag (default smartlink-build:<name>)
#   WORK_DIR=...                 scratch dir (default /tmp/opencode/sl6801-docker/<name>)
#   OUT_DIR=...                  artifact dir (default emulator/standalone/docker/out/<name>)
#   ELECTRON_VERSION=45.2.3
#   QEMU_VERSION=8.2.2
#   JOBS=...                     QEMU compile jobs (default: all container CPUs)
#   KEEP_WORK=1                  keep the scratch source tree on success
#   REBUILD_IMAGE=1              rebuild the toolchain image even if present
#   NO_CACHE=1                   docker build --no-cache
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"

BASE_IMAGE="${BASE_IMAGE:-ubuntu:20.04}"
NAME="$(printf '%s' "$BASE_IMAGE" | tr ':/' '--')"
IMAGE="${IMAGE:-smartlink-build:$NAME}"
WORK_DIR="${WORK_DIR:-/tmp/opencode/sl6801-docker/$NAME}"
OUT_DIR="${OUT_DIR:-$HERE/out/$NAME}"
ELECTRON_VERSION="${ELECTRON_VERSION:-45.2.3}"
QEMU_VERSION="${QEMU_VERSION:-8.2.2}"

log() { printf '[docker-build] %s\n' "$*"; }
die() { printf '[docker-build] error: %s\n' "$*" >&2; exit 1; }

command -v docker >/dev/null || die "docker not found"
docker info >/dev/null 2>&1 || die "cannot talk to the Docker daemon"
command -v rsync >/dev/null || die "rsync not found on the host"
command -v sha256sum >/dev/null || die "sha256sum not found on the host"

mkdir -p "$OUT_DIR"
LOG="$OUT_DIR/build.log"

log "base image: $BASE_IMAGE  (artifacts: $OUT_DIR)"

# Reuse the toolchain image if it already exists.  The build scripts are
# mounted from the working tree, so script changes do not require a rebuild;
# only the Dockerfile needs one (pass REBUILD_IMAGE=1).
if docker image inspect "$IMAGE" >/dev/null 2>&1 && \
   [ "${REBUILD_IMAGE:-0}" != "1" ] && [ "${NO_CACHE:-0}" != "1" ]; then
    log "using existing toolchain image $IMAGE (set REBUILD_IMAGE=1 to rebuild)"
else
    log "building toolchain image $IMAGE"
    BUILD_ARGS=(build -f "$HERE/Dockerfile" -t "$IMAGE" --build-arg "BASE_IMAGE=$BASE_IMAGE")
    [ "${NO_CACHE:-0}" = "1" ] && BUILD_ARGS+=(--no-cache)
    docker "${BUILD_ARGS[@]}" "$HERE"
fi

BASE_DIGEST="$(docker image inspect --format '{{index .RepoDigests 0}}' "$BASE_IMAGE" 2>/dev/null || true)"
IMAGE_ID="$(docker image inspect --format '{{.Id}}' "$IMAGE")"

# ---------------------------------------------------------------------------
# Pre-downloaded host assets.  The container never downloads QEMU, Electron
# or appimagetool: they are mounted read-only from tools/.  If something is
# missing we fetch it once into tools/ (subsequent builds reuse it).
# ---------------------------------------------------------------------------
QEMU_TARBALL="$ROOT/tools/qemu/qemu-$QEMU_VERSION.tar.xz"
ELECTRON_ZIP="$ROOT/tools/electron-runtime/electron-v$ELECTRON_VERSION-linux-x64.zip"
APPIMAGETOOL="$ROOT/tools/appimagetool/appimagetool-x86_64.AppImage"

if [ ! -f "$QEMU_TARBALL" ]; then
    if [ -f "$ROOT/emulator/qemu/work/qemu-$QEMU_VERSION.tar.xz" ]; then
        log "seeding tools/qemu with the local QEMU source tarball"
        mkdir -p "$(dirname "$QEMU_TARBALL")"
        cp -a "$ROOT/emulator/qemu/work/qemu-$QEMU_VERSION.tar.xz" "$QEMU_TARBALL"
    else
        log "downloading QEMU $QEMU_VERSION source once into tools/qemu/"
        mkdir -p "$(dirname "$QEMU_TARBALL")"
        curl -fL --retry 3 -o "$QEMU_TARBALL.part" \
            "https://download.qemu.org/qemu-$QEMU_VERSION.tar.xz"
        mv "$QEMU_TARBALL.part" "$QEMU_TARBALL"
    fi
fi

if [ ! -f "$ELECTRON_ZIP" ]; then
    log "downloading Electron $ELECTRON_VERSION once into tools/electron-runtime/"
    mkdir -p "$(dirname "$ELECTRON_ZIP")"
    curl -fL --retry 3 -o "$ELECTRON_ZIP.part" \
        "https://github.com/electron/electron/releases/download/v$ELECTRON_VERSION/electron-v$ELECTRON_VERSION-linux-x64.zip"
    mv "$ELECTRON_ZIP.part" "$ELECTRON_ZIP"
fi

if [ ! -x "$APPIMAGETOOL" ]; then
    log "downloading appimagetool once into tools/appimagetool/"
    mkdir -p "$(dirname "$APPIMAGETOOL")"
    curl -fL --retry 3 -o "$APPIMAGETOOL.part" \
        "https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage"
    mv "$APPIMAGETOOL.part" "$APPIMAGETOOL"
    chmod +x "$APPIMAGETOOL"
fi

# ---------------------------------------------------------------------------
# Fresh source copy.  The host build trees are deliberately not reused:
#   * emulator/qemu/work      — contains host-built QEMU objects
#   * emulator/qemu/portable  — host-built bundle (glib versions differ)
#   * emulator/standalone/dist|build|.cache — previous host artifacts
# tools/qemu, tools/electron-runtime and tools/appimagetool are mounted
# read-only at /opt/tools and therefore excluded from the rsync.
# Only the GDB executable is copied from tools/arm-toolchain; the full ARM
# toolchain is 1.2 GiB and is not needed to build or run the bundle.
# ---------------------------------------------------------------------------
docker ps -aq --filter label=sl6801-build=1 2>/dev/null | xargs -r docker rm -f >/dev/null 2>&1 || true

rm -rf "$WORK_DIR"
mkdir -p "$WORK_DIR/src" "$WORK_DIR/out"
log "copying working tree to $WORK_DIR/src"
rsync -a \
    --exclude='/.git/' \
    --exclude='/build/' \
    --exclude='/port/build/' \
    --exclude='/emulator/qemu/work/' \
    --exclude='/emulator/qemu/portable/' \
    --exclude='/emulator/gui/run/' \
    --exclude='/emulator/gui/__pycache__/' \
    --exclude='**/__pycache__/' \
    --exclude='*.pyc' \
    --exclude='/emulator/standalone/dist/' \
    --exclude='/emulator/standalone/build/' \
    --exclude='/emulator/standalone/.cache/' \
    --exclude='/emulator/standalone/docker/out/' \
    --exclude='/emulator/standalone/docker/work/' \
    --exclude='/tools/arm-toolchain/' \
    --exclude='/tools/qemu/' \
    --exclude='/tools/electron-runtime/' \
    --exclude='/tools/appimagetool/' \
    "$ROOT/" "$WORK_DIR/src/"

GDB_SRC="$ROOT/tools/arm-toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-arm-none-eabi/bin/arm-none-eabi-gdb"
GDB_DST="$WORK_DIR/src/tools/arm-toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-arm-none-eabi/bin"
if [ -x "$GDB_SRC" ]; then
    mkdir -p "$GDB_DST"
    install -m 0755 "$GDB_SRC" "$GDB_DST/arm-none-eabi-gdb"
else
    log "warning: $GDB_SRC not found; bundle will be built without GDB"
fi

printf 'base image: %s\nimage id: %s\nbase digest: %s\nsource commit: %s\nsource dirty files: %s\n' \
    "$BASE_IMAGE" "$IMAGE_ID" "$BASE_DIGEST" \
    "$(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo unknown)" \
    "$(git -C "$ROOT" status --porcelain 2>/dev/null | wc -l)" > "$WORK_DIR/out/base-image.txt"

cleanup() {
    local rc=$?
    if [ "$rc" -eq 0 ] || [ "${KEEP_WORK:-0}" != "1" ]; then
        rm -rf "$WORK_DIR"
    else
        log "build failed; scratch tree kept at $WORK_DIR"
    fi
}
trap cleanup EXIT

log "running container build (log: $LOG)"
set +e
docker run --rm \
    --label sl6801-build=1 \
    --user "$(id -u):$(id -g)" \
    -e HOME=/tmp/home \
    -e ELECTRON_VERSION="$ELECTRON_VERSION" \
    -e QEMU_VERSION="$QEMU_VERSION" \
    -e JOBS="${JOBS:-}" \
    -e ELECTRON_ZIP="/opt/tools/electron-runtime/$(basename "$ELECTRON_ZIP")" \
    -e APPIMAGETOOL="/opt/tools/appimagetool/$(basename "$APPIMAGETOOL")" \
    -e QEMU_TARBALL="/opt/tools/qemu/$(basename "$QEMU_TARBALL")" \
    -v "$WORK_DIR:/work" \
    -v "$ROOT/tools/qemu:/opt/tools/qemu:ro" \
    -v "$ROOT/tools/electron-runtime:/opt/tools/electron-runtime:ro" \
    -v "$ROOT/tools/appimagetool:/opt/tools/appimagetool:ro" \
    -w /work/src \
    "$IMAGE" bash /work/src/emulator/standalone/docker/build-in-container.sh 2>&1 | tee "$LOG"
rc=${PIPESTATUS[0]}
set -e
[ "$rc" -eq 0 ] || die "container build failed (see $LOG)"

# ---------------------------------------------------------------------------
# Collect artifacts
# ---------------------------------------------------------------------------
log "collecting artifacts"
for f in SL6801-Station-x86_64.AppImage sl6801-gui-onedir.tar.gz SHA256SUMS manifest.txt toolchain.txt base-image.txt; do
    [ -f "$WORK_DIR/out/$f" ] || die "missing build output: $WORK_DIR/out/$f"
    cp -a "$WORK_DIR/out/$f" "$OUT_DIR/$f"
done

log "artifacts"
ls -lh "$OUT_DIR"/SL6801-Station-x86_64.AppImage "$OUT_DIR"/sl6801-gui-onedir.tar.gz
log "done: $OUT_DIR"
