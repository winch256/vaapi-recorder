#!/usr/bin/env bash
# Deterministic in-game playtest runner. Sources the shared bottle config and
# hands everything to the Python orchestrator.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$HERE/../../container/env.sh"

exec python3 "$HERE/run.py" "$@"
