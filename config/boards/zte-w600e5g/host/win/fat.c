#include "fat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int rd(Fat *f, uint64_t off, void *buf, size_t len) {
    return f->io.read(f->io.ctx, f->base + off, buf, len);
}
static int wr(Fat *f, uint64_t off, const void *buf, size_t len) {
    return f->io.write(f->io.ctx, f->base + off, buf, len);
}
static void seterr(char *err, size_t errsz, const char *msg) {
    if (err && errsz) snprintf(err, errsz, "%s", msg);
}

int fat_init(Fat *f, FatIo io, uint64_t part_offset, char *err, size_t errsz) {
    memset(f, 0, sizeof(*f));
    f->io = io;
    f->base = part_offset;
    uint8_t bs[512];
    if (rd(f, 0, bs, sizeof(bs)) != 0) { seterr(err, errsz, "无法读取 bootfs 引导扇区"); return -1; }
    if (bs[510] != 0x55 || bs[511] != 0xaa) { seterr(err, errsz, "bootfs 不是 FAT 分区（无 55AA 签名）"); return -1; }
    f->bytes_per_sec = le16(bs + 11);
    f->sec_per_clus = bs[13];
    f->reserved_sec = le16(bs + 14);
    f->num_fats = bs[16];
    f->root_entries = le16(bs + 17);
    uint32_t ts16 = le16(bs + 19);
    uint32_t ts32 = le32(bs + 32);
    f->total_sec = ts16 ? ts16 : ts32;
    uint32_t fs16 = le16(bs + 22);
    uint32_t fs32 = le32(bs + 36);
    f->fat_size = fs16 ? fs16 : fs32;
    f->root_cluster = le32(bs + 44);
    if (f->bytes_per_sec != 512 || f->sec_per_clus == 0 ||
        (f->sec_per_clus & (f->sec_per_clus - 1)) != 0 ||
        f->num_fats == 0 || f->fat_size == 0 || f->total_sec == 0) {
        seterr(err, errsz, "bootfs 引导扇区参数无效"); return -1;
    }
    f->root_dir_sec = (f->root_entries * 32 + 511) / 512;
    f->root_sec = f->reserved_sec + f->num_fats * f->fat_size;
    f->first_data_sec = f->root_sec + f->root_dir_sec;
    if (f->total_sec <= f->first_data_sec) { seterr(err, errsz, "bootfs 容量参数无效"); return -1; }
    f->clusters = (f->total_sec - f->first_data_sec) / f->sec_per_clus;
    f->is_fat32 = (fs16 == 0);
    if (!f->is_fat32 && f->root_entries == 0) { seterr(err, errsz, "FAT16 bootfs 缺少根目录项"); return -1; }
    f->fat_cache_len = (size_t)f->fat_size * 512;
    f->fat_cache = (uint8_t *)malloc(f->fat_cache_len);
    if (!f->fat_cache) { seterr(err, errsz, "内存不足（FAT 缓存）"); return -1; }
    if (rd(f, (uint64_t)f->reserved_sec * 512, f->fat_cache, f->fat_cache_len) != 0) {
        free(f->fat_cache); f->fat_cache = NULL;
        seterr(err, errsz, "无法读取 FAT 表"); return -1;
    }
    return 0;
}

void fat_close(Fat *f) {
    if (f->fat_cache) free(f->fat_cache);
    f->fat_cache = NULL;
}

static uint32_t fat_next(Fat *f, uint32_t clus) {
    if (clus < 2) return 0;
    size_t off = f->is_fat32 ? (size_t)clus * 4 : (size_t)clus * 2;
    if (off + (f->is_fat32 ? 4 : 2) > f->fat_cache_len) return 0x0ffffff7u;
    if (f->is_fat32) return le32(f->fat_cache + off) & 0x0fffffff;
    return le16(f->fat_cache + off);
}

static void fat_set(Fat *f, uint32_t clus, uint32_t val) {
    size_t off = f->is_fat32 ? (size_t)clus * 4 : (size_t)clus * 2;
    if (f->is_fat32) {
        uint32_t old = le32(f->fat_cache + off);
        old = (old & 0xf0000000u) | (val & 0x0fffffff);
        f->fat_cache[off] = (uint8_t)old; f->fat_cache[off+1] = (uint8_t)(old >> 8);
        f->fat_cache[off+2] = (uint8_t)(old >> 16); f->fat_cache[off+3] = (uint8_t)(old >> 24);
    } else {
        f->fat_cache[off] = (uint8_t)(val & 0xff);
        f->fat_cache[off + 1] = (uint8_t)((val >> 8) & 0xff);
    }
}

