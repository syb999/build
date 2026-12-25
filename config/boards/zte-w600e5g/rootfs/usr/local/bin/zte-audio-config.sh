#!/bin/sh
# ZTE W600E5G audio defaults
#  - RK817 codec routes DAC to SPK (external amplifier on GPIO3_PC3)
#  - internal sink uses the Speaker port (no bogus headphone jack now)
#  - first boot defaults to the internal speaker; an explicit user choice
#    (e.g. HDMI/TV) saved by PulseAudio is kept across logins
# Run at session start so a fresh image also has working speakers.
for i in 1 2 3 4 5; do
	[ "$(pactl list short sinks 2>/dev/null | grep -c rk809-sound)" -gt 0 ] && break
	sleep 1
done
CARD=$(aplay -l 2>/dev/null | sed -n 's/^card \([0-9][0-9]*\): \(ZTESPEAKER\|rockchiprk809\).*/\1/p' | head -n1)
[ -n "$CARD" ] || CARD=0
SINK=$(pactl list short sinks 2>/dev/null | grep rk809-sound | cut -f2 | head -n1)
if [ -n "$SINK" ]; then
	# Prefer the Speaker port on the internal card (works even if a stale
	# saved state points at Headphones); ignore failure on older PA.
	pactl set-sink-port "$SINK" analog-output-speaker >/dev/null 2>&1
	pactl set-sink-mute "$SINK" 0 >/dev/null 2>&1
	# First boot: choose the internal sink (PulseAudio otherwise picks an
	# unavailable/unconnected output).  Afterwards honor a saved HDMI/TV
	# choice across logins (PulseAudio's default-device-restore alone often
	# falls back to SPDIF this board), instead of forcing local audio.
	STATE="$HOME/.config/pulse/$(cat /etc/machine-id 2>/dev/null)-default-sink"
	SAVED=""
	[ -f "$STATE" ] && SAVED=$(cat "$STATE" 2>/dev/null)
	HDMI=$(pactl list short sinks 2>/dev/null | grep hdmi-sound | cut -f2 | head -n1)
	DETECT=""
	if [ -x /usr/local/bin/zte-hdmi-audio-autoswitch ]; then
		DETECT=$(/usr/local/bin/zte-hdmi-audio-autoswitch --detect 2>/dev/null | head -n1)
	fi
	if [ "$DETECT" = "1" ] && [ -n "$HDMI" ]; then
		# TV presence detected (raw HPD or HDMI-CEC poll) at login.
		pactl set-default-sink "$HDMI" >/dev/null 2>&1
	else
	case "$SAVED" in
		*hdmi*)
			[ -n "$HDMI" ] && pactl set-default-sink "$HDMI" >/dev/null 2>&1
			;;
		*)
			pactl set-default-sink "$SINK" >/dev/null 2>&1
			# On an older DTB the bogus hp-det GPIO makes the Speaker port
			# unavailable, so PulseAudio refuses to make that sink default.
			# Fall back to the Headphones port (the mixer still routes to
			# the speaker amplifier) until the fixed DTB is installed.
			if [ "$(pactl get-default-sink 2>/dev/null)" != "$SINK" ]; then
				pactl set-sink-port "$SINK" analog-output-headphones >/dev/null 2>&1
				pactl set-default-sink "$SINK" >/dev/null 2>&1
			fi
			;;
	esac
	fi
fi
# Apply the RK817 mixer AFTER PulseAudio port selection: changing the active
# port makes PulseAudio rewrite Speaker/Headphone Switch, which must not undo
# the explicit SPK path used by this laptop's external amplifier.
amixer -c "$CARD" cset numid=12 2 >/dev/null 2>&1    # Playback Path = SPK
amixer -c "$CARD" cset numid=25 on >/dev/null 2>&1   # Speaker Switch = on
amixer -c "$CARD" cset numid=24 off >/dev/null 2>&1  # Headphone Switch = off
amixer -c "$CARD" cset numid=15 250,250 >/dev/null 2>&1 # DAC Playback Volume (250 max writable, 255 EINVAL)
amixer -c "$CARD" cset numid=19 3 >/dev/null 2>&1    # HP Output Gain = +9 dB (drives external amp in SPK path)
SRC=$(pactl list short sources 2>/dev/null | grep pdm-mic-array | cut -f2 | head -n1)
if [ -n "$SRC" ]; then
	pactl set-default-source "$SRC" >/dev/null 2>&1
	pactl set-source-mute "$SRC" 0 >/dev/null 2>&1
fi
exit 0
