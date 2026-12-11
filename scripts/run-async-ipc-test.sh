#!/usr/bin/env bash
# Build and run the host-side AsyncIpc wrapper test inside the build container.
# The test uses a local mock helper; it does not launch the game or Wine.
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../container/env.sh"

BUILD_REL="mod/build-async-ipc-test"
BUILD_DIR="/workspace/$BUILD_REL"

podman run --rm \
    -v "$RECORDER_ROOT:/workspace:z" \
    -e HOST_UID="$HOST_UID" \
    -e HOST_GID="$HOST_GID" \
    "$BUILD_IMAGE" \
    bash -lc "cmake --fresh -S /workspace/tests/async-ipc -B '$BUILD_DIR' -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release && cmake --build '$BUILD_DIR' -j; status=\$?; if [ \$status -eq 0 ]; then '$BUILD_DIR/async_ipc_test'; status=\$?; fi; chown -R \"\$HOST_UID:\$HOST_GID\" '$BUILD_DIR'; exit \$status"
