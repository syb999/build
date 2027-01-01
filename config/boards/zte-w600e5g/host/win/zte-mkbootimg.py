#!/usr/bin/env python3
"""Build the W600E5G eMMC boot_a image on the card itself.

Usage: zte-mkbootimg.py BOOTFS_DIR OUT_IMG [CUSTOM_LOGO.bmp]

This is a byte-for-byte port of the host flasher's build_boot_a() so a
Windows-prepared card (which cannot write ext4 offline) can build boot_a
inside the running card system before installing to eMMC.
"""
import glob
import gzip
import hashlib
import os
import struct
import sys

BOOTIMG_SIZE = 167772160
RSCE_PAGE = 512
RSCE_HDR_SIZE = 0x200
RSCE_ENTRY_SIZE = 0x200
ZTE_LOGO_MAX = 8 * 1024 * 1024


def rd_le16(b, o):
    return b[o] | (b[o + 1] << 8)


def rd_le32(b, o):
    return b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24)


def put_le32(b, o, v):
    b[o:o + 4] = struct.pack('<I', v & 0xffffffff)


def validate_logo_bmp(b):
    if len(b) < 54 or b[:2] != b'BM':
        raise ValueError('not a BMP file')
    if len(b) > ZTE_LOGO_MAX:
        raise ValueError('BMP too large (max 8 MiB)')
    dib = rd_le32(b, 14)
    off = rd_le32(b, 10)
    w = struct.unpack_from('<i', b, 18)[0]
    h = struct.unpack_from('<i', b, 22)[0]
    ah = -h if h < 0 else h
    planes = rd_le16(b, 26)
    bpp = rd_le16(b, 28)
    comp = rd_le32(b, 30)
    if dib < 40 or off < 54 or off > len(b):
        raise ValueError('corrupt BMP header')
    if w != 1920 or ah != 1080:
        raise ValueError('BMP must be 1920x1080')
    if planes != 1 or bpp != 24:
        raise ValueError('BMP must be 24-bit RGB')
    if comp != 0:
        raise ValueError('BMP must be uncompressed BI_RGB')
    stride = (w * 3 + 3) & ~3
    if off + stride * ah > len(b):
        raise ValueError('truncated BMP pixel data')


