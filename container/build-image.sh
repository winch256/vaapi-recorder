#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

echo "==> Building local build image: $BUILD_IMAGE"
podman build -t "$BUILD_IMAGE" "$RECORDER_ROOT/container"
