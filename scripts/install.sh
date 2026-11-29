#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../container/env.sh"

for f in "$MOD_GEODE" "$HELPER_BUILD"; do
    if [ ! -f "$f" ]; then
        echo "Missing build artifact: $f" >&2
        echo "Run ./container/build-all.sh first." >&2
        exit 1
    fi
done

mkdir -p "$HELPER_DIR" "$MODS_DIR" "$OUTPUT_DIR"
install -m 0755 "$HELPER_BUILD" "$HELPER_BIN"
install -m 0644 "$MOD_GEODE" "$MODS_DIR/$(basename "$MOD_GEODE")"

echo "Installed:"
echo "  mod:    $MODS_DIR/$(basename "$MOD_GEODE")"
echo "  helper: $HELPER_BIN"
echo "  output: $OUTPUT_DIR"
echo
echo "If your bottle path differs, update the 'helper-path' setting in the mod to:"
echo "  $HELPER_BIN"
