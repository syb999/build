#!/usr/bin/python3
# Z93C Windows/Meta key daemon (XFCE autostart).
# A standalone tap of the Windows (Meta) key toggles "show desktop", matching
# the W600E5G behaviour.  Meta used as a modifier (e.g. Meta+Tab) is ignored.
# We only read evdev events; the key is not grabbed, so normal shortcuts work.
import glob
import os
import select
import shutil
import struct
import subprocess
import sys
import time
import atexit

PIDFILE = os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/tmp"), "z93c-winkey.pid")

EV_KEY = 1
KEY_LEFTMETA = 125
KEY_RIGHTMETA = 126
META_KEYS = (KEY_LEFTMETA, KEY_RIGHTMETA)
EVENT_FMT = "<qqHHi"
EVENT_SIZE = struct.calcsize(EVENT_FMT)

LOG_DIR = os.path.join(os.environ.get("XDG_CACHE_HOME", os.path.expanduser("~/.cache")), "z93c-winkey")
LOG_FILE = os.path.join(LOG_DIR, "winkey.log")


def log(msg):
    try:
        os.makedirs(LOG_DIR, exist_ok=True)
        with open(LOG_FILE, "a", encoding="utf-8") as fh:
            fh.write("%s %s\n" % (time.strftime("%F %T"), msg))
    except OSError:
        pass


def show_desktop_toggle():
    env = os.environ.copy()
    env["LC_ALL"] = "C"
    env["LANG"] = "C"
    xprop = shutil.which("xprop") or "/usr/bin/xprop"
    wmctrl = shutil.which("wmctrl") or "/usr/bin/wmctrl"
    try:
        res = subprocess.run(
            [xprop, "-root", "_NET_SHOWING_DESKTOP"],
            capture_output=True, text=True, timeout=3, env=env,
        )
        shown = "= 1" in (res.stdout or "")
        action = "off" if shown else "on"
        subprocess.run(
            [wmctrl, "-k", action],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=3, env=env,
        )
        log("meta tap -> show desktop %s" % action)
    except Exception as exc:  # noqa: BLE001
        log("toggle failed: %s" % exc)


def open_devices():
    fds = {}
    for path in sorted(glob.glob("/dev/input/event*")):
        try:
            fds[os.open(path, os.O_RDONLY | os.O_NONBLOCK)] = path
        except OSError:
            continue
    return fds


def main():
    if "--toggle" in sys.argv:
        show_desktop_toggle()
        return 0
    try:
        with open(PIDFILE, "r", encoding="utf-8") as fh:
            old = int(fh.read().strip() or "0")
        if old > 1:
            os.kill(old, 0)
            return 0
    except (OSError, ValueError):
        pass
    try:
        with open(PIDFILE, "w", encoding="utf-8") as fh:
            fh.write(str(os.getpid()))
        atexit.register(lambda: os.path.exists(PIDFILE) and os.remove(PIDFILE))
    except OSError:
        pass
    os.makedirs(LOG_DIR, exist_ok=True)
    log("started")
    fds = open_devices()
    if not fds:
        log("no /dev/input/event* readable")
        return 1
    meta_down = None
    meta_used_as_modifier = False
    last_scan = 0.0
    while True:
        now = time.monotonic()
        if now - last_scan >= 1.0:
            last_scan = now
            for path in sorted(glob.glob("/dev/input/event*")):
                if path in fds.values():
                    continue
                try:
                    fds[os.open(path, os.O_RDONLY | os.O_NONBLOCK)] = path
                except OSError:
                    continue
        try:
            ready, _, _ = select.select(list(fds.keys()), [], [], 1.0)
        except (OSError, ValueError):
            for fd in list(fds.keys()):
                try:
                    os.close(fd)
                except OSError:
                    pass
            fds = open_devices()
            meta_down = None
            continue
        for fd in ready:
            try:
                data = os.read(fd, EVENT_SIZE * 64)
            except BlockingIOError:
                continue
            except OSError as exc:
                # A deleted/unplugged evdev node stays readable (POLLERR) and
                # read() fails with ENODEV forever; close it so the rescan can
                # reopen the replacement node instead of spinning at 100% CPU.
                log("evdev error on %s: %s (closing)" % (fds.get(fd, "?"), exc))
                try:
                    os.close(fd)
                except OSError:
                    pass
                fds.pop(fd, None)
                continue
            if not data:
                try:
                    os.close(fd)
                except OSError:
                    pass
                fds.pop(fd, None)
                continue
            for off in range(0, len(data) - EVENT_SIZE + 1, EVENT_SIZE):
                _sec, _usec, evtype, code, value = struct.unpack_from(EVENT_FMT, data, off)
                if evtype != EV_KEY:
                    continue
                if code in META_KEYS:
                    if value == 1:
                        meta_down = code
                        meta_used_as_modifier = False
                        log("meta press %d from %s" % (code, fds.get(fd, "?")))
                    elif value == 0 and meta_down == code:
                        log("meta release %d modifier=%s" % (code, meta_used_as_modifier))
                        if not meta_used_as_modifier:
                            show_desktop_toggle()
                        meta_down = None
                        meta_used_as_modifier = False
                elif value == 1 and meta_down is not None:
                    meta_used_as_modifier = True


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(0)
