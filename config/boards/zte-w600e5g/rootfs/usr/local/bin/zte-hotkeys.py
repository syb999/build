#!/usr/bin/python3
# ZTE W600E5G hotkey/function-key daemon (XFCE autostart).
#
# The ITE keyboard defaults to "media-first": pressing F2..F12 alone sends
# media/consumer codes, and holding Fn+F2..F12 sends plain KEY_F2..KEY_F12.
# Its Fn+Esc toggle is volatile (lost on power cycle), and the user wants the
# standard laptop layout as the permanent default:
#   - F2..F12 alone  -> ordinary F2..F12 keys for applications
#   - Fn+F2..F12     -> special functions (mute, volume, brightness, ...)
#
# We therefore grab the ITE Keyboard + Consumer Control evdev devices, create
# a uinput virtual keyboard, translate media-first codes to plain F-keys
# (forwarding all typing through the virtual keyboard), and consume raw
# Fn+KEY_F2..F12 codes as special actions instead of forwarding them.
#
# Raw code map in default mode (verified with ev capture):
#   F2=KEY_MUTE(e3), F3=KEY_VOLUMEDOWN(e3), F4=KEY_VOLUMEUP(e3),
#   F5=KEY_F5(e3, same with/without Fn), F6=KEY_GRAPHICSEDITOR(e2),
#   F7=KEY_BRIGHTNESSDOWN(e2), F8=KEY_BRIGHTNESSUP(e2),
#   F9=KEY_PRESENTATION(e2), F10=KEY_JOURNAL(e2), F11=KEY_VOICEMAIL(e2),
#   F12=KEY_SYSRQ(e3); right-of-F12 left=579(e2), right=577(e2)
#   Fn+F2..F12 (e3) = KEY_F2..KEY_F12 (codes 60..68,87,88)
import os, sys, time, select, struct, fcntl, subprocess, ctypes

# ---- uinput / evdev constants ----
UI_DEV_CREATE = 0x5501
UI_DEV_DESTROY = 0x5502
UI_DEV_SETUP = 0x405c5503
UI_SET_EVBIT = 0x40045564
UI_SET_KEYBIT = 0x40045565
EVIOCGRAB = 0x40044590
EV_SYN = 0
EV_KEY = 1
KEY_MAX = 767

class InputId(ctypes.Structure):
    _fields_ = [("bustype", ctypes.c_ushort), ("vendor", ctypes.c_ushort),
                ("product", ctypes.c_ushort), ("version", ctypes.c_ushort)]

class UinputSetup(ctypes.Structure):
    _fields_ = [("id", InputId), ("name", ctypes.c_char * 80),
                ("ff_effects_max", ctypes.c_uint)]

def find_ite_event_devices():
    # Event numbers change after USB rebind/reboot; find by input device name.
    kb = []
    cc = []
    base = "/sys/class/input"
    try:
        names = sorted(os.listdir(base))
    except OSError:
        return kb, cc
    for ent in names:
        if not ent.startswith("event"):
            continue
        try:
            nm = open(os.path.join(base, ent, "device", "name")).read().strip()
        except OSError:
            continue
        if "ITE" not in nm:
            continue
        p = os.path.join("/dev/input", ent)
        if nm.endswith("Keyboard"):
            kb.append(p)
        elif nm.endswith("Consumer Control"):
            cc.append(p)
    return kb, cc

# Linux input codes
KEY_MUTE = 113
KEY_VOLUMEDOWN = 114
KEY_VOLUMEUP = 115
KEY_SYSRQ = 99
KEY_BRIGHTNESSDOWN = 224
KEY_BRIGHTNESSUP = 225
KEY_GRAPHICSEDITOR = 424
KEY_PRESENTATION = 425
KEY_VOICEMAIL = 428
KEY_SCREEN_TOGGLE = 579
KEY_MIC_TOGGLE = 577
KEY_JOURNAL = 578
KEY_F5 = 63
# Windows/Meta keys: a standalone tap toggles "show desktop".
KEY_LEFTMETA = 125
KEY_RIGHTMETA = 126
META_KEYS = (KEY_LEFTMETA, KEY_RIGHTMETA)

