#!/bin/sh
# ZTE W600E5G: toggle internal eDP panel backlight (F12-right-left key).
# Uses backlight bl_power: 0 = on, 4 = FB_BLANK_POWERDOWN. Does not turn off HDMI.
export DISPLAY="${DISPLAY:-:0}"
BL=/sys/class/backlight/backlight/bl_power
STATE_DIR="${XDG_CACHE_HOME:-$HOME/.cache}/zte-hotkeys"
mkdir -p "$STATE_DIR"
STATE="$STATE_DIR/panel-off"
if [ -e "$STATE" ]; then
	if echo 0 > "$BL" 2>/dev/null; then
		rm -f "$STATE"
		notify-send -a "ZTE热键" -i video-display -t 1200 "笔记本屏幕 已打开"
	else
		notify-send -a "ZTE热键" -i dialog-error -t 2000 "无法打开屏幕" "$BL 写入失败"
	fi
else
	if echo 4 > "$BL" 2>/dev/null; then
		touch "$STATE"
	else
		notify-send -a "ZTE热键" -i dialog-error -t 2000 "无法关闭屏幕" "$BL 写入失败"
	fi
fi
