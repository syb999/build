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
fi
exit 0
