#!/bin/sh
# ZTE W600E5G: quick toggle between internal speaker/headphone card and HDMI.
# HDMI hotplug cannot be detected on this board (HPD/DDC not wired to the SoC),
# so switching has to be manual; this just makes it one click.
SINKS=$(pactl list short sinks 2>/dev/null)
INT=$(printf '%s\n' "$SINKS" | grep rk809-sound | cut -f2 | head -n1)
HDMI=$(printf '%s\n' "$SINKS" | grep hdmi-sound | cut -f2 | head -n1)
[ -n "$INT" ] || exit 0
CUR=$(pactl get-default-sink 2>/dev/null)
if [ "$CUR" = "$HDMI" ]; then
	NEW="$INT"
	NAME="内置扬声器 / 耳机"
else
	[ -n "$HDMI" ] || { notify-send -i dialog-error "音频输出" "未找到 HDMI 声卡" 2>/dev/null; exit 1; }
	NEW="$HDMI"
	NAME="HDMI / 电视"
fi
pactl set-default-sink "$NEW" >/dev/null 2>&1 || exit 1
# Move currently playing streams so the change takes effect immediately.
for id in $(pactl list short sink-inputs 2>/dev/null | cut -f1); do
	pactl move-sink-input "$id" "$NEW" >/dev/null 2>&1
done
if [ "$NEW" = "$INT" ]; then
	pactl set-sink-port "$INT" analog-output-speaker >/dev/null 2>&1
fi
notify-send -i audio-speakers "音频输出" "已切换到: $NAME" 2>/dev/null || true
exit 0
