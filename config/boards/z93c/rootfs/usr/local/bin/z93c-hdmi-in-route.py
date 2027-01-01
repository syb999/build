#!/usr/bin/env python3
"""Z93C HDMI-IN auto preview daemon (runs as the desktop user in XFCE).

The second HDMI port is capture-only: LT6911UXC -> MIPI CSI-2 -> rkisp.
The LT6911UXC driver exposes V4L2_CID_DV_RX_POWER_PRESENT on its subdev
(5V present from the HDMI source).  Poll it over /dev/v4l-subdev*:
  - source plugged in  -> enable media links, start a fullscreen preview
  - source unplugged   -> kill preview immediately; XFCE desktop returns

No v4l2-ctl dependency: the control is read with a direct VIDIOC_G_CTRL ioctl.
"""
import errno
import fcntl
import os
import signal
import struct
import subprocess
import sys
import threading
import time

RUNDIR = os.environ.get("XDG_RUNTIME_DIR", "/tmp")
PIDFILE = os.path.join(RUNDIR, "z93c-hdmi-in.pid")
LOCKFILE = os.path.join(RUNDIR, "z93c-hdmi-in-route.pid")
LOG = os.path.join(RUNDIR, "z93c-hdmi-in-route.log")
PREVIEW_LOG = os.path.join(RUNDIR, "z93c-hdmi-in.log")
MEDIA_HELPER = "/usr/local/bin/z93c-hdmi-in-media.py"
PREVIEW_TITLE = "Z93C_HDMI-IN"

# V4L2_CID_DV_RX_POWER_PRESENT = V4L2_CID_DV_CLASS_BASE + 100
V4L2_CID_DV_RX_POWER_PRESENT = (0x00A00000 | 0x900) + 100


def _ioc(direction, typ, nr, size):
    return (direction << 30) | (size << 16) | (ord(typ) << 8) | nr


# _IOWR('V', 27, struct v4l2_control); struct is two __u32/s32 = 8 bytes
VIDIOC_G_CTRL = _ioc(3, "V", 27, 8)


def log(msg):
    try:
        with open(LOG, "a", encoding="utf-8", errors="ignore") as f:
            f.write("%s %s\n" % (time.strftime("%H:%M:%S"), msg))
    except OSError:
        pass


def find_video_device():
    """Return the rkisp mainpath /dev/videoN for HDMI-IN, or None."""
    candidates = []
    for ent in sorted(os.listdir("/sys/class/video4linux")):
        if not ent.startswith("video"):
            continue
        try:
            with open("/sys/class/video4linux/%s/name" % ent,
                      encoding="utf-8", errors="ignore") as f:
                name = f.read().strip().lower()
        except OSError:
            continue
        dev = "/dev/" + ent
        if not os.path.exists(dev):
            continue
        if "rkisp" in name and ("mainpath" in name or "main-path" in name
                                or "main_path" in name):
            return dev
        if "rkisp" in name:
            candidates.append(dev)
    return candidates[0] if candidates else None


class SignalReader:
    """Find the LT6911UXC subdev and read its HDMI RX 5V-present control."""
    def __init__(self):
        self.path = None
        self.fd = None

    def close(self):
        if self.fd is not None:
            try:
                os.close(self.fd)
            except OSError:
                pass
        self.fd = None
        self.path = None

    def _open(self):
        self.close()
        for n in range(0, 32):
            path = "/dev/v4l-subdev%d" % n
            if not os.path.exists(path):
                continue
            # Several rkisp/CSI subdevs expose the same control class through
            # the V4L2 core; only the LT6911UXC node reflects real HDMI 5V.
            try:
                with open("/sys/class/video4linux/v4l-subdev%d/name" % n,
                          encoding="utf-8", errors="ignore") as nf:
                    sname = nf.read().strip().lower()
            except OSError:
                sname = ""
            if "lt6911" not in sname:
                continue
            fd = None
            for flags in (os.O_RDWR | os.O_NONBLOCK, os.O_RDONLY | os.O_NONBLOCK):
                try:
                    fd = os.open(path, flags)
                    break
                except OSError:
                    continue
            if fd is None:
                continue
            buf = bytearray(struct.pack("=Ii", V4L2_CID_DV_RX_POWER_PRESENT, 0))
            try:
                # mutate_flag=True fills buf in place; the return value is 0,
                # not the control struct.
                fcntl.ioctl(fd, VIDIOC_G_CTRL, buf, True)
                _cid, val = struct.unpack("=Ii", buf)
            except OSError:
                try:
                    os.close(fd)
                except OSError:
                    pass
                continue
            self.path = path
            self.fd = fd
            log("found LT6911UXC subdev %s (power_present=%d)" % (path, val))
            return val

    def read(self):
        if self.fd is None:
            val = self._open()
            if self.fd is None:
                return None
            return 1 if val else 0
        buf = bytearray(struct.pack("=Ii", V4L2_CID_DV_RX_POWER_PRESENT, 0))
        try:
            fcntl.ioctl(self.fd, VIDIOC_G_CTRL, buf, True)
            _cid, val = struct.unpack("=Ii", buf)
            return 1 if val else 0
        except OSError:
            # Subdev disappeared or driver rebound: rescan next time.
            self.close()
            return None


