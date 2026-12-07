#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Cross-compile vd-ticket for Kindle PW4 (ARMv7 cortex-a9, static musl ELF).
set -eu

REPO_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
SRC_DIR="$REPO_ROOT/vd-ticket-kit/v2"
OUT_BIN="${1:-$SRC_DIR/vd-ticket-pw4}"

if ! command -v zig >/dev/null 2>&1; then
    echo "Error: zig not found in PATH. Install Zig (e.g. brew install zig) to cross-compile." >&2
    exit 1
fi

echo "Building $OUT_BIN with zig cc (arm-linux-musleabihf, cortex_a9, static)..."
zig cc \
    -target arm-linux-musleabihf \
    -mcpu=cortex_a9 \
    -O2 \
    -static \
    -s \
    -DSQLITE_THREADSAFE=0 \
    -DSQLITE_OMIT_LOAD_EXTENSION \
    -DSQLITE_OMIT_DEPRECATED \
    -I"$SRC_DIR" \
    "$SRC_DIR/vd-ticket.c" \
    "$SRC_DIR/third_party/sqlite3.c" \
    -lm \
    -o "$OUT_BIN"

chmod +x "$OUT_BIN"
file "$OUT_BIN"
ls -lh "$OUT_BIN"
