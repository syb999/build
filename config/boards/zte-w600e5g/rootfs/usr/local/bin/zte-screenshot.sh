#!/bin/sh
# ZTE W600E5G F12 screenshot: full screen -> XDG pictures dir
# Prefer an existing localized directory such as ~/图片 on Chinese systems,
# then ~/Pictures; otherwise use xdg-user-dir PICTURES (or create ~/图片).
export DISPLAY="${DISPLAY:-:0}"
HOME_DIR="${HOME:-/home/oem}"
if [ -z "$XAUTHORITY" ] && [ -r "$HOME_DIR/.Xauthority" ]; then
	export XAUTHORITY="$HOME_DIR/.Xauthority"
elif [ -z "$XAUTHORITY" ] && [ -r /home/oem/.Xauthority ]; then
	export XAUTHORITY=/home/oem/.Xauthority
fi
XDG_PIC=""
if command -v xdg-user-dir >/dev/null 2>&1; then
	XDG_PIC=$(xdg-user-dir PICTURES 2>/dev/null) || XDG_PIC=""
fi
DIR=""
if [ -n "$XDG_PIC" ] && [ -d "$XDG_PIC" ]; then
	DIR="$XDG_PIC"
fi
if [ -z "$DIR" ] && [ -d "$HOME_DIR/图片" ]; then
	DIR="$HOME_DIR/图片"
fi
if [ -z "$DIR" ] && [ -d "$HOME_DIR/Pictures" ]; then
	DIR="$HOME_DIR/Pictures"
fi
if [ -z "$DIR" ]; then
	if [ -n "$XDG_PIC" ] && [ "$XDG_PIC" != "$HOME_DIR" ]; then
		DIR="$XDG_PIC"
	else
		DIR="$HOME_DIR/图片"
	fi
fi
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
