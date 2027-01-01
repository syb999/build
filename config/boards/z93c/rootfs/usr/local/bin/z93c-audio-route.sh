#!/bin/sh
# Z93C audio auto-routing daemon.
# Hardware (vendor Android topology):
#   card1 PCM0 = RK817 codec (headphone)
#   card1 PCM1 = dummy HT5010 DAC (speakers)
# Both are on the same I2S1 bus.  SDO0/SDO1 both from TDM PATH0 and
# Playback Path = HP_NO_MIC makes speakers and headphones play together.
#
# Modes:
#   hdmi     : an HDMI display is connected -> default sink = HDMI
#   internal : default sink = Z93C card1 (rk817 / ht5010), both outputs on
#
# Volume is ONE shared user setting in ~/.config/z93c-audio-volume
# ("<percent>\t<yes|no>").  It is applied to every sink at startup and on
# every mode/sink switch; only a real user volume change on the stable
# current sink updates the file.  A short grace period after our own volume
# writes and a SUSPENDED->active transition reapply the saved value, so
# PulseAudio/XFCE transient resets to 100% are not mistaken for user input.

RUNDIR="${XDG_RUNTIME_DIR:-/tmp}"
PIDFILE="$RUNDIR/z93c-audio-route.pid"
VOLFILE="${HOME:-/tmp}/.config/z93c-audio-volume"
LOGFILE="${XDG_CACHE_HOME:-${HOME:-/tmp}/.cache}/z93c-audio-route.log"

if [ -f "$PIDFILE" ]; then
	oldpid=$(cat "$PIDFILE" 2>/dev/null)
	if [ -n "$oldpid" ] && kill -0 "$oldpid" 2>/dev/null; then
		exit 0
	fi
fi
echo $$ > "$PIDFILE"
cleanup() { rm -f "$PIDFILE"; }
trap cleanup EXIT
trap 'exit 0' INT TERM

mkdir -p "$(dirname "$LOGFILE")" 2>/dev/null || true
: > "$LOGFILE" 2>/dev/null || true
log() { printf '%s %s\n' "$(date '+%F %T')" "$*" >> "$LOGFILE" 2>/dev/null || true; }

HOLD_UNTIL=0
NOW=0
track_sink=""
track_sink_index=""
track_sink_state=""
track_vol=""
track_mute=""

hdmi_connected() {
	for f in /sys/class/drm/card*-HDMI-A-*/status; do
		[ -f "$f" ] || continue
		[ "$(cat "$f" 2>/dev/null)" = "connected" ] && return 0
	done
	return 1
}

find_sink() {
	pactl list short sinks 2>/dev/null | grep -iE "$1" | cut -f2 | head -n1
}

sink_index() {
	pactl list short sinks 2>/dev/null | awk -v s="$1" '$2 == s { print $1; exit }'
}

sink_state() {
	pactl list short sinks 2>/dev/null | awk -v s="$1" '$2 == s { print $NF; exit }'
}

audio_card() {
	aplay -l 2>/dev/null | sed -n 's/^card \([0-9][0-9]*\): Z93CSPEAKER.*/\1/p' | head -n1
}

sink_volume() {
	sink="$1"
	[ -n "$sink" ] || return 1
	vol=$(LC_ALL=C pactl get-sink-volume "$sink" 2>/dev/null | grep -oE '[0-9]+%' | head -n1)
	[ -n "$vol" ] || return 1
	printf '%s\n' "$vol"
}

sink_mute() {
	sink="$1"
	m=$(LC_ALL=C pactl get-sink-mute "$sink" 2>/dev/null | awk '{print $2}')
	[ -n "$m" ] || m=no
	printf '%s\n' "$m"
}

read_shared_volume() {
	[ -f "$VOLFILE" ] || return 1
	line=$(head -n1 "$VOLFILE" 2>/dev/null)
	vol=$(printf '%s' "$line" | cut -f1)
	mute=$(printf '%s' "$line" | cut -f2)
	[ -n "$vol" ] || return 1
	[ -n "$mute" ] || mute=no
	printf '%s\t%s\n' "$vol" "$mute"
}

