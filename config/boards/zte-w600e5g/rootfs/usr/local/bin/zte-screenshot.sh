#!/bin/sh
# ZTE W600E5G F12 screenshot: full screen -> ~/Pictures/Screenshot_YYYYmmdd_HHMMSS.png
export DISPLAY="${DISPLAY:-:0}"
if [ -z "$XAUTHORITY" ] && [ -r /home/oem/.Xauthority ]; then
	export XAUTHORITY=/home/oem/.Xauthority
fi
DIR="${HOME:-/home/oem}/Pictures"
mkdir -p "$DIR"
FILE="$DIR/Screenshot_$(date +%Y%m%d_%H%M%S).png"
if xfce4-screenshooter -f -s "$FILE" >/dev/null 2>&1; then
	if [ -s "$FILE" ]; then
		notify-send -a "ZTE热键" -i camera-photo -t 2500 "截屏已保存" "$FILE"
	else
		notify-send -a "ZTE热键" -i dialog-error -t 2500 "截屏失败" "$FILE 未生成"
	fi
else
	notify-send -a "ZTE热键" -i dialog-error -t 2500 "截屏失败" "xfce4-screenshooter 运行失败"
fi
