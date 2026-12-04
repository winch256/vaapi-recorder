#!/usr/bin/env bash
# Helper protocol matrix for docs/TESTING.md sections 2-3.
#
# Defaults to running helper/bin directly on the host. Set USE_FLATPAK=1 to run
# inside the configured Bottles sandbox instead, matching the in-game launch
# environment:
#
#   ./scripts/run-helper-tests.sh
#   USE_FLATPAK=1 ./scripts/run-helper-tests.sh
#
# Phase 1 cases: drop-without-final, kill-after, hung-client,
# final-count-mismatch, and reset-path fault injection.
#
# Requirements: an AMD VAAPI device, ffmpeg + av1_vaapi, /dev/shm, and
# helper/bin/vaapi-recorder-helper (run ./container/build-helper.sh first).
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$HERE/../container/env.sh"

STAMP="$(date +%Y%m%d-%H%M%S)"
OUTDIR="${HELPER_TEST_OUTDIR:-$OUTPUT_DIR/helper-tests-$STAMP}"
LOGDIR="${HELPER_TEST_LOGDIR:-/tmp/opencode/helper-tests-$STAMP}"
USE_FLATPAK="${USE_FLATPAK:-0}"

mkdir -p "$OUTDIR" "$LOGDIR"

if [ ! -x "$HELPER_BIN" ]; then
    echo "Missing helper: $HELPER_BIN" >&2
    echo "Run ./container/build-helper.sh first." >&2
    exit 1
fi

HELPER_CMD=("$HELPER_BIN")
if [ "$USE_FLATPAK" = "1" ]; then
    HELPER_CMD=(flatpak run --command="$HELPER_BIN" "$BOTTLE_APP_ID")
fi

PASS=0
FAIL=0
HELPER_PID=""
HELPER_LOG=""

pass() { echo "PASS $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL $1${2:+ ($2)}"; FAIL=$((FAIL + 1)); }

# Ask the kernel for two unused loopback ports. The sockets close when Python
# exits; the tiny bind race is acceptable for a local test matrix.
pick_ports() {
    python3 - <<'PY'
import socket
sockets = []
ports = []
for _ in range(2):
    sock = socket.socket()
    sock.bind(("127.0.0.1", 0))
    sockets.append(sock)
    ports.append(sock.getsockname()[1])
print(ports[0], ports[1])
PY
}

launch_helper() {
    local out=$1 width=$2 height=$3 quality=$4 async=$5 bdepth=$6 gop=$7 tiles=$8
    shift 8
    read -r PORT AUDIO_PORT <<<"$(pick_ports)"
    HELPER_LOG="$LOGDIR/$(basename "$out").helper.log"
    "${HELPER_CMD[@]}" \
        --port "$PORT" --audio-port "$AUDIO_PORT" --token 123456789 \
        --width "$width" --height "$height" --fps 60 --codec 2 \
        --global-quality "$quality" --async-depth "$async" \
        --b-depth "$bdepth" --gop "$gop" --tiles "$tiles" --tile-groups 1 \
        --output "$out" --ffmpeg /usr/bin/ffmpeg \
        --device /dev/dri/renderD128 --debug-timing "$@" \
        >"$HELPER_LOG" 2>&1 &
    HELPER_PID=$!
}

run_client() {
    local out=$1 width=$2 height=$3 frames=$4 quality=$5 async=$6 bdepth=$7 gop=$8 tiles=$9
    shift 9
    python3 "$HERE/helper-selftest.py" \
        --port "$PORT" --audio-port "$AUDIO_PORT" --token 123456789 \
        --width "$width" --height "$height" --fps 60 --codec 2 \
        --global-quality "$quality" --async-depth "$async" \
        --b-depth "$bdepth" --gop "$gop" --tiles "$tiles" --tile-groups 1 \
        --frames "$frames" --audio-rate 48000 --audio-channels 2 \
        --output "$out" "$@"
}

wait_helper() {
    local timeout=${1:-60}
    local deadline=$((SECONDS + timeout))
    while kill -0 "$HELPER_PID" 2>/dev/null; do
        if [ "$SECONDS" -ge "$deadline" ]; then
            kill -KILL "$HELPER_PID" 2>/dev/null || true
            wait "$HELPER_PID" 2>/dev/null || true
            return 124
        fi
        sleep 0.05
    done
    wait "$HELPER_PID"
}

