#!/usr/bin/env bash
# Host-side environment verification. Runs before any recorder code exists.
set -uo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

FAILED=0
ok()   { printf '  [ OK ] %s\n' "$1"; }
warn() { printf '  [WARN] %s\n' "$1"; }
bad()  { printf '  [FAIL] %s\n' "$1"; FAILED=1; }
section() { printf '\n== %s\n' "$1"; }

section "Podman build image"
if podman image exists "$BUILD_IMAGE"; then ok "$BUILD_IMAGE present"; else bad "$BUILD_IMAGE missing (run build-image.sh)"; fi

section "Host GPU / VAAPI"
if [ -r /dev/dri/renderD128 ]; then ok "/dev/dri/renderD128 readable"; else bad "render node missing"; fi
if command -v ffmpeg >/dev/null 2>&1; then
    HOST_ENCODERS="$(ffmpeg -hide_banner -encoders 2>/dev/null || true)"
    if grep -q " av1_vaapi " <<<"$HOST_ENCODERS"; then ok "host ffmpeg has av1_vaapi"; else bad "host ffmpeg missing av1_vaapi"; fi
    OUT="${TMPDIR:-/tmp}/vaapi-preflight-host.mp4"
    if ffmpeg -hide_banner -loglevel error -vaapi_device /dev/dri/renderD128 \
        -f lavfi -i testsrc=size=640x360:rate=30 -frames:v 10 \
        -vf format=nv12,hwupload -c:v av1_vaapi -rc_mode CQP -global_quality 20 \
        -y "$OUT" >/dev/null 2>&1; then
        ok "host VAAPI encode succeeded"
    else
        bad "host VAAPI encode failed"
    fi
else
    bad "host ffmpeg missing"
fi

section "Bottles paths"
for p in "$BOTTLE_PREFIX" "$GD_DIR/GeometryDash.exe" "$GD_DIR/geode/mods"; do
    if [ -e "$p" ]; then ok "$p"; else bad "$p missing"; fi
done
if [ -x "$HELPER_BIN" ]; then ok "helper installed at $HELPER_BIN"; else warn "helper not installed yet (install.sh will do this)"; fi

section "Bottles sandbox ffmpeg / VAAPI"
SANDBOX_TEST='set -e
ffmpeg -hide_banner -encoders 2>/dev/null | grep -q " av1_vaapi " || exit 3
ffmpeg -hide_banner -loglevel error -vaapi_device /dev/dri/renderD128 \
  -f lavfi -i testsrc=size=640x360:rate=30 -frames:v 10 \
  -vf format=nv12,hwupload -c:v av1_vaapi -rc_mode CQP -global_quality 20 \
  -y /tmp/vaapi-preflight-sandbox.mp4
ffprobe -v error -show_entries stream=codec_name -of csv=p=0 /tmp/vaapi-preflight-sandbox.mp4 | grep -q av1'
if flatpak run --command=sh "$BOTTLE_APP_ID" -c "$SANDBOX_TEST" >/dev/null 2>&1; then
    ok "sandbox ffmpeg + VAAPI encode succeeded"
else
    bad "sandbox ffmpeg + VAAPI encode failed"
fi

section "Wine native process launch (start /unix)"
WINE_BIN="$(ls -d "$BOTTLES_DATA"/runners/*/bin/wine 2>/dev/null | sort | tail -1)"
if [ -z "$WINE_BIN" ]; then
    bad "no Wine runner found under $BOTTLES_DATA/runners"
else
    WINE_TEST="export WINEPREFIX='$BOTTLE_PREFIX'
rm -f /tmp/wine-preflight
'$WINE_BIN' cmd /c 'start /unix /usr/bin/touch /tmp/wine-preflight' >/dev/null 2>&1
i=0
while [ \$i -lt 50 ]; do
  [ -f /tmp/wine-preflight ] && exit 0
  sleep 0.1
  i=\$((i + 1))
done
exit 1"
    if flatpak run --command=sh "$BOTTLE_APP_ID" -c "$WINE_TEST" >/dev/null 2>&1; then
        ok "Wine start /unix spawned a native process"
    else
        bad "Wine start /unix test failed"
    fi
fi

printf '\n'
if [ "$FAILED" -eq 0 ]; then
    echo "Preflight PASSED"
else
    echo "Preflight FAILED"
fi
exit "$FAILED"
