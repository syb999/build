#include "initrd_patch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

typedef struct { uint8_t *p; size_t len, cap; } Buf;

static int b_reserve(Buf *b, size_t extra) {
    if (b->len + extra <= b->cap) return 0;
    size_t ncap = b->cap ? b->cap : 4096;
    while (ncap < b->len + extra) ncap *= 2;
    uint8_t *np = (uint8_t *)realloc(b->p, ncap);
    if (!np) return -1;
    b->p = np; b->cap = ncap;
    return 0;
}
static int b_append(Buf *b, const void *data, size_t len) {
    if (b_reserve(b, len) != 0) return -1;
    memcpy(b->p + b->len, data, len);
    b->len += len;
    return 0;
}
static int b_zero(Buf *b, size_t len) {
    if (b_reserve(b, len) != 0) return -1;
    memset(b->p + b->len, 0, len);
    b->len += len;
    return 0;
}
static int be32(const uint8_t *p) {
    return ((int)p[0] << 24) | ((int)p[1] << 16) | ((int)p[2] << 8) | p[3];
}
static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static int gunzip_all(const uint8_t *in, size_t inlen, uint8_t **out, size_t *outlen,
                      char *err, size_t errsz) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
        snprintf(err, errsz, "zlib inflateInit2 失败"); return -1;
    }
    size_t cap = 64 * 1024 * 1024, len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) { inflateEnd(&zs); snprintf(err, errsz, "内存不足"); return -1; }
    zs.next_in = (Bytef *)in; zs.avail_in = (uInt)inlen;
    int rc = Z_OK;
    while (rc != Z_STREAM_END) {
        if (len == cap) {
            if (cap >= 512u * 1024u * 1024u) { free(buf); inflateEnd(&zs); snprintf(err, errsz, "initrd 解压后过大"); return -1; }
            cap *= 2;
            uint8_t *nb = (uint8_t *)realloc(buf, cap);
            if (!nb) { free(buf); inflateEnd(&zs); snprintf(err, errsz, "内存不足"); return -1; }
            buf = nb;
        }
        zs.next_out = buf + len;
        zs.avail_out = (uInt)(cap - len);
        rc = inflate(&zs, Z_NO_FLUSH);
        len = cap - zs.avail_out;
        if (rc != Z_OK && rc != Z_STREAM_END) {
            free(buf); inflateEnd(&zs);
            snprintf(err, errsz, "gzip 解压失败 (zlib %d)", rc); return -1;
        }
        if (rc == Z_OK && zs.avail_in == 0 && zs.avail_out != 0) {
            free(buf); inflateEnd(&zs);
            snprintf(err, errsz, "gzip 数据不完整"); return -1;
        }
    }
    inflateEnd(&zs);
    *out = buf; *outlen = len;
    return 0;
}

static int gzip_all(const uint8_t *in, size_t inlen, uint8_t **out, size_t *outlen,
                    char *err, size_t errsz) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit2(&zs, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        snprintf(err, errsz, "zlib deflateInit2 失败"); return -1;
    }
    size_t cap = (size_t)(inlen / 2 + 65536);
    if (cap < inlen + 1024) cap = inlen + 1024;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) { deflateEnd(&zs); snprintf(err, errsz, "内存不足"); return -1; }
    zs.next_in = (Bytef *)in; zs.avail_in = (uInt)inlen;
    int rc = Z_OK;
    while (rc != Z_STREAM_END) {
        if (zs.total_out + 4096 > cap) {
            cap *= 2;
            uint8_t *nb = (uint8_t *)realloc(buf, cap);
            if (!nb) { free(buf); deflateEnd(&zs); snprintf(err, errsz, "内存不足"); return -1; }
            buf = nb;
        }
        zs.next_out = buf + zs.total_out;
        zs.avail_out = (uInt)(cap - zs.total_out);
        rc = deflate(&zs, Z_FINISH);
        if (rc != Z_OK && rc != Z_STREAM_END) {
            free(buf); deflateEnd(&zs);
            snprintf(err, errsz, "gzip 压缩失败 (zlib %d)", rc); return -1;
        }
    }
    *outlen = (size_t)zs.total_out;
    deflateEnd(&zs);
    *out = buf;
    return 0;
}