check_success() {
    local name=$1 out=$2 frames=$3
    wait_helper 120
    local code=$?
    if [ "$code" -eq 0 ] \
        && [ -f "$out" ] \
        && grep -q '"ok": true' "$out.status.json" 2>/dev/null \
        && grep -q "\"frames\": $frames" "$out.status.json" 2>/dev/null \
        && grep -q "finished frames=$frames" "$HELPER_LOG" 2>/dev/null; then
        pass "$name"
        grep -o 'timing:.*' "$HELPER_LOG" | sed 's/^/      /'
    else
        fail "$name" "helper exit $code; see $HELPER_LOG"
    fi
}

check_abort() {
    local name=$1 out=$2
    wait_helper 60
    local code=$?
    if [ "$code" -eq 0 ] \
        && [ ! -e "$out" ] \
        && [ ! -e "$out.status.json" ] \
        && [ ! -e "$out.ffmpeg.log" ] \
        && grep -q "recording aborted" "$HELPER_LOG" 2>/dev/null; then
        pass "$name"
    else
        fail "$name" "helper exit $code; artifacts: $(ls "$out"* 2>/dev/null | tr '\n' ' ')"
    fi
}

check_no_artifacts() {
    local name=$1 out=$2 expected=$3 pattern=${4:-}
    wait_helper 60
    local code=$?
    local artifacts
    artifacts="$(ls "$out"* 2>/dev/null | tr '\n' ' ' || true)"
    if [ "$code" -eq "$expected" ] \
        && [ -z "$artifacts" ] \
        && { [ -z "$pattern" ] || grep -q "$pattern" "$HELPER_LOG" 2>/dev/null; }; then
        pass "$name"
    else
        fail "$name" "helper exit $code (expected $expected); artifacts: $artifacts; see $HELPER_LOG"
    fi
}

run_success_case() {
    local name=$1 expected=$2 width=$3 height=$4 frames=$5 quality=$6 async=$7 bdepth=$8 gop=$9 tiles=${10}
    shift 10
    local out="$OUTDIR/$name-$STAMP.mp4"
    launch_helper "$out" "$width" "$height" "$quality" "$async" "$bdepth" "$gop" "$tiles"
    run_client "$out" "$width" "$height" "$frames" "$quality" "$async" "$bdepth" "$gop" "$tiles" "$@" >/dev/null
    check_success "$name" "$out" "$expected"
}

# --- Successful encodes -----------------------------------------------------
run_success_case "1080p60-audio" 120 1920 1080 120 20 4 1 120 0x0
run_success_case "1080p60-video" 120 1920 1080 120 20 4 1 120 0x0 --no-audio
run_success_case "audio-lead" 120 640 360 120 20 4 1 120 0x0 --audio-lead
run_success_case "double-reset" 60 640 360 120 20 4 1 120 0x0 --reset-after 30 --reset-after 60
run_success_case "extreme-low" 120 640 360 120 1 64 4 30 0x0
run_success_case "extreme-high" 120 640 360 120 51 1 1 600 2x2

# --- Explicit abort: no artifacts ------------------------------------------
ABORT_OUT="$OUTDIR/abort-$STAMP.mp4"
launch_helper "$ABORT_OUT" 640 360 20 4 1 120 0x0
run_client "$ABORT_OUT" 640 360 120 20 4 1 120 0x0 --abort >/dev/null
check_abort "abort" "$ABORT_OUT"

# --- Phase 1 failure cases: no partial publish, no artifacts ----------------
DROP_AUDIO_OUT="$OUTDIR/drop-audio-$STAMP.mp4"
launch_helper "$DROP_AUDIO_OUT" 640 360 20 4 1 120 0x0
run_client "$DROP_AUDIO_OUT" 640 360 120 20 4 1 120 0x0 --drop-without-final >/dev/null 2>&1 || true
check_no_artifacts "drop-without-final-audio" "$DROP_AUDIO_OUT" 1 "closed before an explicit FINAL"

