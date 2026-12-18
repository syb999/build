#!/usr/bin/python3
# ZTE W600E5G: short press of the power key must do nothing (avoid accidental
# shutdown); holding it for HOLD_SEC seconds triggers a clean software poweroff.
# systemd-logind is configured with HandlePowerKey=ignore via
# /etc/systemd/logind.conf.d/60-zte-powerkey.conf so the short press is not
# handled there.

import os
import re
import select
import struct
import subprocess
import time

HOLD_SEC = 5.0
EV_KEY = 1
KEY_POWER = 116
EV_SIZE = struct.calcsize("@llHHi")
EV_STRUCT = struct.Struct("@llHHi")


def find_event_device():
    try:
        with open("/proc/bus/input/devices", encoding="utf-8", errors="replace") as fh:
            text = fh.read()
    except OSError:
        return None
    for block in text.split("\n\n"):
        if "pwrkey" in block.lower() and ("rk805" in block.lower() or "rk817" in block.lower() or "rk809" in block.lower()):
            m = re.search(r"Handlers=.*\b(event\d+)\b", block)
            if m:
                return "/dev/input/" + m.group(1)
    # fallback: any pwrkey device
    for block in text.split("\n\n"):
        if "pwrkey" in block.lower():
            m = re.search(r"Handlers=.*\b(event\d+)\b", block)
            if m:
                return "/dev/input/" + m.group(1)
    return None


def main():
    dev = None
    while dev is None:
        dev = find_event_device()
        if dev is None:
            time.sleep(2)
    while True:
        try:
            fd = os.open(dev, os.O_RDONLY | os.O_NONBLOCK)
        except OSError:
            dev = None
            time.sleep(2)
            while dev is None:
                dev = find_event_device()
                if dev is None:
                    time.sleep(2)
            continue
        buf = b""
        pressed_at = None
        triggered = False
        try:
            while True:
                timeout = None
                if pressed_at is not None and not triggered:
                    timeout = max(0.0, HOLD_SEC - (time.monotonic() - pressed_at))
                r, _, _ = select.select([fd], [], [], timeout)
                if r:
                    try:
                        data = os.read(fd, 1024)
                    except OSError:
                        data = b""
                    if not data:
                        break
                    buf += data
                    while len(buf) >= EV_SIZE:
                        event = buf[:EV_SIZE]
                        buf = buf[EV_SIZE:]
                        _sec, _usec, etype, code, value = EV_STRUCT.unpack(event)
                        if etype == EV_KEY and code == KEY_POWER:
                            if value == 1:
                                pressed_at = time.monotonic()
                                triggered = False
                            elif value == 0:
                                pressed_at = None
                                triggered = False
                if (
                    pressed_at is not None
                    and not triggered
                    and (time.monotonic() - pressed_at) >= HOLD_SEC
                ):
                    triggered = True
                    print("power key held %.1fs -> poweroff" % HOLD_SEC, flush=True)
                    subprocess.run(["/usr/bin/systemctl", "poweroff"], check=False)
        finally:
            try:
                os.close(fd)
            except OSError:
                pass
        dev = None
        time.sleep(1)


if __name__ == "__main__":
    main()