static int fat_copy_all(Fat *f, char *err, size_t errsz) {
    for (uint32_t i = 0; i < f->num_fats; i++) {
        uint64_t off = ((uint64_t)f->reserved_sec + (uint64_t)i * f->fat_size) * 512;
        if (wr(f, off, f->fat_cache, f->fat_cache_len) != 0) {
            seterr(err, errsz, "写回 FAT 表失败"); return -1;
        }
    }
    return 0;
}

/* Read a contiguous directory region (root dir or cluster chain) into malloc. */
static int read_dir_raw(Fat *f, int is_root, uint32_t dir_cluster, uint8_t **out, size_t *outlen,
                        char *err, size_t errsz) {
    if (is_root && !f->is_fat32) {
        size_t len = (size_t)f->root_dir_sec * 512;
        uint8_t *buf = (uint8_t *)malloc(len ? len : 512);
        if (!buf) { seterr(err, errsz, "内存不足"); return -1; }
        if (len && rd(f, (uint64_t)f->root_sec * 512, buf, len) != 0) {
            free(buf); seterr(err, errsz, "读取根目录失败"); return -1;
        }
        *out = buf; *outlen = len; return 0;
    }
    uint32_t clus = dir_cluster;
    if (is_root) clus = f->root_cluster;
    size_t cap = 64 * 1024, len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) { seterr(err, errsz, "内存不足"); return -1; }
    uint32_t cluster_bytes = f->sec_per_clus * 512;
    int guard = 0;
    while (clus >= 2 && clus <= f->clusters + 1 && guard++ < 200000) {
        if (len + cluster_bytes > cap) {
            size_t ncap = cap * 2;
            while (ncap < len + cluster_bytes) ncap *= 2;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) { free(buf); seterr(err, errsz, "内存不足"); return -1; }
            buf = nb; cap = ncap;
        }
        uint64_t off = ((uint64_t)f->first_data_sec + (uint64_t)(clus - 2) * f->sec_per_clus) * 512;
        if (rd(f, off, buf + len, cluster_bytes) != 0) {
            free(buf); seterr(err, errsz, "读取目录簇失败"); return -1;
        }
        len += cluster_bytes;
        clus = fat_next(f, clus);
    }
    *out = buf; *outlen = len; return 0;
}

static void utf16_to_utf8(const uint16_t *src, size_t n, char *dst, size_t dstsz) {
    size_t j = 0;
    for (size_t i = 0; i < n && j + 4 < dstsz; i++) {
        uint16_t c = src[i];
        if (c == 0 || c == 0xffff) break;
        if (c < 0x80) dst[j++] = (char)c;
        else if (c < 0x800) {
            dst[j++] = (char)(0xc0 | (c >> 6));
            dst[j++] = (char)(0x80 | (c & 0x3f));
        } else {
            dst[j++] = (char)(0xe0 | (c >> 12));
            dst[j++] = (char)(0x80 | ((c >> 6) & 0x3f));
            dst[j++] = (char)(0x80 | (c & 0x3f));
        }
    }
    dst[j] = 0;
}

static void lfn_chars(const uint8_t *e, uint16_t out[13]) {
    static const int offs[13] = {1,3,5,7,9,14,16,18,20,22,24,28,30};
    for (int i = 0; i < 13; i++) out[i] = le16(e + offs[i]);
}

typedef struct {
    char name[260];
    uint8_t shortname[11];
    uint32_t cluster;
    uint32_t size;
    uint8_t attr;
} FatEnt;

