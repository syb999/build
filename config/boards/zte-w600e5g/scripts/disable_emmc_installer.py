#!/usr/bin/env python3
"""Disable armbian-config/armbian-install eMMC install on ZTE W600E5G.

The vendor U-Boot/boot chain must stay intact on this board; the generic
Armbian installer would wipe the eMMC GPT and write an unvalidated Armbian
U-Boot.  Replace the CLI entrypoints with a warning stub, remove the
Storage install/flash menu jobs, and add runtime guards to the Python-ish
shell module functions in /usr/lib/armbian-config.

Usage: disable_emmc_installer.py <sdcard-root>
"""
import json
import os
import re
import stat
import sys


STUB = """#!/bin/sh
echo "W600E5G: eMMC/internal install via armbian-install is disabled in this firmware." >&2
echo "The vendor boot chain is preserved; use the validated userdata(p20)+boot_a procedure." >&2
exit 1
"""

REMOVE_JOB_IDS = {"STO001", "FLASH1", "FLASH2"}
GUARD_MARKER = "W600E5G eMMC install disabled"


def die(msg):
    sys.stderr.write("disable_emmc_installer: %s\n" % msg)
    raise SystemExit(1)


def strip_jobs(node, removed):
    if isinstance(node, dict):
        sub = node.get("sub")
        if isinstance(sub, list):
            kept = []
            for item in sub:
                if isinstance(item, dict) and item.get("id") in REMOVE_JOB_IDS:
                    removed.append(item.get("id"))
                    continue
                kept.append(item)
                strip_jobs(item, removed)
            node["sub"] = kept
        else:
            for value in node.values():
                strip_jobs(value, removed)
    elif isinstance(node, list):
        for value in node:
            strip_jobs(value, removed)


def add_guard(path, signature, removed):
    if not os.path.isfile(path):
        die("missing %s" % path)
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    if GUARD_MARKER in text:
        return
    pattern = re.compile(r"^" + re.escape(signature) + r"[ \t]*\r?\n", re.M)
    m = pattern.search(text)
    if not m:
        die("function %r not found in %s" % (signature, path))
    insertion = (
        m.group(0)
        + "\t# W600E5G eMMC install disabled: keep vendor boot chain intact.\n"
        + "\tprintf '%s\\n' \"W600E5G: eMMC/internal install is disabled in this firmware.\" >&2\n"
        + "\treturn 1\n"
    )
    text = text[: m.start()] + insertion + text[m.end():]
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    removed.append("guard:" + os.path.basename(path))


def main():
    if len(sys.argv) != 2:
        die("usage: disable_emmc_installer.py <sdcard-root>")
    root = sys.argv[1]
    if not os.path.isdir(root):
        die("not a directory: %s" % root)

    # 1. Replace armbian-install and its nand-sata-install symlink with a stub.
    bin_dir = os.path.join(root, "usr/bin")
    os.makedirs(bin_dir, exist_ok=True)
    stub_path = os.path.join(bin_dir, "armbian-install")
    with open(stub_path, "w", encoding="utf-8") as f:
        f.write(STUB)
    os.chmod(stub_path, 0o755)
    link_path = os.path.join(bin_dir, "nand-sata-install")
    if os.path.lexists(link_path):
        os.unlink(link_path)
    os.symlink("armbian-install", link_path)

    # 2. Remove the Storage -> Install / Download-and-flash menu jobs.
    jobs_path = os.path.join(root, "usr/lib/armbian-config/config.jobs.json")
    removed = []
    if os.path.isfile(jobs_path):
        with open(jobs_path, "r", encoding="utf-8") as f:
            data = json.load(f)
        strip_jobs(data, removed)
        # Make the remaining Storage menu description accurate.
        def fix_desc(node):
            if isinstance(node, dict):
                if node.get("id") == "Storage" and isinstance(node.get("description"), str):
                    node["description"] = "ZFS, NFS, read-only rootfs (internal install disabled)"
                for v in node.values():
                    fix_desc(v)
            elif isinstance(node, list):
                for v in node:
                    fix_desc(v)
        fix_desc(data)
        with open(jobs_path, "w", encoding="utf-8") as f:
            json.dump(data, f, indent=4, ensure_ascii=False)
            f.write("\n")
        leftover = []
        def collect_ids(node):
            if isinstance(node, dict):
                if node.get("id") in REMOVE_JOB_IDS:
                    left.append(node.get("id"))
                for v in node.values():
                    collect_ids(v)
            elif isinstance(node, list):
                for v in node:
                    collect_ids(v)
        left = []
        collect_ids(data)
        if left:
            die("installer jobs still present: %r" % left)
    else:
        # Older armbian-config layouts may not have the JSON menu; the CLI
        # stub + legacy guards below still apply.
        pass

    # 3. Guard the module functions themselves (incl. direct CLI / --api).
    cfg_dir = os.path.join(root, "usr/lib/armbian-config")
    add_guard(
        os.path.join(cfg_dir, "config.system.sh"),
        "module_partitioner() {",
        removed,
    )
    add_guard(
        os.path.join(cfg_dir, "config.software.sh"),
        "function module_images () {",
        removed,
    )
    add_guard(
        os.path.join(cfg_dir, "config.functions.sh"),
        "module_install_engine() {",
        removed,
    )

    # 4. Sanity checks.
    with open(stub_path, "r", encoding="utf-8") as f:
        if "disabled" not in f.read():
            die("stub was not written correctly")
    if os.path.isfile(jobs_path):
        with open(jobs_path, "r", encoding="utf-8") as f:
            json.load(f)  # valid JSON
    print("disabled armbian eMMC installer: %s" % ", ".join(removed))


if __name__ == "__main__":
    main()
