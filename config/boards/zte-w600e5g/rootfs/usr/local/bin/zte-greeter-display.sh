#!/bin/sh
# ZTE W600E5G: lightdm greeter display setup.
#
# The RK3568 HDMI output is force-enabled in DT (HPD/EDID are not wired).
# slick-greeter creates one window spanning the whole X screen, so an extended
# eDP+HDMI layout puts the centered login dialog at the eDP/HDMI seam (off the
# laptop panel).  At the greeter always use mirror mode so the login dialog
# is centered on the laptop eDP panel and cloned to HDMI if connected.
# After login the XDG autostart runs zte-hdmi-modes.sh with the saved layout.
export DISPLAY="${DISPLAY:-:0}"
if [ -z "$XAUTHORITY" ]; then
	for a in /var/run/lightdm/root/:0 /home/oem/.Xauthority; do
		if [ -r "$a" ]; then export XAUTHORITY="$a"; break; fi
	done
fi

SRC="${ZTE_DISPLAY_CONF:-/home/oem/.config/zte-display.conf}"
TMP="/run/zte-greeter-display.conf"
mkdir -p /run
if [ -r "$SRC" ]; then
	grep -v '^DISPLAY_MODE=' "$SRC" > "$TMP" || true
else
	: > "$TMP"
fi
echo "DISPLAY_MODE=mirror" >> "$TMP"
ZTE_DISPLAY_CONF="$TMP" /usr/local/bin/zte-hdmi-modes.sh
rm -f "$TMP"
exit 0