# Default "media-first" raw code -> plain F-key code to forward to apps
DIRECT_TO_FKEY = {
    KEY_MUTE: 60,               # F2
    KEY_VOLUMEDOWN: 61,         # F3
    KEY_VOLUMEUP: 62,           # F4
    KEY_GRAPHICSEDITOR: 64,     # F6
    KEY_BRIGHTNESSDOWN: 65,     # F7
    KEY_BRIGHTNESSUP: 66,       # F8
    KEY_PRESENTATION: 67,       # F9
    KEY_JOURNAL: 68,            # F10
    KEY_VOICEMAIL: 87,          # F11
    KEY_SYSRQ: 88,              # F12
}

BL_DIR = "/sys/class/backlight/backlight"
STATE_DIR = os.path.join(os.environ.get("XDG_CACHE_HOME", os.path.expanduser("~/.cache")), "zte-hotkeys")
os.makedirs(STATE_DIR, exist_ok=True)

def log(msg):
    try:
        with open(os.path.join(STATE_DIR, "hotkeys.log"), "a") as f:
            f.write("%s %s\n" % (time.strftime("%F %T"), msg))
    except OSError:
        pass

def run(cmd, timeout=3):
    # pactl output is localized (e.g. "Mute: 是" under zh_CN); force the C
    # locale so state parsing ("yes"/"no") works reliably for mute/volume.
    env = os.environ.copy()
    env["LC_ALL"] = "C"
    env["LANG"] = "C"
    try:
        return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                              text=True, timeout=timeout, env=env)
    except Exception as e:
        log("run %r failed: %s" % (cmd, e))
        return None

def spawn(cmd):
    try:
        subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                         env=os.environ.copy())
    except Exception as e:
        log("spawn %r failed: %s" % (cmd, e))

def notify(summary, body="", icon="dialog-information", timeout=1800, hints=None, sync="zte-hotkey"):
    # NOTE: libnotify 0.7.9 notify-send has no -r/--replace-id option; use the
    # x-canonical-private-synchronous hint to replace the previous notification.
    cmd = ["notify-send", "-a", "ZTE热键", "-i", icon, "-t", str(timeout),
           "-h", "string:x-canonical-private-synchronous:%s" % sync]
    if hints:
        for h in hints:
            cmd += ["-h", h]
    cmd.append(summary)
    if body:
        cmd.append(body)
    spawn(cmd)

def sink_muted():
    r = run(["pactl", "get-sink-mute", "@DEFAULT_SINK@"])
    return r is not None and "yes" in r.stdout

def sink_volume_pct():
    r = run(["pactl", "get-sink-volume", "@DEFAULT_SINK@"])
    if r is not None:
        for tok in r.stdout.replace("/", " ").split():
            if tok.endswith("%"):
                try:
                    return int(tok[:-1])
                except ValueError:
                    pass
    return None

def volume_action(kind):
    if kind == "mute":
        run(["pactl", "set-sink-mute", "@DEFAULT_SINK@", "toggle"])
        muted = sink_muted()
        notify("已静音" if muted else "取消静音", "", "audio-volume-muted" if muted else "audio-volume-high", 1500, sync="zte-volume")
    else:
        cur = sink_volume_pct()
        if cur is None:
            cur = 100
        new = max(0, min(100, cur + (-5 if kind == "down" else 5)))
        run(["pactl", "set-sink-volume", "@DEFAULT_SINK@", "%d%%" % new])
        if kind == "up" and sink_muted():
            run(["pactl", "set-sink-mute", "@DEFAULT_SINK@", "0"])
        muted = sink_muted()
        icon = "audio-volume-muted" if muted else ("audio-volume-low" if new < 50 else "audio-volume-high")
        notify("音量 %d%%" % new, "已静音" if muted else "",
               icon, 1500, hints=["int:value:%d" % new], sync="zte-volume")

