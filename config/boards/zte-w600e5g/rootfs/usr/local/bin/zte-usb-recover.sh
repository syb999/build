#!/bin/sh
# RK3568 warm reboots can leave USB host1 (fd000000.usb / xhci-hcd.1.auto)
# dead ("xHCI host controller not responding ... HC died"), which removes the
# built-in ITE keyboard and touchpad. If the ITE keyboard is missing at boot,
# rebind the dwc3 controller once so udev re-enumerates it before the greeter.
set -e
if grep -lE "ITE.*Keyboard" /sys/class/input/event*/device/name 2>/dev/null | head -n1 | grep -q .; then
    exit 0
fi
if [ ! -e /sys/bus/platform/devices/fd000000.usb ]; then
    exit 0
fi
echo "zte-usb-recover: ITE keyboard missing, rebinding fd000000.usb" > /dev/kmsg || true
echo fd000000.usb > /sys/bus/platform/drivers/dwc3/unbind 2>/dev/null || true
sleep 1
echo fd000000.usb > /sys/bus/platform/drivers/dwc3/bind 2>/dev/null || true
sleep 1
exit 0