save_shared_volume() {
	vol="$1"
	mute="${2:-no}"
	reason="${3:-update}"
	[ -n "$vol" ] || return 0
	mkdir -p "$(dirname "$VOLFILE")" 2>/dev/null || true
	old=$(head -n1 "$VOLFILE" 2>/dev/null || true)
	newline=$(printf '%s\t%s' "$vol" "$mute")
	if [ "$old" != "$newline" ]; then
		log "volume saved: '${old:-none}' -> '$vol $mute' ($reason)"
	fi
	printf '%s\n' "$newline" > "$VOLFILE.tmp" 2>/dev/null &&
		mv "$VOLFILE.tmp" "$VOLFILE" 2>/dev/null
	sync "$VOLFILE" 2>/dev/null || true
}

apply_sink_volume() {
	sink="$1"
	vol="$2"
	mute="${3:-no}"
	[ -n "$sink" ] && [ -n "$vol" ] || return 0
	pactl set-sink-volume "$sink" "$vol" >/dev/null 2>&1
	if [ "$mute" = "yes" ]; then
		pactl set-sink-mute "$sink" 1 >/dev/null 2>&1
	else
		pactl set-sink-mute "$sink" 0 >/dev/null 2>&1
	fi
	HOLD_UNTIL=$((NOW + 2))
}

apply_saved_to_all_sinks() {
	saved=$(read_shared_volume 2>/dev/null) || return 1
	sv=$(printf '%s' "$saved" | cut -f1)
	sm=$(printf '%s' "$saved" | cut -f2)
	for s in $(pactl list short sinks 2>/dev/null | cut -f2); do
		apply_sink_volume "$s" "$sv" "$sm"
	done
	return 0
}

apply_alsa_route() {
	card=$(audio_card)
	[ -n "$card" ] || return 0
	amixer -c "$card" cset name='I2S1 Transmit SDO0 Source Select' 'From PATH0' >/dev/null 2>&1
	amixer -c "$card" cset name='I2S1 Transmit SDO1 Source Select' 'From PATH0' >/dev/null 2>&1
	amixer -c "$card" cset name='Resume Path' 'ON' >/dev/null 2>&1
	amixer -c "$card" cset name='Playback Path' 'HP_NO_MIC' >/dev/null 2>&1
	amixer -c "$card" cset name='DAC Playback Volume' 235,235 >/dev/null 2>&1
	amixer -c "$card" cset name='HP Output Gain' 2 >/dev/null 2>&1
}

# Track the user's volume on the current sink.  A changed/recreated sink,
# a sink resuming from SUSPENDED, or a volume change within the post-apply
# grace window is treated as a system reset: reapply the saved value instead
# of overwriting it with PulseAudio's default 100%.
refresh_volume_tracking() {
	cur=$(pactl get-default-sink 2>/dev/null)
	[ -n "$cur" ] || return 0
	saved=$(read_shared_volume 2>/dev/null || true)
	if [ -z "$saved" ]; then
		v=$(sink_volume "$cur" 2>/dev/null || true)
		m=$(sink_mute "$cur")
		if [ -n "$v" ]; then
			save_shared_volume "$v" "$m" "seed"
			track_sink="$cur"
			track_sink_index=$(sink_index "$cur")
			track_sink_state=$(sink_state "$cur")
			track_vol="$v"
			track_mute="$m"
		fi
		return 0
	fi
	sv=$(printf '%s' "$saved" | cut -f1)
	sm=$(printf '%s' "$saved" | cut -f2)
	idx=$(sink_index "$cur")
	state=$(sink_state "$cur")
	if [ "$cur" != "$track_sink" ] || [ "$idx" != "$track_sink_index" ]; then
		apply_sink_volume "$cur" "$sv" "$sm"
		log "restore '$sv $sm' to $cur (sink/index change idx=$idx state=$state)"
		track_sink="$cur"
		track_sink_index="$idx"
		track_sink_state="$state"
		track_vol="$sv"
		track_mute="$sm"
		return 0
	fi
	if [ "$track_sink_state" = "SUSPENDED" ] && [ "$state" != "SUSPENDED" ]; then
		apply_sink_volume "$cur" "$sv" "$sm"
		log "restore '$sv $sm' after resume on $cur"
		track_sink_state="$state"
		track_vol="$sv"
		track_mute="$sm"
		return 0
	fi
	track_sink_state="$state"
	v=$(sink_volume "$cur" 2>/dev/null || true)
	m=$(sink_mute "$cur")
	if [ -n "$v" ] && { [ "$v" != "$sv" ] || [ "$m" != "$sm" ]; }; then
		if [ "$NOW" -lt "$HOLD_UNTIL" ]; then
			apply_sink_volume "$cur" "$sv" "$sm"
			log "ignored transient '$v $m' during hold; re-applied '$sv $sm'"
			return 0
		fi
		save_shared_volume "$v" "$m" "user-change"
		track_vol="$v"
		track_mute="$m"
	fi
}

