#!/bin/sh
# ZTE W600E5G XFCE session tweaks: disable DPMS/blank (eDP panel DPMS on this
# board can black-screen and not come back; suspend is masked system-wide).
xset s off -dpms 2>/dev/null
if command -v xfconf-query >/dev/null 2>&1; then
	xfconf-query -c xfce4-power-manager -p /xfce4-power-manager/dpms-enabled -n -t bool -s false 2>/dev/null
	xfconf-query -c xfce4-power-manager -p /xfce4-power-manager/blank-on-ac -n -t int -s 0 2>/dev/null
	xfconf-query -c xfce4-power-manager -p /xfce4-power-manager/blank-on-battery -n -t int -s 0 2>/dev/null
	xfconf-query -c xfce4-power-manager -p /xfce4-power-manager/lock-screen-suspend-hibernate -n -t bool -s false 2>/dev/null
	# CloudEye / TYEyeClient live view: its translucent QML overlay sits above
	# the native video windows.  Without the X compositor the overlay turns
	# opaque black and every video pane looks black (decoding/snapshot still
	# works).  Keep xfwm4 compositing enabled on this board.
	xfconf-query -c xfwm4 -p /general/use_compositing -n -t bool -s true 2>/dev/null
	xfconf-query -c xfwm4 -p /general/use_compositing -s true 2>/dev/null
	# Default Ctrl+Alt+T opens a terminal (XFCE's custom shortcut table
	# overrides the /commands/default one on this Armbian image; exo-open is
	# not reliable here, invoke xfce4-terminal directly).
	xfconf-query -c xfce4-keyboard-shortcuts -p "/commands/custom/<Primary><Alt>t" \
		-n -t string -s "xfce4-terminal" 2>/dev/null
	xfconf-query -c xfce4-keyboard-shortcuts -p "/commands/custom/<Primary><Alt>t" \
		-s "xfce4-terminal" 2>/dev/null
fi
exit 0
