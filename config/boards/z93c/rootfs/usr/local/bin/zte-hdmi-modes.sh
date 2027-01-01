#!/bin/sh
# Z93C compatibility wrapper for launchers originally written for W600E5G.
# The game start scripts invoke /usr/local/bin/zte-hdmi-modes.sh with no
# arguments when the game exits to restore the desktop display layout.
# On Z93C the saved desktop resolution lives in ~/.config/z93c-display.conf
# and is restored by z93c-display-apply.sh.
exec /usr/local/bin/z93c-display-apply.sh "$@"
