#!/usr/bin/env bash
# Deterministic in-game playtest runner. Sources the shared bottle config and
# hands everything to the Python orchestrator.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Playtest runs default to a dedicated bottle so automatic level completions do
# not touch the normal save/stats. Explicit PLAYTEST_BOTTLE_* or BOTTLE_*
# environment variables still win, and --build/--install operate on the same
# bottle selected here.
export BOTTLE_NAME="${PLAYTEST_BOTTLE_NAME:-${BOTTLE_NAME:-Geometry Dash Auto Testing}}"
export BOTTLE_PATH="${PLAYTEST_BOTTLE_PATH:-${BOTTLE_PATH:-Geometry-Dash-Auto-Testing}}"
source "$HERE/../../container/env.sh"

exec python3 "$HERE/run.py" "$@"
