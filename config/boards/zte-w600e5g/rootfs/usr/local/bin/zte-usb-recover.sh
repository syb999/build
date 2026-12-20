#!/bin/sh
# Watchdog for the built-in ITE IT8910 USB keyboard/touchpad on USB host1.
#
# RK3568 vendor 6.1 can make xhci-hcd.1.auto (fd000000.dwc3 / fd000000.usb)
# die shortly after a warm reboot ("xHCI host not responding to stop endpoint
# command" / "HC died; cleaning up"), disconnecting the internal ITE keyboard
# and touchpad while external USB keyboards still work.  Rebind the dwc3
# controller to recreate the xHCI host and re-enumerate the ITE device.
#
# This runs as a small watchdog service (Type=simple).  It waits briefly on
# cold boot for normal enumeration, then checks every 3 seconds and rebinds
# only when the ITE keyboard is missing.

DWC3_DRV=/sys/bus/platform/drivers/dwc3

find_dwc3_dev() {
    for cand in fd000000.dwc3 fd000000.usb; do
        if [ -e "/sys/bus/platform/devices/$cand" ]; then
            printf '%s\n' "$cand"
            return 0
        fi
    done
    for p in /sys/bus/platform/devices/fd000000.*; do
        [ -e "$p" ] || continue
        printf '%s\n' "${p##*/}"
        return 0
    done
    return 1
}

ite_keyboard_present() {
    for f in /sys/class/input/event*/device/name; do
        [ -r "$f" ] || continue
        case "$(cat "$f" 2>/dev/null)" in
            *ITE*Keyboard*) return 0 ;;
        esac
    done
    return 1
}

DEV=$(find_dwc3_dev) || exit 0

# Give a cold boot time to enumerate the ITE device before touching anything.
n=10
while [ "$n" -gt 0 ]; do
    ite_keyboard_present && break
    sleep 1
    n=$((n - 1))
done

while :; do
    if ite_keyboard_present; then
        sleep 3
        continue
    fi

    # If the controller was rebound by someone else, rediscover its name.
    DEV=$(find_dwc3_dev) || { sleep 5; continue; }
    echo "zte-usb-recover: ITE keyboard missing, rebinding $DEV" >/dev/kmsg 2>/dev/null || true
    if [ -e "$DWC3_DRV/$DEV" ]; then
        echo "$DEV" > "$DWC3_DRV/unbind" 2>/dev/null || true
        sleep 1
    fi
    echo "$DEV" > "$DWC3_DRV/bind" 2>/dev/null || true
    sleep 4

    # Avoid a tight rebind loop if the hardware is genuinely absent.
    if ! ite_keyboard_present; then
        sleep 5
    fi
done
