#!/bin/sh
# Apply Z93C I2S1 SDO routing at boot, before any desktop login.
# Feed both SDO lanes from TDM PATH0 and enable the RK817 headphone path so
# the HT5010 speakers and RK817 headphones both sound (vendor card order:
# PCM0 = RK817, PCM1 = HT5010).
CARD=$(aplay -l 2>/dev/null | sed -n 's/^card \([0-9][0-9]*\): Z93CSPEAKER.*/\1/p' | head -n1)
[ -n "$CARD" ] || CARD=$(aplay -l 2>/dev/null | sed -n 's/^card \([0-9][0-9]*\):.*Z93C.*/\1/p' | head -n1)
[ -n "$CARD" ] || exit 0
amixer -c "$CARD" cset name='I2S1 Transmit SDO0 Source Select' 'From PATH0' >/dev/null 2>&1
amixer -c "$CARD" cset name='I2S1 Transmit SDO1 Source Select' 'From PATH0' >/dev/null 2>&1
amixer -c "$CARD" cset name='Resume Path' 'ON' >/dev/null 2>&1
exit 0
