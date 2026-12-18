#!/bin/sh
# ZTE W600E5G audio defaults
#  - RK817 codec routes DAC to SPK (external amplifier on GPIO3_PC3)
#  - PulseAudio default sink is the RK817 card (not SPDIF/HDMI)
# Run at session start so a fresh image also has working speakers.
for i in 1 2 3 4 5; do
	[ "$(pactl list short sinks 2>/dev/null | grep -c rk809-sound)" -gt 0 ] && break
	sleep 1
done
CARD=$(aplay -l 2>/dev/null | awk '/^card [0-9]+: rockchiprk809/ {gsub(":","",$2); print $2; exit}')
[ -n "$CARD" ] || CARD=0
amixer -c "$CARD" cset numid=12 2 >/dev/null 2>&1    # Playback Path = SPK
amixer -c "$CARD" cset numid=25 on >/dev/null 2>&1   # Speaker Switch = on
amixer -c "$CARD" cset numid=24 off >/dev/null 2>&1  # Headphone Switch = off
amixer -c "$CARD" cset numid=15 250,250 >/dev/null 2>&1 # DAC Playback Volume (250 max writable, 255 EINVAL)
amixer -c "$CARD" cset numid=19 3 >/dev/null 2>&1    # HP Output Gain = +9 dB (drives external amp in SPK path)
SINK=$(pactl list short sinks 2>/dev/null | grep rk809-sound | cut -f2 | head -n1)
if [ -n "$SINK" ]; then
	pactl set-default-sink "$SINK" >/dev/null 2>&1
	pactl set-sink-mute "$SINK" 0 >/dev/null 2>&1
fi
SRC=$(pactl list short sources 2>/dev/null | grep pdm-mic-array | cut -f2 | head -n1)
if [ -n "$SRC" ]; then
	pactl set-default-source "$SRC" >/dev/null 2>&1
	pactl set-source-mute "$SRC" 0 >/dev/null 2>&1
fi
exit 0
