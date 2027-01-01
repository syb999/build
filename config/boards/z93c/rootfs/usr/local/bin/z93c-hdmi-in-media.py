#!/usr/bin/env python3
"""Enable the media-controller links for Z93C HDMI-in (LT6911UXC -> rkisp).

Runs `media-ctl -p` on each /dev/mediaN until it finds the LT6911UXC entity,
enables links in that graph that are currently disabled, and prints the graph.
Intentionally conservative: only links in the media device containing LT6911
are touched.
"""
import glob
import re
import subprocess
import sys

def media_ctl(args):
    return subprocess.run(["media-ctl", "-d", args[0]] + args[1],
                          capture_output=True, text=True)

def main():
    if len(sys.argv) < 2:
        print("usage: z93c-hdmi-in-media.py /dev/videoN", file=sys.stderr)
        return 2
    if subprocess.run(["sh", "-c", "command -v media-ctl >/dev/null 2>&1"]).returncode != 0:
        print("media-ctl not installed")
        return 0
    for dev in sorted(glob.glob("/dev/media*")):
        r = media_ctl((dev, ["-p"]))
        if r.returncode != 0 or "lt6911" not in r.stdout.lower():
            if r.returncode != 0 and dev.endswith("media0"):
                print(r.stderr.strip())
            continue
        print(f"HDMI-IN media device: {dev}")
        print(r.stdout)
        # Link lines look like:
        #   - 'm00_b_LT6911UXC 1-002b':0 -> 'rockchip-mipi-csi2':0 [ENABLED]
        link_re = re.compile(r"'([^']+)':(\d+)\s*->\s*'([^']+)':(\d+)\s*\[([^\]]+)\]")
        # Enable links that form the LT6911/CSI/ISP path and are not enabled.
        for line in r.stdout.splitlines():
            m = link_re.search(line)
            if not m:
                continue
            src, spad, dst, dpat, flags = m.groups()
            low = (src + " " + dst).lower()
            if not any(k in low for k in ("lt6911", "csi", "rkisp", "mainpath", "isp")):
                continue
            if "ENABLED" in flags.upper():
                continue
            spec = f'"{src}":{spad} -> "{dst}":{dpat}[1]'
            rr = media_ctl((dev, ["-l", spec]))
            print(f"enable {spec}: rc={rr.returncode} {rr.stderr.strip()}")
        return 0
    print("no media device with LT6911UXC found")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