switch_mode() {
	mode="$1"
	saved=$(read_shared_volume 2>/dev/null || true)
	sv=""
	sm="no"
	if [ -n "$saved" ]; then
		sv=$(printf '%s' "$saved" | cut -f1)
		sm=$(printf '%s' "$saved" | cut -f2)
	fi
	spk=$(find_sink 'ht5010')
	target=""
	case "$mode" in
		hdmi)
			target=$(find_sink 'hdmi')
			[ -n "$target" ] || return 1
			[ -n "$spk" ] && pactl suspend-sink "$spk" 1 >/dev/null 2>&1
			;;
		internal)
			[ -n "$spk" ] || return 1
			target="$spk"
			pactl suspend-sink "$target" 0 >/dev/null 2>&1
			;;
	esac
	[ -n "$target" ] || return 1
	if [ -z "$sv" ]; then
		prev=$(pactl get-default-sink 2>/dev/null)
		sv=$(sink_volume "$prev" 2>/dev/null || true)
		sm=$(sink_mute "$prev")
		[ -n "$sv" ] && save_shared_volume "$sv" "$sm" "switch-seed"
	fi
	pactl set-default-sink "$target" >/dev/null 2>&1
	if [ -n "$sv" ]; then
		apply_sink_volume "$target" "$sv" "$sm"
	fi
	for si in $(pactl list short sink-inputs 2>/dev/null | awk '{print $1}'); do
		pactl move-sink-input "$si" "$target" >/dev/null 2>&1
	done
	apply_alsa_route
	track_sink="$target"
	track_sink_index=$(sink_index "$target")
	track_sink_state=$(sink_state "$target")
	track_vol="$sv"
	track_mute="$sm"
	log "mode=$mode target=$target volume='$sv $sm'"
	return 0
}

last=""
inited=0
tick=0
while :; do
	pactl info >/dev/null 2>&1 || { sleep 1; continue; }
	NOW=$(date +%s)
	if [ "$inited" = 0 ]; then
		if [ -n "$(pactl list short sinks 2>/dev/null | head -n1)" ]; then
			apply_saved_to_all_sinks || true
			cur=$(pactl get-default-sink 2>/dev/null)
			saved=$(read_shared_volume 2>/dev/null || true)
			if [ -n "$saved" ] && [ -n "$cur" ]; then
				track_sink="$cur"
				track_sink_index=$(sink_index "$cur")
				track_sink_state=$(sink_state "$cur")
				track_vol=$(printf '%s' "$saved" | cut -f1)
				track_mute=$(printf '%s' "$saved" | cut -f2)
			fi
			inited=1
			log "daemon init: $(head -n1 "$VOLFILE" 2>/dev/null || true)"
		else
			sleep 1
			continue
		fi
	fi
	refresh_volume_tracking
	if hdmi_connected; then
		mode=hdmi
	else
		mode=internal
	fi
	if [ "$mode" != "$last" ]; then
		if switch_mode "$mode"; then
			last="$mode"
		fi
	else
		tick=$((tick + 1))
		if [ $((tick % 10)) -eq 0 ]; then
			apply_alsa_route
		fi
	fi
	sleep 1
done