class Preview:
    def __init__(self):
        self.proc = None
        self.video = None
        self.commands = None
        self.next_index = 0

    def _kill_pidfile(self):
        try:
            with open(PIDFILE, encoding="utf-8", errors="ignore") as f:
                pid = int(f.read().strip())
        except (OSError, ValueError):
            pid = None
        if pid:
            self._terminate_pid(pid)
        try:
            os.unlink(PIDFILE)
        except OSError:
            pass

    @staticmethod
    def _terminate_pid(pid):
        if pid <= 1 or pid == os.getpgrp() or pid == os.getpid():
            return
        for sig, wait in ((signal.SIGTERM, 0.12), (signal.SIGKILL, 0.05)):
            try:
                os.killpg(pid, sig)
            except OSError:
                try:
                    os.kill(pid, sig)
                except OSError:
                    return
            deadline = time.monotonic() + wait
            while time.monotonic() < deadline:
                try:
                    os.kill(pid, 0)
                except OSError:
                    return
                time.sleep(0.01)

    def stop(self):
        # Kill our own preview and any preview started manually by z93c-hdmi-in.sh.
        if self.proc is not None and self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
            except OSError:
                try:
                    self.proc.terminate()
                except OSError:
                    pass
        self._kill_pidfile()
        if self.proc is not None:
            if self.proc.poll() is None:
                try:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                except OSError:
                    pass
            try:
                self.proc.wait(timeout=0.2)
            except subprocess.TimeoutExpired:
                pass
            self.proc = None
        self.video = None

    def _apply_wmctrl(self):
        # ffplay -fs already asks the WM for fullscreen; reinforce "above" so
        # the XFCE panel cannot cover the captured frame.  Fall back to the
        # preview PID (GStreamer/VLC fallback windows) if the title differs.
        env = os.environ.copy()
        env.setdefault("DISPLAY", ":0")
        pid = str(self.proc.pid) if self.proc is not None else None
        for _ in range(12):
            time.sleep(0.12)
            try:
                r = subprocess.run(["wmctrl", "-lp"], capture_output=True,
                                   text=True, timeout=1.0, env=env)
            except (OSError, subprocess.SubprocessError):
                return
            for line in r.stdout.splitlines():
                parts = line.split()
                if not parts:
                    continue
                wid = parts[0]
                if PREVIEW_TITLE in line or (pid and len(parts) > 2 and parts[2] == pid):
                    try:
                        subprocess.run(["wmctrl", "-i", "-r", wid, "-b",
                                        "add,fullscreen,above"],
                                       capture_output=True, timeout=1.5, env=env)
                    except (OSError, subprocess.SubprocessError):
                        pass
                    return

    def _build_commands(self, video):
        cmds = []
        if subprocess.run(["sh", "-c", "command -v ffplay >/dev/null 2>&1"]).returncode == 0:
            cmds.append(["ffplay", "-fs", "-noborder", "-hide_banner",
                         "-loglevel", "error", "-an", "-sn",
                         "-window_title", PREVIEW_TITLE,
                         "-f", "v4l2", "-i", video])
        if subprocess.run(["sh", "-c", "command -v gst-launch-1.0 >/dev/null 2>&1"]).returncode == 0:
            cmds.append(["gst-launch-1.0", "-q", "v4l2src", "device=" + video,
                         "!", "videoconvert", "!", "videoscale", "!",
                         "video/x-raw,width=1920,height=1080", "!",
                         "xvimagesink", "force-aspect-ratio=true", "sync=false"])
        if subprocess.run(["sh", "-c", "command -v cvlc >/dev/null 2>&1"]).returncode == 0:
            cmds.append(["cvlc", "--fullscreen", "--no-video-title-show", "--quiet",
                         "v4l2://" + video])
        return cmds

    def start(self):
        if self.proc is not None and self.proc.poll() is None:
            return True
        self.stop()  # clear stale/manual preview
        video = find_video_device()
        if not video:
            log("no rkisp mainpath video device found")
            return False
        if os.path.exists(MEDIA_HELPER):
            try:
                with open(os.path.join(RUNDIR, "z93c-hdmi-in-media.log"),
                          "ab") as mlog:
                    subprocess.run([sys.executable, MEDIA_HELPER, video],
                                   stdout=mlog, stderr=subprocess.STDOUT,
                                   timeout=8)
            except (OSError, subprocess.SubprocessError) as e:
                log("media helper failed: %s" % e)
        env = os.environ.copy()
        env.setdefault("DISPLAY", ":0")
        logf = open(PREVIEW_LOG, "ab")
        if not self.commands or self.video != video:
            self.commands = self._build_commands(video)
            self.video = video
            self.next_index = 0
        if not self.commands:
            logf.close()
            log("no preview player available (ffplay/gstreamer/vlc)")
            return False
        # Rotate through available players if one exits immediately.
        idx = self.next_index % len(self.commands)
        self.next_index = (idx + 1) % len(self.commands)
        cmd = self.commands[idx]
        try:
            self.proc = subprocess.Popen(cmd, stdout=logf, stderr=subprocess.STDOUT,
                                         stdin=subprocess.DEVNULL,
                                         env=env, start_new_session=True)
        except OSError as e:
            logf.close()
            log("failed to start preview: %s" % e)
            return False
        try:
            with open(PIDFILE, "w", encoding="utf-8") as f:
                f.write(str(self.proc.pid))
        except OSError:
            pass
        self.video = video
        log("started preview pid=%d dev=%s cmd=%s" % (self.proc.pid, video, cmd[0]))
        threading.Thread(target=self._apply_wmctrl, daemon=True).start()
        return True


