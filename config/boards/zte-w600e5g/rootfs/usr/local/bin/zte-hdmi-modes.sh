#!/bin/sh
# ZTE W600E5G: HDMI uses DT force-output (HPD/EDID not asserted), so the
# kernel exposes only the forced 1920x1080@60 mode.  Register a set of common
# HDMI/VESA modes so they can be selected at runtime from the custom
# "屏幕分辨率" dialog (which replaces XFCE's own Display dialog).
#
# Also restore the saved layout on every login.  The default is **mirror**
# (both eDP and HDMI show the same desktop); set DISPLAY_MODE=extend in
# ~/.config/zte-display.conf (or press F10) to switch to extended desktop.
# XFCE's own displays config can save overlapping positions or a non-1:1 eDP
# scale (Y=0.9 etc.), which makes the screen size/RandR modes inconsistent.
# This script runs from the XDG autostart, after xfsettingsd, so it can repair
# that layout.
export DISPLAY="${DISPLAY:-:0}"
if [ -z "$XAUTHORITY" ]; then
	for a in /var/run/lightdm/root/:0 /home/oem/.Xauthority; do
		if [ -r "$a" ]; then export XAUTHORITY="$a"; break; fi
	done
fi

OUT=$(xrandr --query 2>/dev/null | awk '/ connected/{print $1}' | grep -E '^HDMI' | head -n1)
EDP=$(xrandr --query 2>/dev/null | awk '/ connected/{print $1}' | grep -E '^eDP' | head -n1)
[ -n "$OUT" ] || [ -n "$EDP" ] || exit 0

add_mode() {
	name=$1; shift
	# ignore "already exists" / "already present" errors
	xrandr --newmode "$name" "$@" >/dev/null 2>&1
	xrandr --addmode "$OUT" "$name" >/dev/null 2>&1
}

add_mode 1280x720_60   74.25  1280 1390 1430 1650  720  725  730  750 +hsync +vsync
add_mode 1366x768_60   85.50  1366 1436 1579 1792  768  771  774  798 +hsync +vsync
add_mode 1600x900_60  108.00  1600 1624 1704 1800  900  901  904 1000 +hsync +vsync
add_mode 1440x900_60   88.75  1440 1488 1520 1600  900  903  909  926 +hsync +vsync
add_mode 1280x1024_60 108.00  1280 1328 1440 1688 1024 1025 1028 1066 +hsync +vsync
add_mode 1024x768_60   65.00  1024 1048 1184 1344  768  771  777  806 -hsync -vsync
add_mode 800x600_60    40.00   800  840  968 1056  600  601  605  628 +hsync +vsync
add_mode 1920x1080_50 148.50  1920 2448 2492 2640 1080 1084 1089 1125 +hsync +vsync

# Saved preference written by /usr/local/bin/zte-display-settings.
CONF="${ZTE_DISPLAY_CONF:-/home/oem/.config/zte-display.conf}"
scale=""
mode="1920x1080"
layout="mirror"
if [ -r "$CONF" ]; then
	scale=$(sed -n 's/^EDP_SCALE=\([0-9.]*x[0-9.]*\)$/\1/p' "$CONF" | head -n1)
	m=$(sed -n 's/^HDMI_MODE=\([A-Za-z0-9_@.-]*\)$/\1/p' "$CONF" | head -n1)
	[ -n "$m" ] && mode="$m"
	l=$(sed -n 's/^DISPLAY_MODE=\([a-z]*\)$/\1/p' "$CONF" | head -n1)
	[ -n "$l" ] && layout="$l"
fi
case "$layout" in
	mirror|extend) ;;
	*) layout=mirror ;;
esac

if [ "$layout" = "mirror" ] && [ -n "$OUT" ]; then
	# Mirror: eDP logical size follows the selected HDMI mode; both outputs
	# clone the same screen at 0,0.
	base=${mode%%_*}
	W=${base%x*}; H=${base#*x}
	case "$W$H" in
		''|*[!0-9]*) mode=1920x1080; W=1920; H=1080 ;;
	esac
	SX=$(awk -v w="$W" 'BEGIN{printf "%.6f", w/1920.0}')
	SY=$(awk -v h="$H" 'BEGIN{printf "%.6f", h/1200.0}')
	if [ -n "$EDP" ]; then
		xrandr --output "$EDP" --scale 1x1 >/dev/null 2>&1 || true
		xrandr --output "$EDP" --mode 1920x1200 --pos 0x0 --primary --scale "${SX}x${SY}" >/dev/null 2>&1 || true
	fi
	xrandr --output "$OUT" --mode "$mode" --pos 0x0 --scale 1x1 >/dev/null 2>&1 || true
	if [ -n "$EDP" ]; then
		# Reset the panel scale once HDMI is already at 0,0 so RandR shrinks
		# the root window back to the mirrored size (otherwise the old
		# extended width can remain as unused screen space).
		xrandr --output "$EDP" --scale 1x1 >/dev/null 2>&1 || true
		xrandr --output "$EDP" --mode 1920x1200 --pos 0x0 --primary --scale "${SX}x${SY}" >/dev/null 2>&1 || true
		xrandr --output "$OUT" --same-as "$EDP" >/dev/null 2>&1 || true
	fi
	exit 0
fi

# 1) Extend: force a sane baseline even if XFCE restored a bad displays.xml.
if [ -n "$EDP" ]; then
	xrandr --output "$EDP" --scale 1x1 >/dev/null 2>&1 || true
	xrandr --output "$EDP" --mode 1920x1200 --pos 0x0 --primary >/dev/null 2>&1 || true
fi
if [ -n "$OUT" ]; then
	if [ -n "$EDP" ]; then
		xrandr --output "$OUT" --mode "$mode" --pos 1920x0 >/dev/null 2>&1 || true
	else
		xrandr --output "$OUT" --mode "$mode" --pos 0x0 >/dev/null 2>&1 || true
	fi
fi

# 2) Apply the saved eDP logical scale (panel timing stays 1920x1200).
if [ -n "$EDP" ] && [ -n "$scale" ]; then
	w=$(awk -v s="${scale%x*}" 'BEGIN{printf "%d", 1920*s+0.5}')
	if [ -n "$OUT" ]; then
		xrandr --output "$OUT" --pos "${w}x0" >/dev/null 2>&1 || true
	fi
	xrandr --output "$EDP" --scale "$scale" >/dev/null 2>&1 || true
fi

exit 0
