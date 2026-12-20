#!/usr/bin/env python3
"""Patch Armbian first-login timezone selection for the ZTE W600E5G image.

Armbian's armbian-firstlogin calls `tzselect` when geolocation is unavailable.
For China, tzselect offers both Beijing Time (Asia/Shanghai) and Xinjiang Time
(Asia/Urumqi), which confuses the setup wizard.  Preset China Standard Time
(Asia/Shanghai) directly instead of asking.
"""
import sys
from pathlib import Path

OLD = "TZDATA=$(tzselect | tail -1)"
NEW = "TZDATA=Asia/Shanghai  # ZTE W600E5G: fixed China Standard Time (no Beijing/Xinjiang prompt)"

def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} SDCARD", file=sys.stderr)
        return 2
    p = Path(sys.argv[1]) / "usr/lib/armbian/armbian-firstlogin"
    if not p.is_file():
        print(f"error: missing {p}", file=sys.stderr)
        return 1
    s = p.read_text()
    if NEW in s:
        print(f"already patched: {p}")
        return 0
    if OLD not in s:
        print(f"error: pattern not found in {p}: {OLD}", file=sys.stderr)
        return 1
    s2 = s.replace(OLD, NEW, 1)
    p.write_text(s2)
    p.chmod(0o755)
    print(f"patched {p}: {OLD} -> {NEW}")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
