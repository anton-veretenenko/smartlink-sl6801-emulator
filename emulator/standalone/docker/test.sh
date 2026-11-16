#!/usr/bin/env bash
# Smoke-test build artifacts in clean Ubuntu containers.
#
#   emulator/standalone/docker/test.sh                    # all artifact dirs in out/
#   emulator/standalone/docker/test.sh out/ubuntu-20.04
#
# For every artifact directory (emulator/standalone/docker/out/<name>), the script:
#   * reads the base image recorded in build-info (manifest.txt),
#   * starts a fresh Ubuntu container (default: 20.04 and 22.04),
#   * runs the PyInstaller bundle and the AppImage from /tmp,
#   * checks GET /api/status, POST start, ~30 fps, frames advancing,
#     screenshot, stop and restart.
#
# Environment:
#   TEST_BASES="ubuntu-20.04:glibc baseline ubuntu-22.04"  — whitespace
#       separated.  Default: the build base plus ubuntu-22.04 when the
#       artifact was built on 20.04 (forward compatibility).
#   TEST_MODES="backend appimage"  (default: both)
#   KEEP_TEST_IMAGES=1            keep the runtime test image
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
OUT_ROOT="$HERE/out"
TEST_MODES="${TEST_MODES:-backend appimage}"

log() { printf '[docker-test] %s\n' "$*"; }
die() { printf '[docker-test] error: %s\n' "$*" >&2; exit 1; }

command -v docker >/dev/null || die "docker not found"
docker info >/dev/null 2>&1 || die "cannot talk to the Docker daemon"

cleanup_stale() {
    local ids
    ids=$(docker ps -aq --filter label=sl6801-test=1 2>/dev/null || true)
    [ -n "$ids" ] && docker rm -f $ids >/dev/null 2>&1 || true
    return 0
}
trap cleanup_stale EXIT
cleanup_stale

if [ "$#" -gt 0 ]; then
    DIRS=("$@")
else
    mapfile -t DIRS < <(find "$OUT_ROOT" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | sort)
fi
[ "${#DIRS[@]}" -gt 0 ] || die "no artifact directories under $OUT_ROOT (run build.sh first)"

FAILED=0
for dir in "${DIRS[@]}"; do
    dir="$(cd "$dir" && pwd)"
    [ -f "$dir/sl6801-gui-onedir.tar.gz" ] || die "$dir: no sl6801-gui-onedir.tar.gz"
    [ -f "$dir/SL6801-Station-x86_64.AppImage" ] || die "$dir: no AppImage"

    BUILD_BASE="$(sed -n 's/^base image: //p' "$dir/base-image.txt" 2>/dev/null | head -1)"
    [ -n "$BUILD_BASE" ] || BUILD_BASE="ubuntu:20.04"
    BUILD_GLIBC="$(sed -n 's/^glibc *: //p' "$dir/toolchain.txt" 2>/dev/null | head -1 | tr -d '[:space:]')"
    log "artifact: $dir (built on $BUILD_BASE, glibc ${BUILD_GLIBC:-unknown})"

    if [ -n "${TEST_BASES:-}" ]; then
        read -r -a BASES <<< "$TEST_BASES"
    else
        BASES=("$BUILD_BASE")
        if [ "$BUILD_BASE" = "ubuntu:20.04" ]; then
            BASES+=("ubuntu:22.04")
        fi
    fi

    for base in "${BASES[@]}"; do
        name="$(printf '%s' "$base" | tr ':/' '--')"
        test_image="smartlink-test:$name"
        build_args=(build -f "$HERE/Dockerfile.test" -t "$test_image" --build-arg "BASE_IMAGE=$base" "$HERE")
        [ "${NO_CACHE:-0}" = "1" ] && build_args+=(--no-cache)
        log "building runtime test image $test_image"
        if docker image inspect "$test_image" >/dev/null 2>&1 && [ "${NO_CACHE:-0}" != "1" ]; then
            log "reusing $test_image"
        else
            docker "${build_args[@]}" >/dev/null || {
                log "FAILED to build test image for $base"
                FAILED=1
                continue
            }
        fi

        for mode in $TEST_MODES; do
            if [ "$mode" = "backend" ]; then
                artifact="sl6801-gui-onedir.tar.gz"
            else
                artifact="SL6801-Station-x86_64.AppImage"
            fi
            log "test $mode on $base"
            logfile="$dir/test-$name-$mode.log"
            set +e
            docker run --rm \
                --label sl6801-test=1 \
                --user "$(id -u):$(id -g)" \
                --shm-size=256m \
                -e HOME=/tmp/home \
                -e TEST_MODE="$mode" \
                -e TEST_NAME="$name-$mode" \
                -e ARTIFACT="/bundle/$artifact" \
                -v "$dir:/bundle:ro" \
                "$test_image" test-sl6801 2>&1 | tee "$logfile"
            rc=${PIPESTATUS[0]}
            set -e
            if [ "$rc" -ne 0 ]; then
                log "FAILED: $mode on $base (log: $logfile)"
                FAILED=1
            else
                log "PASS: $mode on $base"
            fi
        done
    done
done

cleanup_stale
if [ "${KEEP_TEST_IMAGES:-0}" != "1" ]; then
    docker images --format '{{.Repository}}:{{.Tag}}' \
        | grep '^smartlink-test:' \
        | while read -r img; do docker rmi "$img" >/dev/null 2>&1 || true; done || true
fi

if [ "$FAILED" -ne 0 ]; then
    die "one or more smoke tests failed"
fi
log "all smoke tests passed"
