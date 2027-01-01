#!/bin/sh
# Z93C HDMI-IN fullscreen preview toggle.
# The second HDMI port is capture-only: LT6911UXC -> MIPI CSI-2 -> rkisp.
# Run without arguments to start; run again (or --stop) to return to Armbian.
# With ffplay/VLC, Esc/q exits; a second launch of this launcher also stops it.

RUNDIR="${XDG_RUNTIME_DIR:-/tmp}"
PIDFILE="$RUNDIR/z93c-hdmi-in.pid"
LOG="$RUNDIR/z93c-hdmi-in.log"

stop_preview() {
	if [ -f "$PIDFILE" ]; then
		pid=$(cat "$PIDFILE" 2>/dev/null)
		if [ -n "$pid" ]; then
			kill -TERM -- "-$pid" 2>/dev/null || kill -TERM "$pid" 2>/dev/null || true
			usleep 100000 2>/dev/null || sleep 0.1
			kill -KILL -- "-$pid" 2>/dev/null || kill -KILL "$pid" 2>/dev/null || true
		fi
		rm -f "$PIDFILE"
	fi
}

error_dialog() {
	msg="$1"
	if command -v zenity >/dev/null 2>&1; then
		zenity --error --title="HDMI 输入" --text="$msg" >/dev/null 2>&1 &
	elif command -v xmessage >/dev/null 2>&1; then
		xmessage -center "$msg" >/dev/null 2>&1 &
	else
		notify-send "HDMI 输入" "$msg" >/dev/null 2>&1 || true
	fi
}

case "$1" in
	--stop|-s) stop_preview; exit 0 ;;
esac

if [ -f "$PIDFILE" ]; then
	oldpid=$(cat "$PIDFILE" 2>/dev/null)
	if [ -n "$oldpid" ] && kill -0 "$oldpid" 2>/dev/null; then
		stop_preview
		exit 0
	fi
	rm -f "$PIDFILE"
fi

# Find the rkisp mainpath capture node (LT6911UXC HDMI-in).
DEV=""
for n in /sys/class/video4linux/video*/name; do
	[ -f "$n" ] || continue
	name=$(cat "$n" 2>/dev/null)
	case "$name" in
		*rkisp*mainpath*|*rkisp*main-path*|*rkisp_mainpath*)
			DEV="/dev/$(basename "$(dirname "$n")")"
			break
			;;
	esac
done
if [ -z "$DEV" ]; then
	for n in /sys/class/video4linux/video*/name; do
		[ -f "$n" ] || continue
		name=$(cat "$n" 2>/dev/null)
		case "$name" in
			*rkisp*) DEV="/dev/$(basename "$(dirname "$n")")"; break ;;
		esac
	done
fi
[ -n "$DEV" ] || DEV=/dev/video0
if [ ! -c "$DEV" ]; then
	error_dialog "没有找到 HDMI 输入采集设备 ($DEV)。请确认固件 DTB 已启用 LT6911UXC/rkisp，并重新刷机。"
	exit 1
fi

# Enable the media-controller links and print the pipeline for debugging.
if [ -x /usr/local/bin/z93c-hdmi-in-media.py ]; then
	/usr/local/bin/z93c-hdmi-in-media.py "$DEV" >"$RUNDIR/z93c-hdmi-in-media.log" 2>&1 || true
fi

started=0
# 1) ffplay: fullscreen SDL window; Esc/q quits.
if command -v ffplay >/dev/null 2>&1; then
	setsid ffplay -fs -noborder -hide_banner -loglevel error -an -sn \
		-window_title Z93C_HDMI-IN -f v4l2 -i "$DEV" >"$LOG" 2>&1 &
	pid=$!
	sleep 1
	if kill -0 "$pid" 2>/dev/null; then
		echo "$pid" > "$PIDFILE"; started=1
		if command -v wmctrl >/dev/null 2>&1; then
			wmctrl -r Z93C_HDMI-IN -b add,fullscreen,above >/dev/null 2>&1 || true
		fi
	else
		wait "$pid" 2>/dev/null || true
	fi
fi

# 2) GStreamer v4l2src + xvimagesink (thumbnail-less X window, then wmctrl fullscreen).
if [ "$started" = "0" ] && command -v gst-launch-1.0 >/dev/null 2>&1; then
	setsid gst-launch-1.0 -q \
		v4l2src device="$DEV" ! \
		videoconvert ! videoscale ! \
		video/x-raw,width=1920,height=1080 ! \
		xvimagesink force-aspect-ratio=true sync=false >"$LOG" 2>&1 &
	pid=$!
	sleep 2
	if kill -0 "$pid" 2>/dev/null; then
		echo "$pid" > "$PIDFILE"; started=1
		if command -v wmctrl >/dev/null 2>&1; then
			wid=$(wmctrl -l 2>/dev/null | awk 'tolower($0) ~ /gst-launch|gstreamer/ {print $1; exit}')
			[ -n "$wid" ] && wmctrl -i -r "$wid" -b add,fullscreen >/dev/null 2>&1 || true
		fi
	else
		wait "$pid" 2>/dev/null || true
	fi
fi

# 3) VLC with V4L2 access (installed for RK3568 video playback).
if [ "$started" = "0" ] && command -v cvlc >/dev/null 2>&1; then
	setsid cvlc --fullscreen --no-video-title-show --quiet v4l2://"$DEV" >"$LOG" 2>&1 &
	pid=$!
	sleep 2
	if kill -0 "$pid" 2>/dev/null; then
		echo "$pid" > "$PIDFILE"; started=1
	else
		wait "$pid" 2>/dev/null || true
	fi
fi

if [ "$started" = "0" ]; then
	error_dialog "HDMI 输入预览启动失败。详情见 $LOG"
	exit 1
fi
exit 0