def main():
    # Prevent two daemons in the same user session.
    try:
        os.makedirs(RUNDIR, exist_ok=True)
        lockfd = os.open(LOCKFILE, os.O_RDWR | os.O_CREAT, 0o644)
    except OSError:
        lockfd = None
    if lockfd is not None:
        try:
            fcntl.flock(lockfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            os.ftruncate(lockfd, 0)
            os.write(lockfd, str(os.getpid()).encode())
        except OSError:
            os.close(lockfd)
            return 0

    stop = {"flag": False}

    def on_signal(_signum, _frame):
        stop["flag"] = True

    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGHUP, on_signal)

    reader = SignalReader()
    preview = Preview()
    high_count = 0
    active = False
    last_state = None
    next_retry = 0.0
    log("daemon started uid=%d display=%s" % (os.getuid(), os.environ.get("DISPLAY", "")))
    try:
        while not stop["flag"]:
            val = reader.read()
            if val is None:
                # LT6911 subdev not present yet (or driver rebound): drop preview.
                if active:
                    preview.stop()
                    active = False
                    log("signal reader lost; stopped preview")
                high_count = 0
                time.sleep(0.4)
                continue
            if val != last_state:
                log("HDMI-IN 5V present -> %d" % val)
                last_state = val
            if val == 0:
                high_count = 0
                if active or preview.proc is not None:
                    preview.stop()
                    active = False
                    log("HDMI-IN unplugged; preview stopped")
                time.sleep(0.12)
                continue
            # val == 1: require two consecutive high samples before starting
            high_count += 1
            if not active:
                if preview.proc is not None and preview.proc.poll() is not None:
                    preview.proc = None
                if high_count >= 2 and time.monotonic() >= next_retry:
                    if preview.start():
                        active = True
                    else:
                        next_retry = time.monotonic() + 1.5
                time.sleep(0.12)
            else:
                # If the player exited while the source is still connected,
                # retry after a short pause (e.g. capture not ready yet).
                if preview.proc is not None and preview.proc.poll() is not None:
                    log("preview exited rc=%s while 5V present; retry soon"
                        % preview.proc.returncode)
                    preview.proc = None
                    active = False
                    high_count = 0
                    next_retry = time.monotonic() + 1.5
                time.sleep(0.12)
    finally:
        preview.stop()
        reader.close()
        log("daemon exiting")
        if lockfd is not None:
            try:
                os.close(lockfd)
            except OSError:
                pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
