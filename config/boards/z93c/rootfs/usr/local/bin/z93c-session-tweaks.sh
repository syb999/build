#!/bin/sh
# Z93C XFCE session tweaks: make Ctrl+Alt+T open xfce4-terminal directly.
# The Armbian image's x-terminal-emulator alternative points at terminator
# and default /commands/default shortcut uses `exo-open --launch
# TerminalEmulator`, which does not reliably open a shell here.  Bind an
# explicit custom shortcut to xfce4-terminal instead.
if command -v xfconf-query >/dev/null 2>&1; then
	xfconf-query -c xfce4-keyboard-shortcuts -p "/commands/custom/<Primary><Alt>t" \
		-n -t string -s "xfce4-terminal" 2>/dev/null
	xfconf-query -c xfce4-keyboard-shortcuts -p "/commands/custom/<Primary><Alt>t" \
		-s "xfce4-terminal" 2>/dev/null
	# Default: do not show removable devices / mounted drives on the desktop.
	xfconf-query -c xfce4-desktop -p /desktop-icons/file-icons/show-removable \
		-s false 2>/dev/null ||
	xfconf-query -c xfce4-desktop -p /desktop-icons/file-icons/show-removable \
		-n -t bool -s false 2>/dev/null

	# Translate the default NetworkManager auto-created profile name.
	if command -v nmcli >/dev/null 2>&1; then
		if nmcli -t -f NAME connection show 2>/dev/null | grep -qx 'Wired connection 1'; then
			nmcli connection modify 'Wired connection 1' connection.id '有线连接' >/dev/null 2>&1 || true
		fi
	fi

	# Volume applet: hide English pasystray and ensure the native Chinese
	# xfce4-pulseaudio-plugin is present in the panel.
	mkdir -p "$HOME/.config/autostart"
	cat > "$HOME/.config/autostart/pasystray.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=Pulse audio pasystray
Comment=pasystray
Exec=pasystray
Hidden=true
EOF
	pkill -x pasystray 2>/dev/null || true
	have_pulse=0
	for _id in $(seq 1 30); do
		if [ "$(xfconf-query -c xfce4-panel -p "/plugins/plugin-$_id" 2>/dev/null)" = "pulseaudio" ]; then
			have_pulse=1
			break
		fi
	done
	if [ "$have_pulse" -eq 0 ] && command -v xfce4-panel >/dev/null 2>&1; then
		xfce4-panel --add=pulseaudio >/dev/null 2>&1 || true
		sleep 1
		pulse_id=""
		actions_id=""
		for _id in $(seq 1 30); do
			_t=$(xfconf-query -c xfce4-panel -p "/plugins/plugin-$_id" 2>/dev/null) || continue
			[ -n "$_t" ] || continue
			[ "$_t" = "pulseaudio" ] && pulse_id="$_id"
			[ "$_t" = "actions" ] && actions_id="$_id"
		done
		if [ -n "$pulse_id" ] && [ -n "$actions_id" ]; then
			ids=$(xfconf-query -c xfce4-panel -p /panels/panel-1/plugin-ids -v 2>/dev/null | while IFS= read -r _line; do
				case "$_line" in ''|*[!0-9]*) ;; *) printf '%s ' "$_line" ;; esac
			done)
			if [ -n "$ids" ]; then
				set --
				for _id in $ids; do
					[ "$_id" = "$pulse_id" ] && continue
					if [ "$_id" = "$actions_id" ]; then
						set -- "$@" -t int -s "$pulse_id"
					fi
					set -- "$@" -t int -s "$_id"
				done
				xfconf-query -c xfce4-panel -p /panels/panel-1/plugin-ids "$@" >/dev/null 2>&1 || true
				xfce4-panel --restart >/dev/null 2>&1 || true
			fi
		fi
	fi
fi
exit 0