def normalize_logo_bmp(b):
    b = bytearray(b)
    h = struct.unpack_from('<i', b, 22)[0]
    if h < 0:
        put_le32(b, 22, -h)
        return bytes(b)
    if h <= 0:
        return bytes(b)
    off = rd_le32(b, 10)
    w = struct.unpack_from('<i', b, 18)[0]
    stride = (w * 3 + 3) & ~3
    if off + stride * h > len(b):
        return bytes(b)
    data = b[off:]
    for y in range(h // 2):
        a = y * stride
        z = (h - 1 - y) * stride
        data[a:a + stride], data[z:z + stride] = data[z:z + stride], data[a:a + stride]
    b[off:] = data
    return bytes(b)


def load_logo(bootfs, logo_override):
    if logo_override and os.path.exists(logo_override):
        with open(logo_override, 'rb') as f:
            b = f.read()
        validate_logo_bmp(b)
        # The card copy is already normalized to vendor p17 layout
        # (height +1080, rows top-to-bottom); do not swap rows again.
        return b
    p = os.path.join(bootfs, 'zte-logo.bmp.gz')
    if not os.path.exists(p):
        return None
    with gzip.open(p, 'rb') as f:
        b = f.read()
    if not b:
        raise ValueError('empty built-in logo')
    validate_logo_bmp(b)
    return b


def load_raw_initrd(bootfs):
    g = sorted(glob.glob(os.path.join(bootfs, 'initrd.img-*')))
    if g:
        with open(g[0], 'rb') as f:
            b = f.read()
    else:
        with open(os.path.join(bootfs, 'uInitrd'), 'rb') as f:
            b = f.read()
        if len(b) >= 64 and b[:4] == b'\x27\x05\x19\x56':
            ih_size = struct.unpack_from('>I', b, 12)[0]
            skip = ih_size if 0 < ih_size < len(b) else 64
            b = b[skip:]
    if len(b) < 2 or b[:2] != b'\x1f\x8b':
        raise ValueError('uInitrd is not gzip')
    return b


def build_rsce(logo, dtb):
    if dtb[:4] != b'\xd0\x0d\xfe\xed':
        raise ValueError('kernel DTB is not a valid FDT')
    ents = [
        (b'rk-kernel.dtb', dtb),
        (b'rk3568-w600e5g#_saradc_ch1=853#_saradc_ch4=955.dtb', dtb),
        (b'logo.bmp', logo),
        (b'logo_kernel.bmp', logo),
    ]
    sec = 1 + len(ents)
    placed = []
    total = 0
    for name, data in ents:
        off = sec
        sec += (len(data) + RSCE_PAGE - 1) // RSCE_PAGE
        total = sec * RSCE_PAGE
        placed.append((name, data, off))
    if total > 16 * 1024 * 1024:
        raise ValueError('logo resource too large (>16 MiB)')
    buf = bytearray(total)
    buf[0:4] = b'RSCE'
    buf[8] = buf[9] = buf[10] = 1
    put_le32(buf, 12, len(ents))
    for i, (name, data, off) in enumerate(placed):
        e = RSCE_HDR_SIZE + i * RSCE_ENTRY_SIZE
        buf[e:e + 4] = b'ENTR'
        buf[e + 4:e + 4 + len(name)] = name
        put_le32(buf, e + 0x104, off)
        put_le32(buf, e + 0x108, len(data))
        pos = off * RSCE_PAGE
        buf[pos:pos + len(data)] = data
    return bytes(buf)


def pad_page(data, page=2048):
    rem = len(data) % page
    if rem:
        data += b'\0' * (page - rem)
    return data


def build_boot_a(bootfs, outpath, logo_override=None):
    with open(os.path.join(bootfs, 'Image'), 'rb') as f:
        kernel = f.read()
    ramdisk = load_raw_initrd(bootfs)
    with open(os.path.join(bootfs, 'dtb/rockchip/rk3568-zte-w600e5g.dtb'), 'rb') as f:
        dtb = f.read()
    logo = load_logo(bootfs, logo_override)
    second = build_rsce(logo, dtb) if logo else b''

    page = 2048
    base = 0x10000000
    kernel_addr = base + 0x00008000
    ramdisk_addr = base + 0x01000000
    tags_addr = base + 0x00000100
    dtb_addr = base + 0x01f00000
    cmdline = (b'root=/dev/mmcblk0p20 rootwait rootfstype=ext4 console=ttyS2,115200 '
               b'earlycon consoleblank=0 loglevel=7 cma=256M '
               b'panic=20 softlockup_panic=1 softlockup_all_cpu_backtrace=1 '
               b'hardlockup_all_cpu_backtrace=1 hung_task_panic=1 '
               b'rcupdate.rcu_cpu_stall_timeout=30 sysrq_always_enabled')
    os_version = 11 << 14
    os_patch_level = (21 << 4) | 7

    hdr = bytearray(2048)
    hdr[0:8] = b'ANDROID!'
    put_le32(hdr, 8, len(kernel))
    put_le32(hdr, 12, kernel_addr)
    put_le32(hdr, 16, len(ramdisk))
    put_le32(hdr, 20, ramdisk_addr)
    put_le32(hdr, 24, len(second))
    put_le32(hdr, 28, (base + 0x00f00000) if second else 0)
    put_le32(hdr, 32, tags_addr)
    put_le32(hdr, 36, page)
    put_le32(hdr, 40, 2)
    put_le32(hdr, 44, (os_version << 11) | os_patch_level)
    hdr[64:64 + min(len(cmdline), 511)] = cmdline[:511]

    sh = hashlib.sha1()
    sh.update(kernel)
    sh.update(struct.pack('<I', len(kernel)))
    sh.update(ramdisk)
    sh.update(struct.pack('<I', len(ramdisk)))
    if second:
        sh.update(second)
        sh.update(struct.pack('<I', len(second)))
    else:
        sh.update(struct.pack('<I', 0))
    sh.update(struct.pack('<I', 0))
    sh.update(dtb)
    sh.update(struct.pack('<I', len(dtb)))
    hdr[576:596] = sh.digest()

    put_le32(hdr, 1632, 0)
    hdr[1636:1644] = struct.pack('<Q', 0)
    put_le32(hdr, 1644, 1660)
    put_le32(hdr, 1648, len(dtb))
    hdr[1652:1660] = struct.pack('<Q', dtb_addr)

    os.makedirs(os.path.dirname(os.path.abspath(outpath)), exist_ok=True)
    with open(outpath, 'wb') as f:
        f.write(pad_page(bytes(hdr[0:1660]), page))
        f.write(pad_page(kernel, page))
        f.write(pad_page(ramdisk, page))
        if second:
            f.write(pad_page(second, page))
        f.write(pad_page(dtb, page))
        f.truncate(BOOTIMG_SIZE)
        f.flush()
        os.fsync(f.fileno())


def main():
    if len(sys.argv) < 3:
        print('usage: zte-mkbootimg.py BOOTFS_DIR OUT_IMG [CUSTOM_LOGO.bmp]', file=sys.stderr)
        return 2
    logo = sys.argv[3] if len(sys.argv) > 3 and sys.argv[3] else None
    try:
        build_boot_a(sys.argv[1], sys.argv[2], logo)
    except Exception as e:
        print('zte-mkbootimg: %s' % e, file=sys.stderr)
        return 1
    print('built %s (%d bytes)' % (sys.argv[2], BOOTIMG_SIZE))
    return 0


if __name__ == '__main__':
    sys.exit(main())