/* Parse a newc cpio entry at pos. Returns 0 on success, 1 on trailer, -1 error. */
static int cpio_parse(const uint8_t *d, size_t len, size_t pos, char *name, size_t namesz,
                      const uint8_t **data, size_t *dsize, size_t *nextpos, int *is_trailer) {
    if (pos + 110 > len) return -1;
    const uint8_t *h = d + pos;
    if (memcmp(h, "070701", 6) != 0 && memcmp(h, "070702", 6) != 0) return -1;
    unsigned long fields[13];
    for (int i = 0; i < 13; i++) {
        char tmp[9];
        memcpy(tmp, h + 6 + i * 8, 8);
        tmp[8] = 0;
        fields[i] = strtoul(tmp, NULL, 16);
    }
    unsigned long namesize = fields[11];
    unsigned long filesize = fields[6];
    if (namesize == 0 || namesize > 4096 || pos + 110 + namesize > len) return -1;
    size_t nlen = namesize;
    if (nlen >= namesz) nlen = namesz - 1;
    memcpy(name, h + 110, nlen);
    name[nlen] = 0;
    if (name[strlen(name) - 1] == '\n') { /* keep */ }
    size_t hpos = 110 + (size_t)namesize;
    hpos = (hpos + 3) & ~(size_t)3;
    size_t dpos = pos + hpos;
    if (dpos + filesize > len) return -1;
    *data = d + dpos;
    *dsize = filesize;
    size_t end = dpos + filesize;
    end = (end + 3) & ~(size_t)3;
    if (end > len) return -1;
    *nextpos = end;
    *is_trailer = (strcmp(name, "TRAILER!!!") == 0);
    return 0;
}

static int cpio_emit(Buf *b, const char *name, uint32_t mode, const uint8_t *data, size_t dsize,
                     uint32_t ino) {
    char hdr[111];
    size_t namesize = strlen(name) + 1;
    snprintf(hdr, sizeof(hdr),
             "070701%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x",
             ino, mode, 0u, 0u, (mode & 040000) ? 2u : 1u, 0u, (uint32_t)dsize,
             0u, 0u, 0u, 0u, (uint32_t)namesize, 0u);
    if (b_append(b, hdr, 110) != 0) return -1;
    if (b_append(b, name, namesize) != 0) return -1;
    size_t hpad = (110 + namesize) & 3;
    if (hpad) { size_t pad = 4 - hpad; if (b_zero(b, pad) != 0) return -1; }
    if (dsize && b_append(b, data, dsize) != 0) return -1;
    size_t dpad = dsize & 3;
    if (dpad) { size_t pad = 4 - dpad; if (b_zero(b, pad) != 0) return -1; }
    return 0;
}

static int has_line(const uint8_t *d, size_t len, const char *needle) {
    size_t nl = strlen(needle);
    if (nl == 0 || len < nl) return 0;
    for (size_t i = 0; i + nl <= len; i++)
        if (memcmp(d + i, needle, nl) == 0) return 1;
    return 0;
}

