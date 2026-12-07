#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Official VeraDroid saver_try_hook() adapter for vd-ticket.
# Place at: $VD/screensaver/hook.sh (chmod +x)
# Contract: vd_timeout 5 "$hook" "$W/saver-hook.png" "$strans"

OUT_PNG="$1"
STRANS="${2:-0}"
[ -n "$OUT_PNG" ] || exit 1

VD="${VD:-/mnt/base-us/veradroid}"
SYS="${SYS:-/mnt/base-us/system/veradroid}"
TDIR="$VD/state/ticket"
BIN="$TDIR/vd-ticket"

[ -x "$BIN" ] || exit 2

# Read battery with a 1s guard; falls back to vd-ticket's built-in sysfs read_battery()
_batt=""
if timeout 1 true 2>/dev/null; then
    _batt=$(timeout 1 lipc-get-prop com.lab126.powerd battLevel 2>/dev/null || true)
elif timeout -t 1 true 2>/dev/null; then
    _batt=$(timeout -t 1 lipc-get-prop com.lab126.powerd battLevel 2>/dev/null || true)
fi

"$BIN" -d "$TDIR" -s "$VD/logs/sleep.log" -o "$OUT_PNG" ${_batt:+-b "$_batt"} -r "$SYS" </dev/null >/dev/null 2>&1
_rc=$?

# Non-blocking background cover download for newly opened book
if [ -s "$TDIR/pending_cover.txt" ]; then
    (
        read -r _cbid _curl < "$TDIR/pending_cover.txt"
        rm -f "$TDIR/pending_cover.txt"
        [ -n "$_cbid" ] && [ -n "$_curl" ] && mkdir -p "$TDIR/cache" && \
        curl -fsSL --max-time 8 "$_curl" -o "$TDIR/cache/$_cbid.jpg.tmp" && \
        mv -f "$TDIR/cache/$_cbid.jpg.tmp" "$TDIR/cache/$_cbid.jpg"
    ) </dev/null >/dev/null 2>&1 3>&- &
fi

# Workaround for VeraDroid 0.9.57 saver_try_hook():
# screensaver_show() invokes saver_try_hook before saver_restore_page, so when transparent
# screensaver ($2=1) draws an alpha PNG, restore the last Android frame first.
# Auto-skips once upstream sleep.sh calls saver_restore_page inside saver_try_hook().
if [ "$_rc" -eq 0 ] && [ "$STRANS" = "1" ] && [ -s "$OUT_PNG" ]; then
    _ct=$(dd if="$OUT_PNG" bs=1 skip=25 count=1 2>/dev/null | od -An -tu1 2>/dev/null | tr -d ' \n')
    if [ "$_ct" = "4" ] || [ "$_ct" = "6" ]; then
        _has_restore=0
        if [ -r "$VD/boot/lib/sleep.sh" ] && \
           sed -n '/^saver_try_hook()/,/^}/p' "$VD/boot/lib/sleep.sh" 2>/dev/null | grep -q 'saver_restore_page'; then
            _has_restore=1
        fi
        if [ "$_has_restore" = "0" ]; then
            _W=/dev/shm/veradroid
            _X="$_W/kfb"
            _epd_pid=$(cat "$_W/epd.pid" 2>/dev/null)
            if [ -p "$_X/epd.fifo" ] && [ -n "$_epd_pid" ] && kill -0 "$_epd_pid" 2>/dev/null; then
                trap 'touch "$_X/ctl/sleep" 2>/dev/null || true' EXIT INT TERM
                rm -f "$_X/ctl/sleep"
                if timeout 1 true 2>/dev/null; then
                    timeout 2 sh -c 'echo REDRAW > "$1"' sh "$_X/epd.fifo" 2>/dev/null
                elif timeout -t 1 true 2>/dev/null; then
                    timeout -t 2 sh -c 'echo REDRAW > "$1"' sh "$_X/epd.fifo" 2>/dev/null
                else
                    echo REDRAW > "$_X/epd.fifo" 2>/dev/null
                fi && { usleep 250000 2>/dev/null || sleep 1; }
                touch "$_X/ctl/sleep"
                trap - EXIT INT TERM
            fi
        fi
    fi
fi

exit $_rc
