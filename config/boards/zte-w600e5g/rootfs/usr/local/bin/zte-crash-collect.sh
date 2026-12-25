#!/bin/sh
# Archive crash diagnostics from the previous boot on every boot.
#
# Sources:
#   /sys/fs/pstore/            live ramoops console/pmsg records (if not moved)
#   /var/lib/systemd/pstore/   records saved by systemd-pstore on this boot
#   journalctl -b -1           persistent journal from the previous boot
#                              (journald Storage=persistent, synced every 2 s)
#
# Result: /var/log/zte-crash/<timestamp>/ with pstore-live/, pstore-saved/,
# prev-boot-kernel.log, prev-boot-journal-tail.log, plus "latest" symlink.
# Keeps the 5 newest archives.
set -u

OUT=/var/log/zte-crash
STAMP=$(date +%Y%m%d-%H%M%S)
DIR="$OUT/$STAMP"
mkdir -p "$DIR/pstore-live" "$DIR/pstore-saved" 2>/dev/null || true

if [ -d /sys/fs/pstore ]; then
    cp -a /sys/fs/pstore/. "$DIR/pstore-live/" 2>/dev/null || true
fi
if [ -d /var/lib/systemd/pstore ]; then
    cp -a /var/lib/systemd/pstore/. "$DIR/pstore-saved/" 2>/dev/null || true
fi

if command -v journalctl >/dev/null 2>&1; then
    journalctl -b -1 -k --no-pager > "$DIR/prev-boot-kernel.log" 2>/dev/null || true
    journalctl -b -1 --no-pager -n 20000 > "$DIR/prev-boot-journal-tail.log" 2>/dev/null || true
fi

uname -a > "$DIR/uname.txt" 2>/dev/null || true
cat /proc/cmdline > "$DIR/current-cmdline.txt" 2>/dev/null || true
if command -v journalctl >/dev/null 2>&1; then
    journalctl --list-boots --no-pager > "$DIR/boots.txt" 2>/dev/null || true
fi

# Keep only the five newest timestamp directories (exclude the "latest" symlink).
ls -1dt "$OUT"/20* 2>/dev/null | tail -n +6 | while read -r d; do
    [ -d "$d" ] && [ ! -L "$d" ] || continue
    rm -rf "$d"
done
ln -sfn "$DIR" "$OUT/latest" 2>/dev/null || true
exit 0
