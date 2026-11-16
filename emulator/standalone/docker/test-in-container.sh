#!/usr/bin/env bash
# Smoke test executed inside a clean runtime container.
#
#   TEST_MODE=backend  ARTIFACT=/bundle/sl6801-gui-onedir.tar.gz
#   TEST_MODE=appimage ARTIFACT=/bundle/SL6801-Station-x86_64.AppImage
#
# Mount the artifact directory read-only at /bundle and a writable result
# directory at /results.  The test copies the artifact to /tmp first, so it
# never runs from the mounted directory.
set -euo pipefail

MODE="${TEST_MODE:?set TEST_MODE=backend|appimage}"
ARTIFACT="${ARTIFACT:?set ARTIFACT=/bundle/...}"
RESULTS="${RESULTS:-/tmp/results}"
NAME="${TEST_NAME:-test}"
mkdir -p "$RESULTS" /tmp/home

URL=""
APP_PID=""
XVFB_PID=""

cleanup() {
    set +e
    [ -n "$APP_PID" ] && kill -TERM "$APP_PID" 2>/dev/null
    pkill -TERM -f 'SL6801-Station-x86_64.AppImage' 2>/dev/null
    pkill -TERM -f 'appimage_extracted.*electron' 2>/dev/null
    pkill -TERM -f 'smartlink-sl6801' 2>/dev/null
    sleep 2
    [ -n "$XVFB_PID" ] && kill -TERM "$XVFB_PID" 2>/dev/null
    pkill -KILL -f 'qemu-system-arm' 2>/dev/null
    pkill -KILL -f 'appimage_extracted.*electron' 2>/dev/null
    pkill -KILL -f 'Xvfb' 2>/dev/null
    rm -rf /tmp/appimage_extracted_*
    return 0
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    echo "--- /tmp/backend.log ---" >&2
    tail -60 /tmp/backend.log 2>/dev/null >&2 || true
    echo "--- /tmp/app.log ---" >&2
    tail -60 /tmp/app.log 2>/dev/null >&2 || true
    echo "--- processes ---" >&2
    ps -eo pid,ppid,cmd 2>/dev/null | grep -E 'qemu|sl6801|electron|Xvfb' | grep -v grep >&2 || true
    exit 1
}

jget() { python3 -c 'import json,sys; d=json.load(sys.stdin); v=d.get(sys.argv[1], ""); print(v)' "$1"; }

api_status() { curl -fsS --max-time 5 "$URL/api/status"; }

wait_api() {
    local i
    for i in $(seq 1 180); do
        if curl -fsS --max-time 2 "$URL/api/status" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.5
    done
    return 1
}

control() {
    curl -fsS --max-time 10 -X POST -H 'Content-Type: application/json' \
        -d "{\"action\":\"$1\"}" "$URL/api/control" >/dev/null
}

wait_state() {
    local want="$1" min_fps="${2:-0}" i st state fps
    for i in $(seq 1 60); do
        st="$(curl -fsS --max-time 5 "$URL/api/status" 2>/dev/null || true)"
        if [ -n "$st" ]; then
            state=$(printf '%s' "$st" | jget state)
            fps=$(printf '%s' "$st" | jget fps)
            if [ "$state" = "$want" ] && \
               awk -v f="${fps:-0}" -v m="$min_fps" 'BEGIN { exit !(f + 0 >= m + 0) }'; then
                return 0
            fi
        fi
        sleep 0.5
    done
    echo "last state: ${state:-none} fps: ${fps:-?}" >&2
    return 1
}

