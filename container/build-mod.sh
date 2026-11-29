#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

echo "==> Building Win64 Geode mod in container"
podman run --rm \
    -v "$RECORDER_ROOT:/workspace:z" \
    -w /workspace/mod \
    -e HOST_UID="$HOST_UID" -e HOST_GID="$HOST_GID" \
    "$BUILD_IMAGE" \
    bash -lc 'build win && chown -R "$HOST_UID:$HOST_GID" /workspace/mod/build-win'

ls -lh "$MOD_GEODE"
