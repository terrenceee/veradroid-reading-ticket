#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Package a ready-to-install Kindle VeraDroid community extension zip under dist/.
set -eu

REPO_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
VERSION="${1:-v0.0.1}"
DIST_DIR="$REPO_ROOT/dist"
STAGE_DIR="$DIST_DIR/veradroid-reading-ticket-$VERSION"
OUT_ZIP="$DIST_DIR/veradroid-reading-ticket-$VERSION.zip"

BIN_SRC="$REPO_ROOT/vd-ticket-kit/v2/vd-ticket-pw4"
HOOK_SRC="$REPO_ROOT/vd-ticket-kit/pw4/hook.sh"
APK_SRC="$REPO_ROOT/vd-ticket-kit/apk/TicketSettings.apk"
CONF_SRC="$REPO_ROOT/vd-ticket-kit/assets/config.conf"

for f in "$BIN_SRC" "$HOOK_SRC" "$APK_SRC" "$CONF_SRC"; do
    if [ ! -f "$f" ]; then
        echo "Error: required artifact missing: $f" >&2
        echo "Build vd-ticket with ./scripts/build-pw4.sh and TicketSettings.apk with ./vd-ticket-kit/apk/build-apk.sh first." >&2
        exit 1
    fi
done

sh -n "$HOOK_SRC"

rm -rf "$STAGE_DIR" "$OUT_ZIP"
mkdir -p \
    "$STAGE_DIR/veradroid/screensaver" \
    "$STAGE_DIR/veradroid/state/ticket" \
    "$STAGE_DIR/veradroid/apps"

cp "$HOOK_SRC" "$STAGE_DIR/veradroid/screensaver/hook.sh"
chmod 755 "$STAGE_DIR/veradroid/screensaver/hook.sh"

cp "$BIN_SRC" "$STAGE_DIR/veradroid/state/ticket/vd-ticket"
chmod 755 "$STAGE_DIR/veradroid/state/ticket/vd-ticket"

cp "$CONF_SRC" "$STAGE_DIR/veradroid/state/ticket/config.conf.example"
cp "$APK_SRC" "$STAGE_DIR/veradroid/apps/TicketSettings.apk"

cp "$REPO_ROOT/README.md" "$STAGE_DIR/README.md"
cp "$REPO_ROOT/LICENSE" "$STAGE_DIR/LICENSE"
cp "$REPO_ROOT/THIRD_PARTY.md" "$STAGE_DIR/THIRD_PARTY.md"

(cd "$DIST_DIR" && zip -qr "$(basename "$OUT_ZIP")" "$(basename "$STAGE_DIR")")
ls -lh "$OUT_ZIP"
