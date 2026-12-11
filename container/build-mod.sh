#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

echo "==> Building Win64 Geode mod in container"
if [ ! -f "$HELPER_BUILD" ]; then
    echo "Missing native helper: $HELPER_BUILD" >&2
    echo "Run ./container/build-helper.sh first (or ./container/build-all.sh)." >&2
    exit 1
fi
# The .geode bundles the helper so a fresh install needs no manual path setup.
mkdir -p "$RECORDER_ROOT/mod/resources"
install -m 0755 "$HELPER_BUILD" "$RECORDER_ROOT/mod/resources/vaapi-recorder-helper"

# Always set the option explicitly: reusing a build directory that was once
# configured with ON must not leak harness/async flags into a normal release build.
if [ "${VAAPI_PLAYTEST:-0}" = "1" ]; then
    PLAYTEST_ARG="-DVAAPI_PLAYTEST=ON"
else
    PLAYTEST_ARG="-DVAAPI_PLAYTEST=OFF"
fi
if [ "${VAAPI_ASYNC_IPC:-0}" = "1" ]; then
    ASYNC_ARG="-DVAAPI_ASYNC_IPC=ON"
else
    ASYNC_ARG="-DVAAPI_ASYNC_IPC=OFF"
fi
BUILD_ARGS="-- $PLAYTEST_ARG $ASYNC_ARG"
podman run --rm \
    -v "$RECORDER_ROOT:/workspace:z" \
    -w /workspace/mod \
    -e HOST_UID="$HOST_UID" -e HOST_GID="$HOST_GID" \
    -e PLAYTEST_ARG="$PLAYTEST_ARG" \
    "$BUILD_IMAGE" \
    bash -lc 'build win $BUILD_ARGS && chown -R "$HOST_UID:$HOST_GID" /workspace/mod/build-win'

ls -lh "$MOD_GEODE"