static int name_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static int list_dir(Fat *f, int is_root, uint32_t dir_cluster, FatEnt **out, int *count,
                    char *err, size_t errsz) {
    uint8_t *raw = NULL; size_t rawlen = 0;
    if (read_dir_raw(f, is_root, dir_cluster, &raw, &rawlen, err, errsz) != 0) return -1;
    int nents = (int)(rawlen / 32);
    FatEnt *ents = (FatEnt *)calloc((size_t)(nents > 0 ? nents : 1), sizeof(FatEnt));
    if (!ents) { free(raw); seterr(err, errsz, "内存不足"); return -1; }
    int n = 0;
    uint8_t lfn_buf[20][32];
    int lfn_seq[20];
    int lfn_n = 0;
    for (int i = 0; i < nents; i++) {
        const uint8_t *e = raw + i * 32;
        if (e[0] == 0x00) break;
        if (e[0] == 0xe5) { lfn_n = 0; continue; }
        if (e[11] == 0x0f) {
            int seq = e[0] & 0x1f;
            if (lfn_n < 20) {
                memcpy(lfn_buf[lfn_n], e, 32);
                lfn_seq[lfn_n] = seq;
                lfn_n++;
            }
            continue;
        }
        if (e[11] & 0x08) { lfn_n = 0; continue; } /* volume label */
        FatEnt *fe = &ents[n];
        fe->attr = e[11];
        fe->cluster = le16(e + 26) | (f->is_fat32 ? ((uint32_t)le16(e + 20) << 16) : 0);
        fe->size = le32(e + 28);
        memcpy(fe->shortname, e, 11);
        int have_lfn = 0;
        uint16_t chars[260];
        memset(chars, 0, sizeof(chars));
        if (lfn_n > 0) {
            int maxseq = 0;
            for (int k = 0; k < lfn_n; k++) if (lfn_seq[k] > maxseq) maxseq = lfn_seq[k];
            if (maxseq > 0 && maxseq <= 20) {
                for (int k = 0; k < lfn_n; k++) {
                    int idx = (lfn_seq[k] - 1) * 13;
                    uint16_t tmp[13];
                    lfn_chars(lfn_buf[k], tmp);
                    for (int j = 0; j < 13 && idx + j < 260; j++) chars[idx + j] = tmp[j];
                }
                utf16_to_utf8(chars, 260, fe->name, sizeof(fe->name));
                have_lfn = 1;
            }
        }
        if (!have_lfn) {
            char base[9], ext[4];
            int bl = 0, el = 0;
            for (int k = 0; k < 8; k++) {
                char c = (char)e[k];
                if (c != ' ') base[bl++] = c;
            }
            base[bl] = 0;
            for (int k = 8; k < 11; k++) {
                char c = (char)e[k];
                if (c != ' ') ext[el++] = c;
            }
            ext[el] = 0;
            /* NT lowercase flags in byte 12. */
            uint8_t ntres = e[12];
            if (ntres & 0x08) for (int k = 0; base[k]; k++) base[k] = (char)tolower((unsigned char)base[k]);
            if (ntres & 0x10) for (int k = 0; ext[k]; k++) ext[k] = (char)tolower((unsigned char)ext[k]);
            if (ext[0]) snprintf(fe->name, sizeof(fe->name), "%s.%s", base, ext);
            else snprintf(fe->name, sizeof(fe->name), "%s", base);
        }
        lfn_n = 0;
        n++;
    }
    free(raw);
    *out = ents; *count = n;
    return 0;
}

static int find_in_dir(Fat *f, int is_root, uint32_t dir_cluster, const char *name,
                       FatEnt *out, int *found, char *err, size_t errsz) {
    FatEnt *ents = NULL; int n = 0;
    if (list_dir(f, is_root, dir_cluster, &ents, &n, err, errsz) != 0) return -1;
    *found = 0;
    for (int i = 0; i < n; i++) {
        if (name_eq_ci(ents[i].name, name)) {
            *out = ents[i]; *found = 1; break;
        }
    }
    free(ents);
    return 0;
}

static int read_chain(Fat *f, uint32_t clus, uint8_t *buf, size_t len, char *err, size_t errsz) {
    uint32_t cluster_bytes = f->sec_per_clus * 512;
    size_t off = 0;
    int guard = 0;
    while (off < len) {
        if (clus < 2 || clus > f->clusters + 1) { seterr(err, errsz, "FAT 簇链损坏"); return -1; }
        size_t take = len - off;
        if (take > cluster_bytes) take = cluster_bytes;
        uint64_t doff = ((uint64_t)f->first_data_sec + (uint64_t)(clus - 2) * f->sec_per_clus) * 512;
        if (rd(f, doff, buf + off, take) != 0) { seterr(err, errsz, "读取文件数据失败"); return -1; }
        off += take;
        if (off < len) clus = fat_next(f, clus);
        guard++;
        if (guard > 200000) { seterr(err, errsz, "FAT 簇链过长"); return -1; }
    }
    return 0;
}

