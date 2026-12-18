#!/bin/sh
# RK809 PMIC PWRON key configuration (i2c0 0x20, register 0xF7):
#   bit 6   PWRON_LP_ACT       0 = power off, 1 = power off then restart
#   bits5:4 PWRON_LP_OFF_TIME  00=6s 01=8s 10=10s 11=12s
# Keep the hardware long-press as "power off" and stretch it to 12s so a
# 5s software long-press in zte-powerkey-longpress.py finishes its clean
# shutdown before the PMIC's hardware timer fires; and if it does fire it
# powers off instead of restarting.
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
	[ -e /dev/i2c-0 ] && val=$(i2cget -f -y 0 0x20 0xf7 b 2>/dev/null) && [ -n "$val" ] && break
	sleep 0.5
done
[ -n "$val" ] || exit 0
v=$((val))
new=$(( (v & 0x8f) | 0x30 ))
i2cset -f -y 0 0x20 0xf7 "$new" b >/dev/null 2>&1
exit 0
