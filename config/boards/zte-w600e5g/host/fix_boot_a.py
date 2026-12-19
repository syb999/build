#!/usr/bin/env python3
"""Rebuild boot_a from the bad logo-only RSCE image, adding DTB entries.

Vendor U-Boot's resource_read_hwid_dtb() always reads the kernel DTB from the
Android boot image second stage when one is present.  The first logo-resource
build had only logo.bmp/logo_kernel.bmp, so U-Boot failed with:
    Failed to load DTB, ret=-19
    Failed to load android image
This script parses the existing boot_a, extracts kernel/ramdisk/DTB and the
original logo from the bad second stage, builds the corrected 4-entry RSCE
(dtb, hwid dtb, logo.bmp, logo_kernel.bmp), rebuilds the Android boot image
with a valid SHA-1 id, and writes a 160 MiB boot_a file.  It does NOT touch
any block device; the caller decides whether to dd it to boot_a.
"""
import hashlib
import os
import struct
import sys

PAGE = 2048
IMG_SIZE = 167772160
RSCE_HDR = 0x200
RSCE_ENT = 0x200


def u32(b, off):
    return struct.unpack_from("<I", b, off)[0]


def p32(b, off, v):
    struct.pack_into("<I", b, off, v)


def pad(n, a=PAGE):
    return (n + a - 1) // a * a


def parse_rsce(rsce):
    if rsce[:4] != b"RSCE":
        raise SystemExit("old second stage is not RSCE")
    n = u32(rsce, 12)
    out = {}
    for i in range(n):
        e = rsce[RSCE_HDR + i * RSCE_ENT:RSCE_HDR + (i + 1) * RSCE_ENT]
        if e[:4] != b"ENTR":
            raise SystemExit("bad RSCE entry")
        name = e[4:260].split(b"\0", 1)[0].decode("latin1")
        off, size = struct.unpack_from("<II", e, 0x104)
        out[name] = rsce[off * 512:off * 512 + size]
    return out


def build_rsce(dtb, logo):
    ents = [
        ("rk-kernel.dtb", dtb),
        ("rk3568-w600e5g#_saradc_ch1=853#_saradc_ch4=955.dtb", dtb),
        ("logo.bmp", logo),
        ("logo_kernel.bmp", logo),
    ]
    buf = bytearray(RSCE_HDR + len(ents) * RSCE_ENT)
    buf[0:4] = b"RSCE"
    buf[8:11] = b"\x01\x01\x01"
    p32(buf, 12, len(ents))
    sec = 1 + len(ents)
    for i, (name, data) in enumerate(ents):
        e = RSCE_HDR + i * RSCE_ENT
        buf[e:e + 4] = b"ENTR"
        nb = name.encode("latin1")
        buf[e + 4:e + 4 + len(nb)] = nb
        p32(buf, e + 0x104, sec)
        p32(buf, e + 0x108, len(data))
        end = sec * 512 + len(data)
        buf.extend(b"\0" * ((sec * 512 + pad(len(data), 512)) - len(buf)))
        buf[sec * 512:sec * 512 + len(data)] = data
        sec += pad(len(data), 512) // 512
    return bytes(buf)


def main():
    src = sys.argv[1] if len(sys.argv) > 1 else "/root/recovery/boot_a_armbian.img"
    dst = sys.argv[2] if len(sys.argv) > 2 else "/root/recovery/boot_a_fixed.img"
    with open(src, "rb") as f:
        hdr = bytearray(f.read(PAGE))
        if hdr[:8] != b"ANDROID!":
            raise SystemExit("boot_a is not an Android boot image")
        klen = u32(hdr, 8)
        rlen = u32(hdr, 16)
        old_slen = u32(hdr, 24)
        dlen = u32(hdr, 1648)
        koff = PAGE
        roff = koff + pad(klen)
        soff = roff + pad(rlen)
        doff = soff + pad(old_slen)
        f.seek(koff)
        kernel = f.read(klen)
        f.seek(roff)
        ramdisk = f.read(rlen)
        f.seek(soff)
        old_second = f.read(old_slen)
        f.seek(doff)
        dtb = f.read(dlen)
    if len(kernel) != klen or len(ramdisk) != rlen or len(dtb) != dlen:
        raise SystemExit("short read from boot_a")
    if dtb[:4] != b"\xd0\x0d\xfe\xed":
        raise SystemExit("extracted DTB is not a valid FDT")
    ents = parse_rsce(old_second)
    logo = ents.get("logo.bmp")
    if not logo or logo[:2] != b"BM":
        raise SystemExit("logo.bmp missing from old resource")
    new_second = build_rsce(dtb, logo)
    if len(new_second) > 16 * 1024 * 1024:
        raise SystemExit("new resource too large")
    p32(hdr, 24, len(new_second))
    p32(hdr, 28, 0x10F00000)
    # recompute boot image SHA-1 id exactly like mkbootimg
    h = hashlib.sha1()
    for blob in (kernel, ramdisk, new_second):
        h.update(blob)
        h.update(struct.pack("<I", len(blob)))
    h.update(struct.pack("<I", 0))  # recovery_dtbo size = 0
    h.update(dtb)
    h.update(struct.pack("<I", len(dtb)))
    hdr[576:596] = h.digest()
    with open(dst, "wb") as o:
        o.write(hdr)
        o.write(b"\0" * (pad(len(hdr)) - len(hdr)))
        for blob in (kernel, ramdisk, new_second, dtb):
            o.write(blob)
            o.write(b"\0" * (pad(len(blob)) - len(blob)))
        o.truncate(IMG_SIZE)
    print(f"OK: {dst} size={os.path.getsize(dst)} second={len(new_second)} "
          f"entries={len(ents)} kernel={klen} ramdisk={rlen} dtb={dlen}")


if __name__ == "__main__":
    main()