int fat_file_exists(Fat *f, const char *path, int *exists, char *err, size_t errsz) {
    uint8_t *buf = NULL; size_t len = 0;
    int rc = fat_read_file(f, path, &buf, &len, err, errsz);
    if (rc == 0) { if (buf) free(buf); *exists = 1; return 0; }
    *exists = 0;
    return 0;
}

int fat_read_file(Fat *f, const char *path, uint8_t **out, size_t *outlen, char *err, size_t errsz) {
    *out = NULL; *outlen = 0;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *parts[32]; int np = 0;
    char *p = tmp;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *q = strchr(p, '/');
        if (q) *q = 0;
        if (np < 32) parts[np++] = p;
        if (!q) break;
        p = q + 1;
    }
    if (np == 0) { seterr(err, errsz, "路径为空"); return -1; }
    int is_root = 1;
    uint32_t dir_cluster = 0;
    FatEnt ent;
    for (int i = 0; i < np; i++) {
        int found = 0;
        if (find_in_dir(f, is_root, dir_cluster, parts[i], &ent, &found, err, errsz) != 0) return -1;
        if (!found) { seterr(err, errsz, "FAT 中找不到文件/目录"); return -1; }
        if (i == np - 1) {
            if (ent.attr & 0x10) { seterr(err, errsz, "目标是目录不是文件"); return -1; }
        } else {
            if (!(ent.attr & 0x10)) { seterr(err, errsz, "路径分量不是目录"); return -1; }
            is_root = 0;
            dir_cluster = ent.cluster;
        }
    }
    size_t len = ent.size;
    uint8_t *buf = (uint8_t *)malloc(len ? len : 1);
    if (!buf) { seterr(err, errsz, "内存不足"); return -1; }
    if (len && read_chain(f, ent.cluster, buf, len, err, errsz) != 0) {
        free(buf); return -1;
    }
    *out = buf; *outlen = len;
    return 0;
}

