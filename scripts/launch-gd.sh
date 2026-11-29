#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../container/env.sh"

EXE="${GD_EXE:-C:/Geometry Dash/GeometryDash.exe}"

echo "Launching '$EXE' in Bottle '$BOTTLE_NAME'..."
exec flatpak run "$BOTTLE_APP_ID" -b "$BOTTLE_NAME" -e "$EXE" "$@"