def brightness_action(delta):
    try:
        mx = int(open(os.path.join(BL_DIR, "max_brightness")).read().strip())
        cur = int(open(os.path.join(BL_DIR, "brightness")).read().strip())
        step = max(1, mx // 10)
        new = max(1, min(mx, cur + delta * step))
        try:
            with open(os.path.join(BL_DIR, "brightness"), "w") as f:
                f.write(str(new))
        except OSError:
            run(["xrandr", "--output", "eDP-1", "--brightness", "%.2f" % (new / float(mx))])
        notify("亮度 %d%%" % int(round(100.0 * new / mx)), "", "display-brightness", 1000)
    except Exception as e:
        log("brightness failed: %s" % e)

def battery_notify():
    base = "/sys/class/power_supply/sbs-0-000b"
    try:
        cap = open(base + "/capacity").read().strip()
        st = open(base + "/status").read().strip()
        cur = int(open(base + "/current_now").read().strip()) / 1000.0
        try:
            volt = int(open(base + "/voltage_now").read().strip()) / 1000.0 / 1000.0
        except Exception:
            volt = 0.0
        st_cn = {"Charging": "充电中", "Discharging": "放电中", "Full": "已充满",
                 "Not charging": "未充电"}.get(st, st)
        body = "%s  %.2fV  %+d mA" % (st_cn, volt, int(round(cur)))
        notify("电池电量 %s%%" % cap, body, "battery-good", 4000)
    except Exception as e:
        log("battery failed: %s" % e)
        notify("电池", "无法读取电池状态", "battery-missing", 2000)

def mic_toggle():
    run(["pactl", "set-source-mute", "@DEFAULT_SOURCE@", "toggle"])
    r = run(["pactl", "get-source-mute", "@DEFAULT_SOURCE@"])
    muted = r is not None and "yes" in r.stdout
    log("mic toggle -> muted=%s" % muted)
    notify("麦克风已关闭" if muted else "麦克风已打开", "", "microphone-sensitivity-muted" if muted else "audio-input-microphone", 1500)

def screen_toggle():
    spawn(["/usr/local/bin/zte-screen-toggle.sh"])

def screenshot():
    spawn(["/usr/local/bin/zte-screenshot.sh"])

def hdmi_toggle():
    spawn(["/usr/local/bin/zte-hdmi-toggle.sh"])

def show_desktop_toggle():
    """Windows/Meta key alone: toggle XFCE/xfwm4 show-desktop state."""
    wmctrl = "/usr/local/bin/wmctrl" if os.path.exists("/usr/local/bin/wmctrl") else "wmctrl"
    r = run(["xprop", "-root", "_NET_SHOWING_DESKTOP"])
    shown = bool(r and "= 1" in r.stdout)
    action = "off" if shown else "on"
    res = run([wmctrl, "-k", action])
    log("win key -> show desktop %s (rc=%s)" % (action, None if res is None else res.returncode))

# Fn+F2..F12 raw codes (KEY_F2..KEY_F12) and the two extra keys
FN_ACTIONS = {
    60: ("F2/mute", lambda: volume_action("mute")),
    61: ("F3/vol-down", lambda: volume_action("down")),
    62: ("F4/vol-up", lambda: volume_action("up")),
    64: ("F6/appfinder", lambda: spawn(["xfce4-appfinder", "--collapsed"])),
    65: ("F7/bright-down", lambda: brightness_action(-1)),
    66: ("F8/bright-up", lambda: brightness_action(+1)),
    67: ("F9/battery", battery_notify),
    68: ("F10/hdmi-toggle", hdmi_toggle),
    87: ("F11/settings", lambda: spawn(["xfce4-settings-manager"])),
    88: ("F12/screenshot", screenshot),
    KEY_SCREEN_TOGGLE: ("panel-toggle", screen_toggle),
    KEY_MIC_TOGGLE: ("mic-toggle", mic_toggle),
}

class VirtualKeyboard:
    def __init__(self):
        self.fd = os.open("/dev/uinput", os.O_WRONLY | os.O_NONBLOCK)
        for ev in (EV_SYN, EV_KEY):
            fcntl.ioctl(self.fd, UI_SET_EVBIT, ev)
        for code in range(1, KEY_MAX + 1):
            fcntl.ioctl(self.fd, UI_SET_KEYBIT, code)
        setup = UinputSetup()
        setup.id.bustype = 0x03   # BUS_USB
        setup.id.vendor = 0x048d   # ITE
        setup.id.product = 0x8910
        setup.id.version = 1
        setup.name = b"ZTE W600E5G Remapped Keyboard"
        setup.ff_effects_max = 0
        fcntl.ioctl(self.fd, UI_DEV_SETUP, bytes(setup))
        fcntl.ioctl(self.fd, UI_DEV_CREATE)
        time.sleep(0.2)

    def key(self, code, val):
        os.write(self.fd, struct.pack("<qqHHi", 0, 0, EV_KEY, code, val))

    def syn(self):
        os.write(self.fd, struct.pack("<qqHHi", 0, 0, EV_SYN, 0, 0))

    def close(self):
        try:
            fcntl.ioctl(self.fd, UI_DEV_DESTROY)
        except OSError:
            pass
        try:
            os.close(self.fd)
        except OSError:
            pass

def run_session(kb_path, cc_path, vk):
    fd_role = {}
    for role, path in (("keyboard", kb_path), ("consumer", cc_path)):
        fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
        try:
            fcntl.ioctl(fd, EVIOCGRAB, 1)
        except OSError as e:
            os.close(fd)
            log("grab %s (%s) failed: %s" % (role, path, e))
            return False
        fd_role[fd] = role
    log("grab started keyboard=%s consumer=%s (remap + uinput)" % (kb_path, cc_path))
    last = {}
    meta_down = False
    meta_used = False
    meta_code = None
    try:
        while True:
            r, _, _ = select.select(list(fd_role), [], [], 0.5)
            for fd in r:
                try:
                    data = os.read(fd, 24 * 64)
                except OSError:
                    data = b""
                if not data:
                    log("device %s closed/disconnected" % fd_role[fd])
                    return True
                for i in range(0, (len(data) // 24) * 24, 24):
                    sec, usec, typ, code, val = struct.unpack("<qqHHi", data[i:i + 24])
                    if typ == EV_KEY:
                        if code in META_KEYS:
                            # Buffer a standalone Windows/Meta press.  If it is
                            # released without another key, toggle show-desktop
                            # and do not forward it; if used as a modifier,
                            # forward the buffered Meta press first.
                            if val == 1:
                                if not meta_down:
                                    meta_down = True
                                    meta_used = False
                                    meta_code = code
                                else:
                                    meta_used = True
                                    vk.key(code, val)
                            elif val == 0:
                                if meta_down and code == meta_code:
                                    if not meta_used:
                                        log("win key alone (%d) -> show desktop" % code)
                                        try:
                                            show_desktop_toggle()
                                        except Exception as e:
                                            log("show desktop failed: %s" % e)
                                    else:
                                        vk.key(code, 0)
                                    meta_down = False
                                    meta_used = False
                                    meta_code = None
                                else:
                                    vk.key(code, val)
                            continue
                        if meta_down and not meta_used:
                            meta_used = True
                            vk.key(meta_code, 1)
                            vk.syn()
                        if code in DIRECT_TO_FKEY:
                            # F2..F12 pressed without Fn: deliver ordinary F-key
                            vk.key(DIRECT_TO_FKEY[code], val)
                        elif code in FN_ACTIONS:
                            # Fn+F2..F12: special action, do not pass to apps
                            if val == 1:
                                now = time.monotonic()
                                if now - last.get(code, 0) >= 0.25:
                                    last[code] = now
                                    name, fn = FN_ACTIONS[code]
                                    log("fn %s raw=%d (%s)" % (name, code, fd_role[fd]))
                                    try:
                                        fn()
                                    except Exception as e:
                                        log("handler %d failed: %s" % (code, e))
                        else:
                            # normal typing, arrows, modifiers, F5, F1, etc.
                            vk.key(code, val)
                    elif typ == EV_SYN and code == 0:
                        vk.syn()
    finally:
        for fd in list(fd_role):
            try:
                os.close(fd)  # releases EVIOCGRAB
            except OSError:
                pass
        log("grab ended")

def main():
    lock_path = os.path.join(STATE_DIR, "hotkeys.lock")
    lock = open(lock_path, "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        return 0
    log("starting daemon (uinput remap mode) display=%s" % os.environ.get("DISPLAY"))
    while True:
        kb, cc = find_ite_event_devices()
        if not kb or not cc:
            time.sleep(1)
            continue
        vk = None
        try:
            vk = VirtualKeyboard()
        except Exception as e:
            log("uinput create failed: %s" % e)
            time.sleep(1)
            continue
        try:
            run_session(kb[0], cc[0], vk)
        except Exception as e:
            log("session error: %s" % e)
        finally:
            vk.close()
        time.sleep(1)

if __name__ == "__main__":
    sys.exit(main())