/* Write (create/overwrite) a root-directory file with an 8.3 short name. */
int fat_write_root_file(Fat *f, const char *name83, const uint8_t *data, size_t len,
                        char *err, size_t errsz) {
    if (f->is_fat32) { seterr(err, errsz, "FAT32 根目录写入未实现"); return -1; }
    uint8_t nm[11];
    memset(nm, ' ', 11);
    /* Proper 8.3 packing: "CUSTOM.BMP" -> "CUSTOM  BMP". */
    {
        const char *p = name83;
        int j = 0, in_ext = 0, base_len = 0, ext_len = 0;
        if (!*p) { seterr(err, errsz, "短文件名为空"); return -1; }
        for (; *p; p++) {
            if (*p == '.') { in_ext = 1; j = 8; continue; }
            if (!in_ext) {
                if (++base_len > 8) { seterr(err, errsz, "短文件名主名过长"); return -1; }
                nm[j++] = (uint8_t)toupper((unsigned char)*p);
            } else {
                if (++ext_len > 3) { seterr(err, errsz, "短文件名扩展名过长"); return -1; }
                nm[j++] = (uint8_t)toupper((unsigned char)*p);
            }
        }
    }
    size_t root_bytes = (size_t)f->root_dir_sec * 512;
    uint8_t *root = (uint8_t *)malloc(root_bytes);
    if (!root) { seterr(err, errsz, "内存不足"); return -1; }
    if (rd(f, (uint64_t)f->root_sec * 512, root, root_bytes) != 0) {
        free(root); seterr(err, errsz, "读取根目录失败"); return -1;
    }
    int target = -1, free_slot = -1;
    int lfn_start = -1;
    for (int i = 0; i < (int)(root_bytes / 32); i++) {
        uint8_t *e = root + i * 32;
        if (e[0] == 0x00) { if (free_slot < 0) free_slot = i; break; }
        if (e[0] == 0xe5) { if (free_slot < 0) free_slot = i; lfn_start = -1; continue; }
        if (e[11] == 0x0f) { if (lfn_start < 0) lfn_start = i; continue; }
        if (memcmp(e, nm, 11) == 0) { target = i; break; }
        lfn_start = -1;
    }
    if (target >= 0) {
        uint8_t *e = root + target * 32;
        uint32_t clus = le16(e + 26) | (f->is_fat32 ? ((uint32_t)le16(e + 20) << 16) : 0);
        while (clus >= 2 && clus <= f->clusters + 1) {
            uint32_t nxt = fat_next(f, clus);
            fat_set(f, clus, 0);
            clus = nxt;
        }
        memset(e, 0, 32);
        memset(e, ' ', 11);
        memcpy(e, nm, 11);
        if (lfn_start >= 0) {
            /* Remove adjacent LFN entries belonging to the replaced file. */
            int k = lfn_start;
            while (k < target) {
                uint8_t *le = root + k * 32;
                if (le[11] == 0x0f) { memset(le, 0, 32); le[0] = 0xe5; }
                k++;
            }
        }
    } else {
        if (free_slot < 0) { free(root); seterr(err, errsz, "根目录已满"); return -1; }
        target = free_slot;
        uint8_t *e = root + target * 32;
        memset(e, 0, 32);
        memcpy(e, nm, 11);
    }
    uint32_t cluster_bytes = f->sec_per_clus * 512;
    uint32_t nclusters = (uint32_t)((len + cluster_bytes - 1) / cluster_bytes);
    if (nclusters == 0) nclusters = 0;
    uint32_t first = 0, prev = 0;
    uint32_t *chain = (uint32_t *)malloc((size_t)(nclusters ? nclusters : 1) * sizeof(uint32_t));
    if (!chain) { free(root); seterr(err, errsz, "内存不足"); return -1; }
    uint32_t alloc = 0;
    for (uint32_t c = 2; c < f->clusters + 2 && alloc < nclusters; c++) {
        if (fat_next(f, c) == 0) {
            chain[alloc++] = c;
        }
    }
    if (alloc < nclusters) {
        free(chain); free(root); seterr(err, errsz, "bootfs 剩余空间不足（无法写入 UINITRD2）"); return -1;
    }
    for (uint32_t i = 0; i < nclusters; i++) {
        fat_set(f, chain[i], (i + 1 < nclusters) ? chain[i + 1] : 0xffffu);
        if (i == 0) first = chain[i];
        prev = chain[i];
    }
    (void)prev;
    uint8_t *cbuf = (uint8_t *)malloc(cluster_bytes);
    if (!cbuf) { free(chain); free(root); seterr(err, errsz, "内存不足"); return -1; }
    size_t done = 0;
    for (uint32_t i = 0; i < nclusters; i++) {
        size_t take = len - done;
        if (take > cluster_bytes) take = cluster_bytes;
        memset(cbuf, 0, cluster_bytes);
        if (take) memcpy(cbuf, data + done, take);
        uint64_t off = ((uint64_t)f->first_data_sec + (uint64_t)(chain[i] - 2) * f->sec_per_clus) * 512;
        if (wr(f, off, cbuf, cluster_bytes) != 0) {
            free(cbuf); free(chain); free(root);
            seterr(err, errsz, "写入文件数据失败"); return -1;
        }
        done += take;
    }
    uint8_t *e = root + target * 32;
    e[11] = 0x20; /* archive */
    e[12] = 0;
    e[20] = (uint8_t)(first >> 16); e[21] = (uint8_t)(first >> 24);
    e[26] = (uint8_t)(first & 0xff); e[27] = (uint8_t)(first >> 8);
    e[28] = (uint8_t)(len & 0xff); e[29] = (uint8_t)((len >> 8) & 0xff);
    e[30] = (uint8_t)((len >> 16) & 0xff); e[31] = (uint8_t)((len >> 24) & 0xff);
    if (wr(f, (uint64_t)f->root_sec * 512, root, root_bytes) != 0) {
        free(cbuf); free(chain); free(root);
        seterr(err, errsz, "写回根目录失败"); return -1;
    }
    if (fat_copy_all(f, err, errsz) != 0) {
        free(cbuf); free(chain); free(root); return -1;
    }
    free(cbuf); free(chain); free(root);
    return 0;
}
