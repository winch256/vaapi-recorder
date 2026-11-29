#!/usr/bin/env bash
# Shared configuration for all scripts. Safe to source multiple times.

RECORDER_ROOT="${RECORDER_ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)}"
BUILD_IMAGE="${BUILD_IMAGE:-gd-recorder-build:local}"
HOST_UID="${HOST_UID:-$(id -u)}"
HOST_GID="${HOST_GID:-$(id -g)}"

BOTTLE_APP_ID="${BOTTLE_APP_ID:-com.usebottles.bottles}"
BOTTLES_DATA="${BOTTLES_DATA:-$HOME/.var/app/com.usebottles.bottles/data/bottles}"
BOTTLE_NAME="${BOTTLE_NAME:-Geometry Dash}"          # display name used by the Bottles CLI
BOTTLE_PATH="${BOTTLE_PATH:-Geometry-Dash}"            # on-disk bottle directory
BOTTLE_PREFIX="${BOTTLE_PREFIX:-$BOTTLES_DATA/bottles/$BOTTLE_PATH}"
GD_DIR="${GD_DIR:-$BOTTLE_PREFIX/drive_c/Geometry Dash}"

# Keep this path free of spaces: it is passed through Wine's `start /unix`.
HELPER_DIR="$BOTTLE_PREFIX/drive_c/geode-recorder"
HELPER_BIN="$HELPER_DIR/vaapi-recorder-helper"

MODS_DIR="$GD_DIR/geode/mods"
# No spaces: this path is passed as a Unix argument through `start /unix`.
OUTPUT_DIR="${OUTPUT_DIR:-$BOTTLE_PREFIX/drive_c/vaapi-recorder-renders}"

MOD_GEODE="$RECORDER_ROOT/mod/build-win/wing.vaapi-recorder.geode"
HELPER_BUILD="$RECORDER_ROOT/helper/bin/vaapi-recorder-helper"

export RECORDER_ROOT BUILD_IMAGE HOST_UID HOST_GID
export BOTTLE_APP_ID BOTTLES_DATA BOTTLE_NAME BOTTLE_PREFIX GD_DIR
export HELPER_DIR HELPER_BIN MODS_DIR OUTPUT_DIR MOD_GEODE HELPER_BUILD
