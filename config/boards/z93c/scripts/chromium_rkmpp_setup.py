#!/usr/bin/env python3
"""Configure pinned Chromium 126 for ZTE W600E5G (software video decode).

Chromium's rkmpp V4L2 path requires an Ozone Wayland session for its Y_UV
SharedImage frame converter; XFCE runs on X11, so this board ships only the
software-decode entry.  The package is pinned so it cannot auto-upgrade.

Usage: chromium_rkmpp_setup.py <sdcard-root>
"""
import os
import stat
import sys


VERSION = "126.0.6478.182-1~deb12u1+rkmpp~j"

DEFAULT_FLAGS = """# ZTE W600E5G Chromium defaults (X11/XFCE; software video decode, pinned 126)
export CHROMIUM_FLAGS="$CHROMIUM_FLAGS --disable-accelerated-video-decode"
export CHROMIUM_FLAGS="$CHROMIUM_FLAGS --enable-gpu-rasterization --ignore-gpu-blocklist"
export CHROMIUM_FLAGS="$CHROMIUM_FLAGS --no-default-browser-check --disable-pings --media-router=0"
export CHROMIUM_FLAGS="$CHROMIUM_FLAGS --disable-component-update"
export CHROMIUM_FLAGS="$CHROMIUM_FLAGS --ozone-platform=x11"
"""

PIN = f"""Package: chromium chromium-common chromium-sandbox
Pin: version {VERSION}
Pin-Priority: 1001

Package: chromium chromium-common chromium-sandbox
Pin: release *
Pin-Priority: -1
"""


def die(msg):
    sys.stderr.write("chromium_rkmpp_setup: %s\n" % msg)
    raise SystemExit(1)


def read(path):
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        return f.read()


def write(path, text, mode=None):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    if mode is not None:
        os.chmod(path, mode)


def patch_desktop(path):
    text = read(path)
    out = []
    saw_name = False
    saw_exec = False
    for line in text.splitlines():
        if line.startswith("Name["):
            continue
        if line.startswith("Name="):
            out.append("Name=Chromium（普通·软解）")
            saw_name = True
        elif line.startswith("Exec="):
            out.append("Exec=/usr/local/bin/chromium-soft %U")
            saw_exec = True
        else:
            out.append(line)
    if not saw_name or not saw_exec:
        die("unexpected chromium.desktop contents (missing Name/Exec)")
    write(path, "\n".join(out) + "\n", 0o644)


def main():
    if len(sys.argv) != 2:
        die("usage: chromium_rkmpp_setup.py <sdcard-root>")
    root = sys.argv[1]
    if not os.path.isdir(root):
        die("not a directory: %s" % root)

    for rel in (
        "usr/bin/chromium",
        "usr/lib/chromium/chromium",
        "etc/chromium.d/default-flags",
        "usr/share/applications/chromium.desktop",
        "usr/local/bin/chromium-soft",
    ):
        if not os.path.exists(os.path.join(root, rel)):
            die("missing %s" % rel)

    write(os.path.join(root, "etc/chromium.d/default-flags"), DEFAULT_FLAGS, 0o644)
    patch_desktop(os.path.join(root, "usr/share/applications/chromium.desktop"))
    write(
        os.path.join(root, "etc/apt/preferences.d/99-zte-chromium-pin"),
        PIN,
        0o644,
    )
    p = os.path.join(root, "usr/local/bin/chromium-soft")
    if not (os.stat(p).st_mode & stat.S_IXUSR):
        die("not executable: usr/local/bin/chromium-soft")

    # Remove the old hardware-launcher entry if this is a re-run/live update.
    for rel in (
        "usr/local/bin/chromium-rkmpp",
        "usr/share/applications/chromium-rkmpp.desktop",
    ):
        fp = os.path.join(root, rel)
        if os.path.lexists(fp):
            os.unlink(fp)
    if VERSION not in read(os.path.join(root, "etc/apt/preferences.d/99-zte-chromium-pin")):
        die("chromium pin was not written")
    desk = read(os.path.join(root, "usr/share/applications/chromium.desktop"))
    if "Name=Chromium（普通·软解）" not in desk or "/usr/local/bin/chromium-soft" not in desk:
        die("normal chromium.desktop was not patched")
    print("Chromium %s configured (pinned, software decode only)" % VERSION)


if __name__ == "__main__":
    main()