int patch_initrd(const uint8_t *in, size_t inlen, const InjectFiles *inj,
                 const uint8_t *logo, size_t logolen,
                 uint8_t **out, size_t *outlen, char *err, size_t errsz) {
    int wrapped = 0;
    uint8_t hdr[64];
    memset(hdr, 0, sizeof(hdr));
    const uint8_t *gzp = in;
    size_t gzlen = inlen;
    if (inlen >= 64 && in[0] == 0x27 && in[1] == 0x05 && in[2] == 0x19 && in[3] == 0x56) {
        wrapped = 1;
        memcpy(hdr, in, 64);
        int data_size = be32(in + 12);
        if (data_size > 0 && (size_t)data_size <= inlen - 64) {
            gzp = in + 64; gzlen = (size_t)data_size;
        } else {
            gzp = in + 64; gzlen = inlen - 64;
        }
    }
    if (gzlen < 2 || gzp[0] != 0x1f || gzp[1] != 0x8b) {
        snprintf(err, errsz, "uInitrd 不是 gzip（可能格式不受支持）"); return -1;
    }
    uint8_t *cpio = NULL; size_t cpiolen = 0;
    if (gunzip_all(gzp, gzlen, &cpio, &cpiolen, err, errsz) != 0) return -1;

    Buf nb; memset(&nb, 0, sizeof(nb));
    size_t pos = 0;
    int found_trailer = 0;
    uint32_t maxino = 1;
    while (pos < cpiolen) {
        char name[4096];
        const uint8_t *data = NULL; size_t dsize = 0, next = 0; int trailer = 0;
        if (cpio_parse(cpio, cpiolen, pos, name, sizeof(name), &data, &dsize, &next, &trailer) != 0) {
            free(cpio); free(nb.p); snprintf(err, errsz, "initrd cpio 格式解析失败"); return -1;
        }
        if (trailer) { found_trailer = 1; break; }
        /* Skip old copies of our injected files. */
        if (strcmp(name, "scripts/init-bottom/zz-zte-agent") == 0 ||
            strcmp(name, "zte-flasher-hook") == 0 ||
            strncmp(name, "zte-flasher-hook/", 17) == 0) {
            pos = next; continue;
        }
        /* Copy raw entry unless it is ORDER needing an appended line. */
        if (strcmp(name, "scripts/init-bottom/ORDER") == 0 &&
            !has_line(data, dsize, "/scripts/init-bottom/zz-zte-agent")) {
            char hdr2[9];
            memcpy(hdr2, cpio + pos + 6 + 8 * 0, 8); /* ino */
            hdr2[8] = 0; uint32_t ino = (uint32_t)strtoul(hdr2, NULL, 16);
            /* Extract mode/uid/gid/mtime from original header. */
            char f6[9]; memcpy(f6, cpio + pos + 6 + 8 * 1, 8); f6[8] = 0;
            uint32_t mode = (uint32_t)strtoul(f6, NULL, 16);
            char f7[9]; memcpy(f7, cpio + pos + 6 + 8 * 2, 8); f7[8] = 0;
            uint32_t uid = (uint32_t)strtoul(f7, NULL, 16);
            char f8[9]; memcpy(f8, cpio + pos + 6 + 8 * 3, 8); f8[8] = 0;
            uint32_t gid = (uint32_t)strtoul(f8, NULL, 16);
            char f9[9]; memcpy(f9, cpio + pos + 6 + 8 * 5, 8); f9[8] = 0;
            uint32_t mtime = (uint32_t)strtoul(f9, NULL, 16);
            (void)uid; (void)gid; (void)mtime;
            Buf od; memset(&od, 0, sizeof(od));
            if (b_append(&od, data, dsize) != 0) { free(od.p); free(cpio); free(nb.p); snprintf(err, errsz, "内存不足"); return -1; }
            static const char add[] = "/scripts/init-bottom/zz-zte-agent \"$@\"\n";
            if (dsize && data[dsize - 1] != '\n') { if (b_append(&od, "\n", 1) != 0) {} }
            if (b_append(&od, add, sizeof(add) - 1) != 0) { free(od.p); free(cpio); free(nb.p); snprintf(err, errsz, "内存不足"); return -1; }
            if (cpio_emit(&nb, name, mode, od.p, od.len, ino) != 0) { free(od.p); free(cpio); free(nb.p); snprintf(err, errsz, "内存不足"); return -1; }
            free(od.p);
        } else {
            if (b_append(&nb, cpio + pos, next - pos) != 0) {
                free(cpio); free(nb.p); snprintf(err, errsz, "内存不足"); return -1;
            }
        }
        if (next > maxino) maxino = (uint32_t)(next / 32);
        pos = next;
    }
    if (!found_trailer) {
        free(cpio); free(nb.p); snprintf(err, errsz, "initrd cpio 缺少 TRAILER"); return -1;
    }
    uint32_t ino = maxino + 100;
    if (cpio_emit(&nb, "zte-flasher-hook", 0040755, NULL, 0, ino++) != 0 ||
        cpio_emit(&nb, "zte-flasher-hook/zte-serial-agent.sh", 0100755, inj->agent_script, inj->agent_script_len, ino++) != 0 ||
        cpio_emit(&nb, "zte-flasher-hook/zte-serial-agent.service", 0100644, inj->agent_unit, inj->agent_unit_len, ino++) != 0 ||
        cpio_emit(&nb, "zte-flasher-hook/zte-mkbootimg.py", 0100755, inj->mkbootimg_py, inj->mkbootimg_py_len, ino++) != 0) {
        free(cpio); free(nb.p); snprintf(err, errsz, "内存不足"); return -1;
    }
    if (logo && logolen > 0) {
        if (cpio_emit(&nb, "zte-flasher-hook/logo_custom.bmp", 0100600, logo, logolen, ino++) != 0) {
            free(cpio); free(nb.p); snprintf(err, errsz, "内存不足"); return -1;
        }
    }
    if (cpio_emit(&nb, "scripts/init-bottom/zz-zte-agent", 0100755, inj->hook_script, inj->hook_script_len, ino++) != 0 ||
        cpio_emit(&nb, "TRAILER!!!", 0, NULL, 0, 0) != 0) {
        free(cpio); free(nb.p); snprintf(err, errsz, "内存不足"); return -1;
    }
    free(cpio);
    uint8_t *gz = NULL; size_t gzoutlen = 0;
    if (gzip_all(nb.p, nb.len, &gz, &gzoutlen, err, errsz) != 0) { free(nb.p); return -1; }
    free(nb.p);
    if (wrapped) {
        Buf end; memset(&end, 0, sizeof(end));
        memset(hdr + 4, 0, 4);
        put_be32(hdr + 12, (uint32_t)gzoutlen);
        put_be32(hdr + 24, (uint32_t)crc32(0L, Z_NULL, 0));
        uint32_t dcrc = (uint32_t)crc32(0L, Z_NULL, 0);
        dcrc = (uint32_t)crc32(dcrc, gz, (uInt)gzoutlen);
        put_be32(hdr + 24, dcrc);
        uint32_t hcrc = (uint32_t)crc32(0L, Z_NULL, 0);
        hcrc = (uint32_t)crc32(hcrc, hdr, 64);
        put_be32(hdr + 4, hcrc);
        if (b_append(&end, hdr, 64) != 0 || b_append(&end, gz, gzoutlen) != 0) {
            free(gz); free(end.p); snprintf(err, errsz, "内存不足"); return -1;
        }
        free(gz);
        *out = end.p; *outlen = end.len;
    } else {
        *out = gz; *outlen = gzoutlen;
    }
    return 0;
}
