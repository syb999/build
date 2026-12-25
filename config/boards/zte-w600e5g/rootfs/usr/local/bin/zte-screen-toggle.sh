#!/bin/sh
# ZTE W600E5G: toggle internal eDP panel completely off/on (F12-right-left key).
# Off: turn backlight off AND xrandr-disable eDP-1 (CRTC off, panel sleeps;
#      HDMI stays as configured). On: restore display layout (mirror/extend
#      from zte-hdmi-modes.sh), clear stuck fb_blank, re-enable backlight.
#
# Why not just bl_power=4/0:
#  - after a long idle, fb_blank can remain POWERDOWN so pwm-backlight sees
#    backlight_is_blank()==true and keeps PWM + enable GPIO2_PD3 off;
#  - a full xrandr --output eDP-1 --off disables the CRTC/video as well, so
#    the panel is really off (not just backlight) and comes back via the same
#    layout restore used at login.
export DISPLAY="${DISPLAY:-:0}"
export XAUTHORITY="${XAUTHORITY:-$HOME/.Xauthority}"
BL=/sys/class/backlight/backlight
STATE_DIR="${XDG_CACHE_HOME:-$HOME/.cache}/zte-hotkeys"
mkdir -p "$STATE_DIR" 2>/dev/null || true
STATE="$STATE_DIR/panel-off"

EDP=$(xrandr --query 2>/dev/null | awk '/ connected/{print $1}' | grep -E '^eDP' | head -n1)

edp_active() {
	[ -n "$EDP" ] || return 1
	xrandr --query 2>/dev/null | awk -v o="$EDP" '
		$1 == o && / connected/ && /[0-9]+x[0-9]+\+[0-9]+\+[0-9]+/ { f = 1 }
		END { exit !f }'
}

panel_on() {
	# If eDP output was fully disabled (our off path or a fullscreen game),
	# restore the saved mirror/extend layout first (this re-enables CRTC/vp1).
	if [ -n "$EDP" ] && ! edp_active; then
		if [ -x /usr/local/bin/zte-hdmi-modes.sh ]; then
			/usr/local/bin/zte-hdmi-modes.sh >/dev/null 2>&1 || true
		fi
		if ! edp_active; then
			xrandr --output "$EDP" --mode 1920x1200 --pos 0x0 --primary >/dev/null 2>&1 || true
		fi
	fi

	# 1/0 transition guarantees an FB_EVENT_BLANK notifier even if fb_blank
	# was stuck at POWERDOWN (sysfs may read empty on the DRM fbdev).
	if [ -w /sys/class/graphics/fb0/blank ]; then
		echo 1 > /sys/class/graphics/fb0/blank 2>/dev/null || true
		sleep 0.1
		echo 0 > /sys/class/graphics/fb0/blank 2>/dev/null || true
	fi
	b=$(cat "$BL/brightness" 2>/dev/null)
	case "$b" in ''|0) b=200 ;; esac
	if echo 0 > "$BL/bl_power" 2>/dev/null; then
		# Force pwm_backlight_update_status with power=UNBLANK and brightness>0.
		echo "$b" > "$BL/brightness" 2>/dev/null || true
		rm -f "$STATE"
		command -v xset >/dev/null 2>&1 && { xset dpms force on >/dev/null 2>&1 || true; xset s reset >/dev/null 2>&1 || true; }
		notify-send -a "ZTE热键" -i video-display -t 1200 "笔记本屏幕 已打开" 2>/dev/null || true
	else
		notify-send -a "ZTE热键" -i dialog-error -t 2000 "无法打开屏幕" "$BL 写入失败" 2>/dev/null || true
	fi
}

panel_off() {
	if echo 4 > "$BL/bl_power" 2>/dev/null; then
		# Fully disable the internal eDP output (CRTC off); leave HDMI alone.
		if [ -n "$EDP" ]; then
			xrandr --output "$EDP" --off >/dev/null 2>&1 || true
		fi
		touch "$STATE"
		notify-send -a "ZTE热键" -i video-display -t 1200 "笔记本屏幕 已关闭" 2>/dev/null || true
	else
		notify-send -a "ZTE热键" -i dialog-error -t 2000 "无法关闭屏幕" "$BL 写入失败" 2>/dev/null || true
	fi
}

# Turn on if state file says off, backlight is off, or the eDP output itself is
# disabled (self-heals after a fullscreen game turned eDP off behind our back).
if [ -e "$STATE" ] || [ "$(cat "$BL/bl_power" 2>/dev/null)" != "0" ] || { [ -n "$EDP" ] && ! edp_active; }; then
	panel_on
else
	panel_off
fi
