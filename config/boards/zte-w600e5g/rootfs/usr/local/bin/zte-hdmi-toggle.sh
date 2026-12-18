#!/bin/sh
# ZTE W600E5G: toggle HDMI between mirror (复制, default) and extend (扩展)
# modes (F10).  The chosen layout is saved in ~/.config/zte-display.conf as
# DISPLAY_MODE=mirror|extend and restored by zte-hdmi-modes.sh at login.
export DISPLAY="${DISPLAY:-:0}"
if [ -z "$XAUTHORITY" ] && [ -r /home/oem/.Xauthority ]; then
	export XAUTHORITY=/home/oem/.Xauthority
fi
CONF="${ZTE_DISPLAY_CONF:-/home/oem/.config/zte-display.conf}"

EDP=$(xrandr --query 2>/dev/null | awk '/ connected/{print $1}' | grep -E '^eDP' | head -n1)
HDMI=$(xrandr --query 2>/dev/null | awk '/ connected/{print $1}' | grep -E '^HDMI' | head -n1)
if [ -z "$EDP" ] || [ -z "$HDMI" ]; then
	notify-send -a "ZTE热键" -i video-display -t 2000 "HDMI" "未检测到 HDMI/内屏输出"
	exit 0
fi

CUR=$(sed -n 's/^DISPLAY_MODE=\([a-z]*\)$/\1/p' "$CONF" 2>/dev/null | head -n1)
[ -n "$CUR" ] || CUR=mirror
if [ "$CUR" = "mirror" ]; then
	NEW=extend
	TITLE="显示模式: 扩展"
	BODY="内屏与外接屏各自独立"
else
	NEW=mirror
	TITLE="显示模式: 复制"
	BODY="内屏与 HDMI 显示相同内容"
fi

mkdir -p "$(dirname "$CONF")"
if [ -f "$CONF" ]; then
	grep -v '^DISPLAY_MODE=' "$CONF" > "$CONF.tmp" || true
else
	: > "$CONF.tmp"
fi
echo "DISPLAY_MODE=$NEW" >> "$CONF.tmp"
mv "$CONF.tmp" "$CONF"
chmod 644 "$CONF" 2>/dev/null || true

/usr/local/bin/zte-hdmi-modes.sh
notify-send -a "ZTE热键" -i video-display -t 2000 "$TITLE" "$BODY"