DROP_VIDEO_OUT="$OUTDIR/drop-video-$STAMP.mp4"
launch_helper "$DROP_VIDEO_OUT" 640 360 20 4 1 120 0x0
run_client "$DROP_VIDEO_OUT" 640 360 120 20 4 1 120 0x0 --no-audio --drop-without-final >/dev/null 2>&1 || true
check_no_artifacts "drop-without-final-video" "$DROP_VIDEO_OUT" 1 "closed before an explicit FINAL"

KILL_OUT="$OUTDIR/kill-after-$STAMP.mp4"
launch_helper "$KILL_OUT" 640 360 20 4 1 120 0x0
run_client "$KILL_OUT" 640 360 120 20 4 1 120 0x0 --kill-after 20 >/dev/null 2>&1 || true
check_no_artifacts "kill-after" "$KILL_OUT" 1

HUNG_OUT="$OUTDIR/hung-client-$STAMP.mp4"
launch_helper "$HUNG_OUT" 640 360 20 4 1 120 0x0 --watchdog-seconds 2
run_client "$HUNG_OUT" 640 360 1 20 4 1 120 0x0 --hung-client 5 >/dev/null 2>&1 || true
check_no_artifacts "hung-client" "$HUNG_OUT" 1 "watchdog timeout"

MISMATCH_FRAMES_OUT="$OUTDIR/mismatch-frames-$STAMP.mp4"
launch_helper "$MISMATCH_FRAMES_OUT" 640 360 20 4 1 120 0x0
run_client "$MISMATCH_FRAMES_OUT" 640 360 30 20 4 1 120 0x0 --final-count-mismatch frames >/dev/null 2>&1 || true
check_no_artifacts "final-count-mismatch-frames" "$MISMATCH_FRAMES_OUT" 1 "frame count mismatch"

MISMATCH_AUDIO_OUT="$OUTDIR/mismatch-audio-$STAMP.mp4"
launch_helper "$MISMATCH_AUDIO_OUT" 640 360 20 4 1 120 0x0
run_client "$MISMATCH_AUDIO_OUT" 640 360 30 20 4 1 120 0x0 --final-count-mismatch audio >/dev/null 2>&1 || true
check_no_artifacts "final-count-mismatch-audio" "$MISMATCH_AUDIO_OUT" 1 "audio sample mismatch"

# Fault injection: the helper's ffmpeg restart fails after a discard. It must
# exit without std::terminate and without publishing a partial MP4.
RESET_FAIL_OUT="$OUTDIR/reset-failure-$STAMP.mp4"
launch_helper "$RESET_FAIL_OUT" 640 360 20 4 1 120 0x0 --test-fail-restart
run_client "$RESET_FAIL_OUT" 640 360 120 20 4 1 120 0x0 --reset-after 10 >/dev/null 2>&1 || true
wait_helper 60
RESET_CODE=$?
if [ "$RESET_CODE" -eq 1 ] && [ ! -e "$RESET_FAIL_OUT" ]; then
    pass "reset-path-failure"
else
    fail "reset-path-failure" "helper exit $RESET_CODE; see $HELPER_LOG"
fi

# --- Invalid settings rejected before recording ----------------------------
if "${HELPER_CMD[@]}" \
    --port 1 --audio-port 2 --token 1 --width 640 --height 360 --fps 60 \
    --codec 2 --global-quality 0 --async-depth 4 --b-depth 1 --gop 120 \
    --tiles 0x0 --tile-groups 1 --output "$OUTDIR/invalid-$STAMP.mp4" \
    >/dev/null 2>&1; then
    fail "invalid-quality-rejected" "helper accepted --global-quality 0"
else
    pass "invalid-quality-rejected"
fi

# --- No RAM leftovers ------------------------------------------------------
LEFTOVERS="$(ls /dev/shm/vaapi-recorder-* 2>/dev/null || true)"
if [ -n "$LEFTOVERS" ]; then
    fail "no-shm-leftovers" "$LEFTOVERS"
else
    pass "no-shm-leftovers"
fi

echo "RESULT pass=$PASS fail=$FAIL"
echo "outputs: $OUTDIR"
echo "logs:    $LOGDIR"
exit "$FAIL"
