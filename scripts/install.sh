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

mkdir -p "$HELPER_DIR" "$MODS_DIR" "$OUTPUT_DIR" "$CONFIG_DIR"
install -m 0755 "$HELPER_BUILD" "$HELPER_BIN"
install -m 0644 "$MOD_GEODE" "$MODS_DIR/$(basename "$MOD_GEODE")"

# Seed the paths detected above as first-run fallbacks. The mod prefers the
# helper bundled inside the .geode and {mod_save_dir}/renders, but this file
# lets an existing bottle use the installer-managed helper and output folder
# without editing settings by hand.
json_escape() {
    local value="$1"
    value="${value//\\/\\\\}"
    value="${value//\"/\\\"}"
    printf '%s' "$value"
}

cat > "$CONFIG_DIR/install-defaults.json" <<EOF
{
  "winePrefix": "$(json_escape "$BOTTLE_PREFIX")",
  "helperPath": "$(json_escape "$HELPER_BIN")",
  "outputDirectory": "$(json_escape "$OUTPUT_DIR")"
}
EOF

echo "Installed:"
echo "  mod:    $MODS_DIR/$(basename "$MOD_GEODE")"
echo "  helper: bundled in the .geode (installer fallback: $HELPER_BIN)"
echo "  output: $OUTPUT_DIR"
echo
echo "The mod works without editing path settings: it uses the bundled helper"
echo "and creates the output folder automatically. Z:\\ and C:\\ paths are"
echo "converted to Linux sandbox paths, so spaces and shell metacharacters are"
echo "supported."
