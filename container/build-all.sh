#!/usr/bin/env bash
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

"$HERE/build-image.sh"
"$HERE/build-helper.sh"
"$HERE/build-mod.sh"

echo "==> Build complete"
