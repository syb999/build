#!/bin/sh
# Z93C audio defaults.
# Hardware: RK809/RK817 codec on I2S1 SDO0 (headphone + mic) and external
# HT5010 stereo DAC on I2S1 SDO1 (speakers).  The headphone path receives the
# same I2S1 stereo stream on SDO0; speakers use SDO1.
# Do NOT touch the PulseAudio sink volume here: the user's volume is preserved
# across HDMI/headphone/speaker switches by z93c-audio-route.sh.

CARD=$(aplay -l 2>/dev/null | sed -n 's/^card \([0-9][0-9]*\): Z93CSPEAKER.*/\1/p' | head -n1)
[ -n "$CARD" ] || CARD=$(aplay -l 2>/dev/null | sed -n 's/^card \([0-9][0-9]*\):.*Z93C.*/\1/p' | head -n1)

if [ -n "$CARD" ]; then
	# Vendor card order: PCM0 is RK817 (headphone) and PCM1 is HT5010
	# (speakers).  Feed both SDO lanes from TDM PATH0 and enable the RK817
	# headphone path so speakers and headphones sound together.
	amixer -c "$CARD" cset name='I2S1 Transmit SDO0 Source Select' 'From PATH0' >/dev/null 2>&1
	amixer -c "$CARD" cset name='I2S1 Transmit SDO1 Source Select' 'From PATH0' >/dev/null 2>&1
	# Keep the RK817 codec path restored after runtime/system resume.
	amixer -c "$CARD" cset name='Resume Path' 'ON' >/dev/null 2>&1
	amixer -c "$CARD" cset name='Playback Path' 'HP_NO_MIC' >/dev/null 2>&1
	# Hardware DAC register 0x14 = vendor hp-volume (~-7.5dB).  Because the
	# SOC_DOUBLE_R_EXT_TLV control has xinvert=1, ALSA value X writes register
	# 255-X: ALSA 235 -> reg 0x14. (ALSA 20 writes reg 0xeb = -87dB = muted!)
	amixer -c "$CARD" cset name='DAC Playback Volume' 235,235 >/dev/null 2>&1
	amixer -c "$CARD" cset name='HP Output Gain' 2 >/dev/null 2>&1
	amixer -c "$CARD" cset name='Main Mic Switch' on >/dev/null 2>&1
	amixer -c "$CARD" cset name='Capture MIC Path' 'Main Mic' >/dev/null 2>&1
fi

# Wait briefly for PulseAudio to create the Z93C sinks.
for i in 1 2 3 4 5 6 7 8 9 10; do
	[ "$(pactl list short sinks 2>/dev/null | grep -ciE 'ht5010|rk809|Z93C')" -gt 0 ] && break
	sleep 1
done

SINKS=$(pactl list short sinks 2>/dev/null)
HDMI_CONNECTED=0
for f in /sys/class/drm/card*-HDMI-A-*/status; do
	[ -f "$f" ] || continue
	if [ "$(cat "$f" 2>/dev/null)" = "connected" ]; then HDMI_CONNECTED=1; break; fi
done
SINK=""
if [ "$HDMI_CONNECTED" = "1" ]; then
	SINK=$(printf '%s\n' "$SINKS" | grep -iE 'hdmi' | cut -f2 | head -n1)
fi
[ -n "$SINK" ] || SINK=$(printf '%s\n' "$SINKS" | grep -iE 'ht5010' | cut -f2 | head -n1)
[ -n "$SINK" ] || SINK=$(printf '%s\n' "$SINKS" | grep -iE 'Z93C|rk809' | cut -f2 | head -n1)

if [ -n "$SINK" ]; then
	# Only select the default sink; do not change volume or mute state on
	# first boot.  If the user's saved shared volume exists, apply it now so
	# the login session doesn't stay at 100% before the route daemon starts.
	pactl set-default-sink "$SINK" >/dev/null 2>&1
fi
VOLFILE="${HOME:-/tmp}/.config/z93c-audio-volume"
if [ -f "$VOLFILE" ]; then
	line=$(head -n1 "$VOLFILE" 2>/dev/null)
	vol=$(printf '%s' "$line" | cut -f1)
	mute=$(printf '%s' "$line" | cut -f2)
	if [ -n "$vol" ]; then
		for s in $(pactl list short sinks 2>/dev/null | cut -f2); do
			pactl set-sink-volume "$s" "$vol" >/dev/null 2>&1
			if [ "$mute" = "yes" ]; then
				pactl set-sink-mute "$s" 1 >/dev/null 2>&1
			else
				pactl set-sink-mute "$s" 0 >/dev/null 2>&1
			fi
		done
	fi
fi

SRC=$(pactl list short sources 2>/dev/null | grep -iE 'pdm|dmic|Z93C|rk809' | cut -f2 | head -n1)
if [ -n "$SRC" ]; then
	pactl set-default-source "$SRC" >/dev/null 2>&1
fi
exit 0
