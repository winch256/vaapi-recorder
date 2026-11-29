#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

echo "==> Building native encoder helper in container"
podman run --rm \
    -v "$RECORDER_ROOT:/workspace:z" \
    -w /workspace \
    -e HOST_UID="$HOST_UID" -e HOST_GID="$HOST_GID" \
    "$BUILD_IMAGE" \
    bash -lc '
        set -euo pipefail
        mkdir -p helper/bin
        # Fully static glibc gets SIGSYS under Wine start /unix, so use the
        # sandbox libc but bundle the C++ runtimes.
        clang++ -std=c++17 -O2 -Wall -Wextra -static-libstdc++ -static-libgcc \
            helper/src/*.cpp -o helper/bin/vaapi-recorder-helper
        chown -R "$HOST_UID:$HOST_GID" helper/bin
    '

ls -lh "$HELPER_BUILD"
