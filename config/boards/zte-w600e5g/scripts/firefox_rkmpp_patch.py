#!/usr/bin/env python3
"""Patch PPA FFmpeg 4.4 libavcodec58 so Firefox can use RKMPP hardware decode.

Firefox 149's FFmpegDataDecoder::FindSoftwareAVCodec() deliberately skips
codecs carrying AV_CODEC_CAP_HARDWARE, while its custom planar get_buffer2
is incompatible with the rkmpp copy-back decoder. This makes Firefox pick
h264_rkmpp/hevc_rkmpp/vp9_rkmpp, which output ordinary YUV420P frames.

The distro software codecs also get AV_CODEC_CAP_HARDWARE set so Firefox
never selects them instead of the rkmpp ones. VLC is unaffected.
"""
import struct
import sys

AV_CODEC_CAP_HARDWARE = 1 << 18
SW_IDS = {"h264": 27, "hevc": 173, "vp9": 167, "vp8": 139, "av1": 32797}
RKMPP_NAMES = (
    "h264_rkmpp", "hevc_rkmpp", "vp9_rkmpp", "vp8_rkmpp", "av1_rkmpp",
    "h263_rkmpp", "mpeg1_rkmpp", "mpeg2_rkmpp", "mpeg4_rkmpp",
)

if len(sys.argv) != 2:
    sys.exit("usage: firefox_rkmpp_patch.py /path/to/libavcodec.so.58.134.100")
path = sys.argv[1]
data = bytearray(open(path, "rb").read())
if data[:5] != b"\x7fELF\x02" or data[5] != 1:
    sys.exit("not a little-endian ELF64 file: " + path)

e_phoff = struct.unpack_from("<Q", data, 0x20)[0]
e_phentsize = struct.unpack_from("<H", data, 0x36)[0]
e_phnum = struct.unpack_from("<H", data, 0x38)[0]
segs = []
for i in range(e_phnum):
    off = e_phoff + i * e_phentsize
    p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = \
        struct.unpack_from("<IIQQQQQQ", data, off)
    if p_type == 1:
        segs.append((p_offset, p_offset + p_filesz, p_vaddr))


def v2o(v):
    for o0, o1, va in segs:
        if va <= v < va + (o1 - o0):
            return o0 + (v - va)
    return None


def o2v(o):
    for o0, o1, va in segs:
        if o0 <= o < o1:
            return va + (o - o0)
    return None


def find_symbol(name):
    """Return virtual addresses of the exact NUL-terminated string."""
    idx = 0
    out = []
    needle = name.encode() + b"\x00"
    while True:
        p = data.find(needle, idx)
        if p < 0:
            break
        if p == 0 or data[p - 1] == 0:
            out.append(o2v(p))
        idx = p + 1
    return [x for x in out if x is not None]


seen_hw = 0
seen_sw = 0
patched = 0

for name in RKMPP_NAMES:
    for sv in find_symbol(name):
        needle = struct.pack("<Q", sv)
        pos = 0
        while True:
            pos = data.find(needle, pos)
            if pos < 0:
                break
            if pos + 32 <= len(data):
                ln_ptr = struct.unpack_from("<Q", data, pos + 8)[0]
                typ, cid, caps = struct.unpack_from("<iii", data, pos + 16)
                lno = v2o(ln_ptr)
                if typ == 0 and lno is not None and 0x20 <= data[lno] < 0x7f:
                    seen_hw += 1
                    newcaps = caps & ~AV_CODEC_CAP_HARDWARE
                    if newcaps != caps:
                        struct.pack_into("<i", data, pos + 24, newcaps)
                        print("%s id=%d caps %#x -> %#x" % (name, cid, caps, newcaps))
                        patched += 1
            pos += 1

for name, expect_id in SW_IDS.items():
    for sv in find_symbol(name):
        needle = struct.pack("<Q", sv)
        pos = 0
        while True:
            pos = data.find(needle, pos)
            if pos < 0:
                break
            if pos + 32 <= len(data):
                ln_ptr = struct.unpack_from("<Q", data, pos + 8)[0]
                typ, cid, caps = struct.unpack_from("<iii", data, pos + 16)
                lno = v2o(ln_ptr)
                if typ == 0 and cid == expect_id and lno is not None and 0x20 <= data[lno] < 0x7f:
                    seen_sw += 1
                    newcaps = caps | AV_CODEC_CAP_HARDWARE
                    if newcaps != caps:
                        struct.pack_into("<i", data, pos + 24, newcaps)
                        print("%s id=%d caps %#x -> %#x" % (name, cid, caps, newcaps))
                        patched += 1
            pos += 1

print("rkmpp codecs seen=%d, software codecs seen=%d, patched=%d" % (seen_hw, seen_sw, patched))
if seen_hw < 3 or seen_sw < 3:
    sys.exit("expected rkmpp and software codecs were not found; refusing to modify %s" % path)
open(path, "wb").write(data)
