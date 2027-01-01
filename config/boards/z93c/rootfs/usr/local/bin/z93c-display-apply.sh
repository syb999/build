#!/bin/sh
# Apply saved Z93C LVDS logical resolution at XFCE login.
# Panel timing always stays 1920x1080; only RandR output scaling changes.
# Default when no config exists is native 1920x1080 (scale 1x1).

OUT=$(xrandr --query 2>/dev/null | awk '/ connected/{print $1}' | grep -E '^LVDS' | head -n1)
[ -n "$OUT" ] || OUT=$(xrandr --query 2>/dev/null | awk '/ connected/{print $1}' | head -n1)
[ -n "$OUT" ] || exit 0

CONF="${XDG_CONFIG_HOME:-$HOME/.config}/z93c-display.conf"
SCALE="1x1"
if [ -r "$CONF" ]; then
	. "$CONF" 2>/dev/null
	SCALE="${LVDS_SCALE:-1x1}"
fi

# Only accept a plain WxH scale factor, otherwise fall back to native.
case "$SCALE" in
	*x*) ;;
	*) SCALE="1x1" ;;
esac

xrandr --output "$OUT" --scale 1x1 >/dev/null 2>&1 || true
xrandr --output "$OUT" --mode 1920x1080 --primary --scale "$SCALE" >/dev/null 2>&1 || true
exit 0
