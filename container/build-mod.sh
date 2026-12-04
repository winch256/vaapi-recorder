#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

echo "==> Building Win64 Geode mod in container"
# Always set the option explicitly: reusing a build directory that was once
# configured with ON must not leak the harness into a normal release build.
if [ "${VAAPI_PLAYTEST:-0}" = "1" ]; then
    PLAYTEST_ARG="-- -DVAAPI_PLAYTEST=ON"
else
    PLAYTEST_ARG="-- -DVAAPI_PLAYTEST=OFF"
fi
podman run --rm \
    -v "$RECORDER_ROOT:/workspace:z" \
    -w /workspace/mod \
    -e HOST_UID="$HOST_UID" -e HOST_GID="$HOST_GID" \
    -e PLAYTEST_ARG="$PLAYTEST_ARG" \
    "$BUILD_IMAGE" \
    bash -lc 'build win $PLAYTEST_ARG && chown -R "$HOST_UID:$HOST_GID" /workspace/mod/build-win'

ls -lh "$MOD_GEODE"