# run_api_suite exercises exactly what the UI buttons do.  For the plain
# backend the process is started with --no-autostart, so the first Start is
# explicit.  The AppImage/Electron shell always autostarts the backend, so
# there the suite verifies the running state first and then exercises
# Stop/Start/Stop.
run_api_suite() {
    local expect_stopped="${1:-0}" st seq1 seq2 fps
    wait_api || fail "HTTP API did not become ready"

    if [ "$expect_stopped" = "1" ]; then
        st="$(api_status)"
        [ "$(printf '%s' "$st" | jget state)" = "stopped" ] \
            || fail "expected initial state=stopped, got $(printf '%s' "$st" | jget state)"
        echo "[test] initial state=stopped"

        echo "[test] POST /api/control start"
        control start
    fi
    wait_state running 24 || fail "did not reach state=running with >=24 fps"

    st="$(api_status)"
    fps=$(printf '%s' "$st" | jget fps)
    seq1=$(printf '%s' "$st" | jget frame_seq)
    echo "[test] running: fps=$fps frame_seq=$seq1 qemu_pid=$(printf '%s' "$st" | jget qemu_pid)"

    sleep 2
    st="$(api_status)"
    seq2=$(printf '%s' "$st" | jget frame_seq)
    fps=$(printf '%s' "$st" | jget fps)
    [ "$seq2" -gt "$seq1" ] || fail "frame_seq did not advance ($seq1 -> $seq2)"
    echo "[test] after 2s: fps=$fps frame_seq=$seq2 (+$((seq2 - seq1)))"

    # /api/frame must return a PNG
    curl -fsS --max-time 10 "$URL/api/frame" -o /tmp/frame.png \
        || fail "GET /api/frame failed"
    file /tmp/frame.png | grep -q 'PNG image' || fail "frame is not a PNG"

    echo "[test] POST /api/control screenshot"
    control screenshot
    sleep 1
    st="$(api_status)"
    local shot
    shot=$(printf '%s' "$st" | python3 -c '
import json, sys
d = json.load(sys.stdin)
v = d.get("last_screenshot")
print(v.get("path", "") if isinstance(v, dict) else (v or ""))
')
    [ -n "$shot" ] && [ -f "$shot" ] || fail "screenshot not written (last_screenshot=${shot:-empty})"
    echo "[test] screenshot: $shot"

    echo "[test] POST /api/control stop"
    control stop
    wait_state stopped || fail "did not stop"
    if pgrep -f qemu-system-arm >/dev/null; then
        fail "QEMU still running after stop"
    fi
    echo "[test] stopped, QEMU gone"

    echo "[test] POST /api/control start (second time)"
    control start
    wait_state running 24 || fail "second Start failed"
    st="$(api_status)"
    echo "[test] running again: fps=$(printf '%s' "$st" | jget fps) frame_seq=$(printf '%s' "$st" | jget frame_seq)"
    control stop
    wait_state stopped || fail "second stop failed"
    echo "[test] PASS"
}

case "$MODE" in
backend)
    echo "[test] backend bundle from $ARTIFACT"
    rm -rf /tmp/check /tmp/home
    mkdir -p /tmp/check /tmp/home
    tar -xzf "$ARTIFACT" -C /tmp/check
    BUNDLE=/tmp/check/sl6801-gui
    [ -x "$BUNDLE/sl6801-gui" ] || fail "bundle executable missing"
    cd /tmp   # run from a clean cwd, not from the bundle directory
    URL="http://127.0.0.1:18899"
    HOME=/tmp/home "$BUNDLE/sl6801-gui" --no-autostart --no-open --host 127.0.0.1 --port 18899 --fps 30 \
        > /tmp/backend.log 2>&1 &
    APP_PID=$!
    run_api_suite 1
    echo "[test] ldd of bundled QEMU (with the wrapper's LD_LIBRARY_PATH):"
    ldd_env="$BUNDLE/bin/qemu-portable/lib"
    LD_LIBRARY_PATH="$ldd_env" ldd "$BUNDLE/bin/qemu-portable/bin/qemu-system-arm" || true
    if LD_LIBRARY_PATH="$ldd_env" ldd "$BUNDLE/bin/qemu-portable/bin/qemu-system-arm" | grep -qi libasound; then
        fail "QEMU still links against libasound"
    fi
    if LD_LIBRARY_PATH="$ldd_env" ldd "$BUNDLE/bin/qemu-portable/bin/qemu-system-arm" | grep -q 'not found'; then
        fail "bundled QEMU has unresolved shared libraries"
    fi
    echo "[test] no libasound in QEMU: OK"
    ;;

appimage)
    echo "[test] AppImage from $ARTIFACT"
    rm -rf /tmp/check-app /tmp/home
    mkdir -p /tmp/check-app /tmp/home
    cp "$ARTIFACT" /tmp/check-app/SL6801-Station-x86_64.AppImage
    chmod +x /tmp/check-app/SL6801-Station-x86_64.AppImage
    cd /tmp/check-app
    HOME=/tmp/home APPIMAGE_EXTRACT_AND_RUN=1 \
        xvfb-run -a -s '-screen 0 1600x1000x24' \
        ./SL6801-Station-x86_64.AppImage > /tmp/app.log 2>&1 &
    XVFB_PID=$!

    # Electron starts the backend with --port 0; the URL is printed to the
    # backend log under $XDG_DATA_HOME/sl6801/logs/.
    logfile=""
    for i in $(seq 1 240); do
        logfile=$(ls -t /tmp/home/.local/share/sl6801/logs/backend-*.log 2>/dev/null | head -1 || true)
        if [ -n "$logfile" ]; then
            URL=$(sed -n 's/.*GUI URL *: *\(http:\/\/127\.0\.0\.1:[0-9][0-9]*\).*/\1/p' "$logfile" | head -1)
            [ -n "$URL" ] && break
        fi
        sleep 0.5
    done
    [ -n "$URL" ] || fail "backend URL not reported (Electron/AppImage did not start)"
    URL="${URL%/}"
    echo "[test] backend URL: $URL"
    pgrep -af 'appimage_extracted.*electron' | head -5 || true

    run_api_suite 0

    # Electron must still be alive (the UI window itself).
    pgrep -f 'appimage_extracted.*electron' >/dev/null || fail "Electron is not running"
    echo "[test] Electron process alive"
    echo "[test] shell log:"
    cat /tmp/home/.local/share/sl6801/logs/shell.log 2>/dev/null || true
    ;;
*)
    fail "unknown TEST_MODE=$MODE"
    ;;
esac

# stop the application, then require that nothing is left behind
if [ -n "$APP_PID" ]; then
    kill -TERM "$APP_PID" 2>/dev/null || true
    wait "$APP_PID" 2>/dev/null || true
fi
pkill -TERM -f 'SL6801-Station-x86_64.AppImage' 2>/dev/null || true
pkill -TERM -f 'appimage_extracted.*electron' 2>/dev/null || true
sleep 2
if pgrep -f qemu-system-arm >/dev/null; then
    fail "QEMU process survived shutdown"
fi
echo "[test] no QEMU processes left"
