#!/bin/sh
# Pre-initialize Firefox's default profile headlessly on first login.
#
# On the 2GB RK3568 laptop, the first-ever Firefox GUI launch after flashing
# (profile creation: places.sqlite / favicons.sqlite / storage) can freeze the
# whole system; after a hard reboot the profile exists and Firefox is stable
# with full GPU acceleration.  Create that profile without UI/GPU before the
# user clicks Firefox, and let firefox.sh wait on the flock while it runs.
set -u

BASE="${XDG_CONFIG_HOME:-$HOME/.config}/mozilla/firefox"
[ -f "$BASE/profiles.ini" ] && exit 0

LOCK="${XDG_RUNTIME_DIR:-/tmp}/zte-firefox-init.lock"
mkdir -p "$(dirname "$LOCK")" 2>/dev/null || true
exec 9>"$LOCK" || exit 0
flock -n 9 || exit 0
trap 'rm -f "$LOCK" 2>/dev/null' EXIT

export MOZ_HEADLESS=1
/usr/lib/firefox/firefox --headless --no-remote --new-instance about:blank >/dev/null 2>&1 &
pid=$!

i=0
prof=""
while [ $i -lt 40 ]; do
    sleep 1
    i=$((i + 1))
    if [ -f "$BASE/profiles.ini" ]; then
        prof=$(sed -n 's/^Path=//p' "$BASE/profiles.ini" | tail -1)
        if [ -n "$prof" ] && [ -d "$BASE/$prof" ] &&
           [ -f "$BASE/$prof/places.sqlite" ] &&
           [ -f "$BASE/$prof/favicons.sqlite" ]; then
            sleep 4
            break
        fi
    fi
done

sleep 2
kill -TERM "$pid" 2>/dev/null || true
i=0
while kill -0 "$pid" 2>/dev/null && [ $i -lt 10 ]; do
    sleep 1
    i=$((i + 1))
done
kill -KILL "$pid" 2>/dev/null || true
wait "$pid" 2>/dev/null || true
if [ -n "$prof" ]; then
    rm -f "$BASE/$prof/lock" "$BASE/$prof/.parentlock" 2>/dev/null || true
fi
exit 0
