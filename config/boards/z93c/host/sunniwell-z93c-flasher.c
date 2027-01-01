/*
 * Sunniwell Z93C (RK3568B2 AIO, 4GB, 32GB eMMC) host-side split-step flasher GUI.
 *
 * Pure C + Xlib/Xft (no GTK/Qt/Python), built on the host (Mint/Ubuntu/Debian).
 *
 * Workflow (separate, explicit actions):
 *   A. "写入并准备 U 盘/TF 卡" or "仅准备已刷好的卡"
 *        - write image (optional), build Z93C Android boot v2 image
 *          (Image + raw gzip initrd + rk3568-z93c.dtb, 160MiB) and inject a
 *          tiny card-only serial agent. Never touches the AIO eMMC.
 *   B. "一键引导到 U 盘启动"（网络 TFTP，原厂 U-Boot 仅 OHCI 不支持 U 盘引导）
 *        - TTL 1500000 Ctrl+C -> U-Boot => -> setenv ipaddr/serverip/netmask ->
 *          tftp Image/uInitrd/DTB（本程序内置 UDP 69 TFTP 服务）-> booti。
 *          仅引导卡内 rootfs，不写卡或 eMMC。
 *   C. "写入一体机 eMMC"
 *        - magic token over TTL to card agent: backup GPT / original boot p7
 *          and recovery p8, merge p7+p8 into one 160MiB "boot" partition p7,
 *          copy rootfs to p17 (userdata), resize2fs, write boot image p7,
 *          verify SHA256 and reboot.
 *
 * Safety: only selected USB/TF sdX (never root disk) is written from the host;
 * the card agent only writes Z93C p7 (boot), p8 (merged into p7) and p17
 * (userdata). uboot/trust/security/misc/vbmeta/super are never touched.
 */

#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xft/Xft.h>
#include <X11/keysym.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <linux/loop.h>
#include <libgen.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include "z93c_assets.h"

#ifndef BLKGETSIZE64
#define BLKGETSIZE64 _IOR(0x12, 114, size_t)
#endif
#ifndef BLKRRPART
#define BLKRRPART _IO(0x12, 95)
#endif
#ifndef BLKFLSBUF
#define BLKFLSBUF _IO(0x12, 97)
#endif

#define LOG_RING 260
#define LOG_LINE 480
#define RAW_CAP 131072
#define BOOTIMG_SIZE 167772160ULL
#define TFTP_ROOT_CACHE "/tmp/sunniwell-z93c-tftp"
#define Z93C_BOOTFS_OFFSET 16777216ULL
#define TFTP_DEFAULT_BLKSIZE 1468

#define COL_BG      0x0f151d
#define COL_PANEL   0x182230
#define COL_PANEL2  0x1f2b3b
#define COL_BORDER  0x2d3d52
#define COL_TEXT    0xe8eef6
#define COL_DIM     0x9aa9bc
#define COL_ACCENT  0x3b82f6
#define COL_ACCENT2 0x2563eb
#define COL_GOOD    0x22c55e
#define COL_WARN    0xf59e0b
#define COL_BAD     0xef4444
#define COL_FIELD   0x0c1219

typedef struct {
    char name[32];
    char dev[64];
    char model[128];
    char size[32];
    int usb;
} DevInfo;

typedef enum {
    OP_NONE = 0,
    OP_WRITE,       /* write image + prepare card */
    OP_PREPARE,     /* prepare already-written card */
    OP_TTL_BOOT,    /* boot card over TTL only */
    OP_EMMC,        /* trigger agent to flash eMMC */
    OP_LOGO,        /* trigger agent to update only eMMC logo partition */
    OP_EMMC_MERGE   /* backup GPT, merge p19+p20 into p20, then flash eMMC */
} Op;

enum { PICKER_IMAGE = 0, PICKER_LOGO = 1 };

typedef struct {
    pthread_mutex_t mu;
    int busy;
    Op op;
    int dialog;
    Op pending_op;
    int progress;
    char step[128];
    char status[512];
    char logs[LOG_RING][LOG_LINE];
    int log_start;
    int log_count;
    int dirty;
    char image[1024];
    char logo[1024];        /* optional custom boot logo BMP; empty = built-in */
    int picker_kind;        /* PICKER_IMAGE or PICKER_LOGO */
    DevInfo devs[16];
    int ndev;
    int seldev;
    char serial[64];
    char serials[8][64];
    int nserial;
    int serial_sel;
    int image_active;
    char host_ip[64];       /* optional custom TFTP host/server IP (empty=auto) */
    char dev_ip[64];        /* optional custom U-Boot ipaddr (empty=auto) */
    int ip_active;          /* 0 none, 1 editing host_ip, 2 editing dev_ip */
    int picker;
    char picker_dir[PATH_MAX];
    char picker_path_buf[PATH_MAX];
    int picker_path_active;
    char picker_items[256][256];
    int picker_isdir[256];
    int picker_count;
    int picker_scroll;
    int picker_sel;
    int agent_ready;
    char agent_msg[256];
    int status_kind;        /* 0 neutral, 1 success, 2 error */
    int result_dialog;      /* completion/error message dialog */
    int result_kind;        /* 1 success, 2 warning, 0 error */
    char result_title[160];
    char result_body[2048];
} AppState;

typedef struct {
    Op op;
    char image[1024];
    char dev[64];
    char serial[64];
    char logo[1024];
} WorkerArgs;

typedef struct {
    AppState *st;
    WorkerArgs args;
} WorkerCtx;

/* ------------------------------------------------------------------ */
/* State / log helpers                                                 */
/* ------------------------------------------------------------------ */

static void state_lock(AppState *st) { pthread_mutex_lock(&st->mu); }
static void state_unlock(AppState *st) { pthread_mutex_unlock(&st->mu); }

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void wlogf(AppState *st, const char *fmt, ...)
{
    char buf[LOG_LINE];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    for (char *p = buf; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\r' || c == '\n' || c == '\t') *p = ' ';
        else if (c < 32 || c == 127) *p = '?';
    }
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char stamped[LOG_LINE];
    snprintf(stamped, sizeof(stamped), "%02d:%02d:%02d  %.440s",
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, buf);
    state_lock(st);
    int pos = (st->log_start + st->log_count) % LOG_RING;
    if (st->log_count == LOG_RING) st->log_start = (st->log_start + 1) % LOG_RING;
    else st->log_count++;
    snprintf(st->logs[pos], LOG_LINE, "%s", stamped);
    st->dirty = 1;
    state_unlock(st);
    const char *logpath = "/tmp/sunniwell-z93c-flasher.log";
    FILE *lf = fopen(logpath, "ae");
    if (!lf) {
        /* Running via sudo as root: if the log was previously created by the
         * unprivileged user in sticky /tmp, fs.protected_regular can deny root
         * opening it with O_CREAT.  Recreate it as root so logs are kept. */
        unlink(logpath);
        lf = fopen(logpath, "ae");
    }
    if (lf) {
        fprintf(lf, "%s\n", stamped);
        fflush(lf);
        fclose(lf);
    }
}

static void set_status(AppState *st, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    state_lock(st);
    snprintf(st->status, sizeof(st->status), "%s", buf);
    st->dirty = 1;
    state_unlock(st);
}

static void set_progress(AppState *st, int permille)
{
    if (permille < 0) permille = -1;
    if (permille > 1000) permille = 1000;
    state_lock(st);
    st->progress = permille;
    st->dirty = 1;
    state_unlock(st);
}

static void set_step(AppState *st, const char *step)
{
    state_lock(st);
    snprintf(st->step, sizeof(st->step), "%s", step);
    st->dirty = 1;
    state_unlock(st);
}

static void set_agent(AppState *st, int ready, const char *msg)
{
    state_lock(st);
    st->agent_ready = ready;
    if (msg) snprintf(st->agent_msg, sizeof(st->agent_msg), "%s", msg);
    st->dirty = 1;
    state_unlock(st);
}

static const char *op_short_name(Op op)
{
    switch (op) {
    case OP_WRITE: return "写入并准备 U 盘/TF 卡";
    case OP_PREPARE: return "准备已刷好的 U 盘/TF 卡";
    case OP_TTL_BOOT: return "一键网络引导到 U 盘启动";
    case OP_EMMC: return "写入一体机 eMMC";
    case OP_LOGO: return "仅更新开机 Logo";
    case OP_EMMC_MERGE: return "合并 p7+p8、p16+p17 并写入 eMMC";
    default: return "操作";
    }
}

static const char *op_fail_hint(Op op)
{
    switch (op) {
    case OP_WRITE:
        return "排查：目标读卡器是否插好、未被文件管理器占用；镜像路径是否正确；是否用 sudo 启动；日志见 /tmp/sunniwell-z93c-flasher.log";
    case OP_PREPARE:
        return "排查：这张卡是否已经写入 Z93C 固件镜像（bootfs 有 Image/uInitrd 和 rk3568-z93c.dtb，rootfs 有 /etc/armbian-release 且 BOARD=z93c）；是否用 sudo 启动；日志见 /tmp/sunniwell-z93c-flasher.log";
    case OP_TTL_BOOT:
        return "排查：一体机必须用网线连接电脑所在局域网（同一网段），电脑需有可用 IP；TTL 接 /dev/ttyUSB0 且未被其他串口工具占用（1500000 8N1）；本机 UDP 69 不能被其他 TFTP 服务占用；U盘/TF 卡已插在一体机 USB 口（rootfs 在卡上）；一体机先关机，点按钮后再按开机键；引导后最长等待约 3 分钟。";
    case OP_EMMC:
        return "排查：一体机是否仍运行从 U盘/TF 启动的系统并显示“串口代理：就绪”；TTL 是否仍连接；本步骤只用 TTL 串口通信，不需要网络/WiFi；写入期间不要断电或拔卡；日志见 /tmp/sunniwell-z93c-flasher.log";
    case OP_EMMC_MERGE:
        return "排查：一体机是否仍运行从 U盘/TF 启动的系统并显示“串口代理：就绪”；卡内系统是否有 sgdisk；TTL 是否连接；合并 GPT 前卡内有原 GPT 备份 /root/recovery/emmc_gpt_before_merge.bin；写入期间不要断电或拔卡；日志见 /tmp/sunniwell-z93c-flasher.log";
    default:
        return "详细日志见 /tmp/sunniwell-z93c-flasher.log";
    }
}

static const char *op_ok_next(Op op)
{
    switch (op) {
    case OP_WRITE:
    case OP_PREPARE:
        return "下一步：拔出 U盘/TF 卡，插入一体机并接好 TTL（1500000 8N1）和网线（与电脑同一局域网）；点击“3. 一键引导到 U 盘启动”（TFTP 网络引导），然后按一体机电源键。";
    case OP_TTL_BOOT:
        return "TFTP 引导成功，U盘系统已启动，卡内串口代理就绪。建议先在 U盘系统里验证显示/网口/WiFi/USB；准备好后再点“4. 写入一体机 eMMC”。\n\n若屏幕显示登录提示：这是 Armbian 首次启动登录，用户名 root，默认密码 1234。登录后会进入 Armbian 首次配置，按提示修改 root 密码并创建普通用户；完成后会启动图形桌面。";
    case OP_EMMC:
        return "已写入 /dev/mmcblk0p7 (boot，必要时已把 p7+p8 合并为 160MiB) 和 /dev/mmcblk0p17 (userdata rootfs，已把 p16 super + p17 合并为约 27.5G)。原 GPT 备份在卡内 /root/recovery/emmc_gpt_before_merge.bin；原 p7/p8 备份在卡内 /root/recovery/bk_boot_prev.img、bk_recovery_prev.img。uboot、trust、security、misc、vbmeta 未修改。请断电，拔出 U盘/TF 卡和 TTL，再正常开机；进入后可用 df -h / 确认根分区约 27G。";
    case OP_EMMC_MERGE:
        return "已把原 p7 (boot 40MiB) + p8 (recovery 120MiB) 合并为一个 160MiB 的 p7 (boot)，并把 p16 (super 3G) + p17 (userdata 24.5G) 合并为新的 p17 (userdata 约 27.5G)，把 rootfs 复制到 p17 并 resize2fs 扩展到约 27G，同时写入新 boot 镜像。原 GPT 备份在卡内 /root/recovery/emmc_gpt_before_merge.bin；原 p7/p8 备份在卡内 /root/recovery/bk_boot_prev.img、bk_recovery_prev.img。uboot、trust、security、misc、vbmeta 未修改。请断电，拔出 U盘/TF 卡和 TTL，再正常开机进入 eMMC 系统；进入后可用 df -h / 确认根分区约 27G。";
    default:
        return "详细日志见 /tmp/sunniwell-z93c-flasher.log";
    }
}

static void fail_worker(AppState *st, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    wlogf(st, "失败: %s", buf);
    state_lock(st);
    Op op = st->op;
    snprintf(st->status, sizeof(st->status), "失败: %.480s", buf);
    st->busy = 0;
    st->progress = -1;
    st->status_kind = 2;
    st->result_dialog = 1;
    st->result_kind = 0;
    snprintf(st->result_title, sizeof(st->result_title), "失败：%.100s", op_short_name(op));
    snprintf(st->result_body, sizeof(st->result_body),
             "%s\n\n%s", buf, op_fail_hint(op));
    st->dirty = 1;
    state_unlock(st);
}

static void finish_worker(AppState *st, int kind, const char *title, const char *body)
{
    state_lock(st);
    snprintf(st->status, sizeof(st->status), "%.500s", title);
    st->busy = 0;
    st->progress = 1000;
    st->status_kind = kind == 1 ? 1 : 2;
    st->result_dialog = 1;
    st->result_kind = kind;
    snprintf(st->result_title, sizeof(st->result_title), "%.150s", title);
    snprintf(st->result_body, sizeof(st->result_body), "%.1900s", body);
    st->dirty = 1;
    state_unlock(st);
    wlogf(st, "%s", title);
}

static void done_worker(AppState *st, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    state_lock(st);
    Op op = st->op;
    char body[2048];
    snprintf(body, sizeof(body), "%s\n\n%s", buf, op_ok_next(op));
    char title[160];
    if (op == OP_EMMC) snprintf(title, sizeof(title), "成功：写入一体机 eMMC 完成");
    else if (op == OP_EMMC_MERGE) snprintf(title, sizeof(title), "成功：合并 p7+p8、p16+p17 并写入 eMMC 完成");
    else if (op == OP_TTL_BOOT) snprintf(title, sizeof(title), "成功：U 盘系统已启动");
    else if (op == OP_WRITE) snprintf(title, sizeof(title), "成功：U 盘/TF 卡写入并准备完成");
    else if (op == OP_PREPARE) snprintf(title, sizeof(title), "成功：U 盘/TF 卡准备完成");
    else snprintf(title, sizeof(title), "操作成功");
    state_unlock(st);
    finish_worker(st, 1, title, body);
}

static void warn_worker(AppState *st, const char *title, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    char body[2048];
    snprintf(body, sizeof(body), "%s\n\n%s", buf, op_ok_next(st->op));
    finish_worker(st, 2, title, body);
}

/* ------------------------------------------------------------------ */
/* SHA-1 + Android boot image v2 builder                              */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t h[5];
    uint64_t total;
    unsigned char buf[64];
    size_t blen;
} SHA1Ctx;

static uint32_t rol32(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

static void sha1_block(SHA1Ctx *c, const unsigned char *p)
{
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) |
               ((uint32_t)p[i*4+2] << 8) | p[i*4+3];
    for (int i = 16; i < 80; i++)
        w[i] = rol32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    uint32_t a=c->h[0], b=c->h[1], d=c->h[2], e=c->h[3], f=c->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t t, k;
        if (i < 20) { t = (b & d) | ((~b) & e); k = 0x5a827999; }
        else if (i < 40) { t = b ^ d ^ e; k = 0x6ed9eba1; }
        else if (i < 60) { t = (b & d) | (b & e) | (d & e); k = 0x8f1bbcdc; }
        else { t = b ^ d ^ e; k = 0xca62c1d6; }
        uint32_t tmp = rol32(a, 5) + t + f + k + w[i];
        f = e; e = d; d = rol32(b, 30); b = a; a = tmp;
    }
    c->h[0]+=a; c->h[1]+=b; c->h[2]+=d; c->h[3]+=e; c->h[4]+=f;
}

static void sha1_init(SHA1Ctx *c)
{
    c->h[0]=0x67452301; c->h[1]=0xefcdab89; c->h[2]=0x98badcfe;
    c->h[3]=0x10325476; c->h[4]=0xc3d2e1f0;
    c->total=0; c->blen=0;
}

static void sha1_update(SHA1Ctx *c, const void *data, size_t len)
{
    const unsigned char *p = data;
    c->total += len;
    while (len) {
        size_t n = 64 - c->blen;
        if (n > len) n = len;
        memcpy(c->buf + c->blen, p, n);
        c->blen += n; p += n; len -= n;
        if (c->blen == 64) { sha1_block(c, c->buf); c->blen = 0; }
    }
}

static void sha1_final(SHA1Ctx *c, unsigned char out[20])
{
    uint64_t bits = c->total * 8;
    unsigned char pad[64];
    size_t padlen = (c->blen < 56) ? (56 - c->blen) : (120 - c->blen);
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    sha1_update(c, pad, padlen);
    unsigned char lenbuf[8];
    for (int i = 0; i < 8; i++) lenbuf[i] = (unsigned char)(bits >> (56 - 8*i));
    sha1_update(c, lenbuf, 8);
    for (int i = 0; i < 5; i++) {
        out[i*4]   = (unsigned char)(c->h[i] >> 24);
        out[i*4+1] = (unsigned char)(c->h[i] >> 16);
        out[i*4+2] = (unsigned char)(c->h[i] >> 8);
        out[i*4+3] = (unsigned char)(c->h[i]);
    }
}

static void put_le32(unsigned char *p, uint32_t v)
{    p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8);
    p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24);
}
static void put_le16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8);
}
static void put_le64(unsigned char *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8*i));
}

static int read_whole_file(const char *path, unsigned char **out, size_t *outlen,
                           char *err, size_t errsz)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, errsz, "无法打开 %s: %s", path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        snprintf(err, errsz, "无效文件 %s", path);
        close(fd);
        return -1;
    }
    size_t len = (size_t)st.st_size;
    unsigned char *buf = malloc(len);
    if (!buf) {
        snprintf(err, errsz, "内存不足 (%zu bytes)", len);
        close(fd);
        return -1;
    }
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, buf + got, len - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            snprintf(err, errsz, "读取 %s 失败: %s", path, strerror(errno));
            free(buf); close(fd); return -1;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (got != len) {
        snprintf(err, errsz, "读取 %s 不完整", path);
        free(buf); return -1;
    }
    *out = buf; *outlen = len;
    return 0;
}

static int write_all_fd(int fd, const void *data, size_t len)
{
    const unsigned char *p = data;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n; len -= (size_t)n;
    }
    return 0;
}

static int write_padded(int fd, const unsigned char *data, size_t len, size_t page)
{
    if (write_all_fd(fd, data, len) != 0) return -1;
    size_t rem = len % page;
    if (rem) {
        unsigned char z[4096];
        memset(z, 0, sizeof(z));
        size_t pad = page - rem;
        while (pad) {
            size_t n = pad > sizeof(z) ? sizeof(z) : pad;
            if (write_all_fd(fd, z, n) != 0) return -1;
            pad -= n;
        }
    }
    return 0;
}

static int load_raw_initrd(const char *bootfs, unsigned char **out, size_t *outlen,
                           char *err, size_t errsz)
{
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s/initrd.img-*", bootfs);
    glob_t g;
    memset(&g, 0, sizeof(g));
    if (glob(pattern, 0, NULL, &g) == 0 && g.gl_pathc > 0) {
        int rc = read_whole_file(g.gl_pathv[0], out, outlen, err, errsz);
        globfree(&g);
        return rc;
    }
    globfree(&g);
    char uinitrd[1024];
    snprintf(uinitrd, sizeof(uinitrd), "%s/uInitrd", bootfs);
    unsigned char *buf = NULL; size_t len = 0;
    if (read_whole_file(uinitrd, &buf, &len, err, errsz) != 0) return -1;
    size_t skip = 0;
    if (len >= 64 && buf[0] == 0x27 && buf[1] == 0x05 && buf[2] == 0x19 && buf[3] == 0x56) {
        uint32_t ih_size = ((uint32_t)buf[12] << 24) | ((uint32_t)buf[13] << 16) |
                           ((uint32_t)buf[14] << 8) | buf[15];
        skip = (ih_size > 0 && ih_size < len) ? ih_size : 64;
    }
    if (skip) {
        memmove(buf, buf + skip, len - skip);
        len -= skip;
    }
    if (len < 2 || buf[0] != 0x1f || buf[1] != 0x8b) {
        snprintf(err, errsz, "uInitrd 不是 gzip（或头剥离失败）");
        free(buf);
        return -1;
    }
    *out = buf; *outlen = len;
    return 0;
}

/*
 * Optional vendor boot logo resource (Android boot image "second" stage).
 *
 * The Sunniwell vendor U-Boot displays the 天翼云 boot logo by reading
 * logo.bmp / logo_kernel.bmp from a Rockchip RSCE resource image embedded as
 * the boot image second stage.  Without it U-Boot prints "No file: logo.bmp"
 * and "failed to display uboot logo".  The board rootfs ships the original
 * logo (gzip-compressed, it is mostly flat colour); build a minimal RSCE
 * image with just those two entries so U-Boot also keeps using the DTB from
 * boot_a (no vendor DTBs are present in the resource).
 */
#define RSCE_PAGE 512u
#define RSCE_HDR_SIZE 0x200u
#define RSCE_ENTRY_SIZE 0x200u
#define RSCE_SECOND_MAX (16u * 1024u * 1024u)
#define Z93C_LOGO_MAX (3u * 1024u * 1024u)
#define Z93C_LOGO_W 1280
#define Z93C_LOGO_H 720

static uint16_t rd_le16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* The vendor U-Boot BMP decoder is happiest with the same format as the
 * Z93C splash: 1280x720, 24 bpp, BI_RGB (uncompressed), bottom-up.
 * Validate before putting a custom file into the RSCE second stage so a bad
 * BMP can never produce an unbootable boot_a. */
static const unsigned char Z93C_DEFAULT_LOGO_GZ[11121] = {
    0x1f, 0x8b, 0x08, 0x08, 0x2b, 0x50, 0x32, 0x6b, 0x02, 0x03, 0x7a, 0x39, 0x33, 0x63, 0x5f, 0x6c,
    0x6f, 0x67, 0x6f, 0x2e, 0x62, 0x6d, 0x70, 0x00, 0xed, 0xdd, 0x09, 0xbc, 0xd5, 0x63, 0xe2, 0x3f,
    0xf0, 0x6e, 0x0b, 0x45, 0x7b, 0xea, 0x56, 0xa4, 0x52, 0x2a, 0x45, 0x8b, 0x16, 0x4a, 0x2e, 0x83,
    0x90, 0x64, 0x4c, 0x66, 0xb2, 0x4d, 0xf6, 0xb2, 0x8d, 0xc6, 0xbf, 0xe1, 0x37, 0x63, 0x9b, 0xc9,
    0x32, 0xcc, 0x0b, 0x59, 0x66, 0x86, 0x41, 0x91, 0x7d, 0x29, 0x54, 0x18, 0x14, 0xe2, 0x56, 0x63,
    0x54, 0xb6, 0xb2, 0xa4, 0x41, 0x23, 0xb4, 0xd2, 0xae, 0x85, 0xa8, 0xff, 0x53, 0xdf, 0xfa, 0x3a,
    0xee, 0xb9, 0xe7, 0x74, 0xee, 0xda, 0x9d, 0xdb, 0xfb, 0x79, 0xbd, 0xeb, 0x75, 0xfa, 0x7e, 0x9f,
    0xf3, 0x7c, 0x97, 0x73, 0xcc, 0x6b, 0x3e, 0xe7, 0x79, 0xbe, 0xcf, 0x73, 0x58, 0xdf, 0x6e, 0x1d,
    0xdb, 0x56, 0xd8, 0x54, 0xba, 0x85, 0x3f, 0x6d, 0x36, 0xbd, 0xa8, 0x52, 0xa1, 0xc2, 0xbb, 0x15,
    0x2b, 0x54, 0xc8, 0xaa, 0xd0, 0x70, 0xf3, 0xf6, 0x0a, 0x61, 0xff, 0x25, 0x75, 0x2b, 0x6c, 0xfe,
    0xb3, 0xb5, 0x64, 0x65, 0x55, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x73,
    0x15, 0x2a, 0x64, 0xed, 0x50, 0xa7, 0x17, 0x1a, 0xac, 0xb0, 0xed, 0x92, 0x95, 0x49, 0x0b, 0xc9,
    0x0d, 0xfa, 0x3a, 0x01, 0x00, 0x00, 0x45, 0x0b, 0x2c, 0x15, 0xca, 0x4d, 0xbe, 0x48, 0x75, 0x2d,
    0xdb, 0xeb, 0x1a, 0x33, 0x4c, 0x7c, 0xdb, 0x31, 0xfc, 0x16, 0xe3, 0x3d, 0x89, 0x5b, 0xab, 0x58,
    0xb1, 0x52, 0xe5, 0xca, 0x95, 0x2b, 0x55, 0xca, 0x47, 0x28, 0x89, 0xb7, 0x25, 0xd5, 0x1d, 0xdb,
    0x77, 0xdf, 0xfd, 0xaa, 0x56, 0xad, 0x16, 0x55, 0xc9, 0x2f, 0x3c, 0x17, 0xf5, 0xbb, 0x21, 0x4a,
    0x03, 0x00, 0xc0, 0x8e, 0x19, 0x7e, 0xbb, 0x77, 0xef, 0xde, 0xa9, 0x53, 0xa7, 0xce, 0x9d, 0xbb,
    0xb4, 0x68, 0xd1, 0xb2, 0x88, 0xb9, 0xa0, 0x42, 0x09, 0x97, 0x6d, 0x1e, 0xbd, 0x6e, 0xdd, 0x7a,
    0xc7, 0x1d, 0x77, 0x7c, 0x9f, 0x3e, 0xc7, 0xfe, 0xea, 0x57, 0xfd, 0x13, 0x3a, 0x10, 0x2b, 0x74,
    0xed, 0xda, 0x6d, 0xaf, 0xbd, 0xf6, 0xaa, 0x56, 0x6d, 0x97, 0x42, 0x34, 0x5b, 0x94, 0x30, 0x58,
    0xb9, 0xf2, 0x4e, 0x4f, 0x3f, 0x3d, 0xa6, 0x69, 0xd3, 0xa6, 0xf9, 0x45, 0xf2, 0xac, 0x42, 0xf4,
    0x8d, 0x26, 0xdd, 0xe4, 0xac, 0x22, 0x9e, 0xe1, 0xa3, 0x8f, 0x3e, 0xb6, 0xcf, 0x3e, 0x6d, 0x8b,
    0x7e, 0x1f, 0xa2, 0x16, 0x2e, 0xb9, 0xe4, 0xd2, 0xe7, 0x9e, 0x7b, 0xee, 0xcd, 0x37, 0xdf, 0x7c,
    0xeb, 0xad, 0xb7, 0xde, 0xcc, 0xaf, 0x84, 0xed, 0xd3, 0xa6, 0x4d, 0xcb, 0xcd, 0x9d, 0x74, 0xe5,
    0x95, 0x7f, 0xdc, 0x79, 0xe7, 0x6a, 0x79, 0x2e, 0x21, 0xfc, 0xa3, 0x41, 0x83, 0xec, 0xdb, 0x6e,
    0xbb, 0x6d, 0xe3, 0xc6, 0x8d, 0xc7, 0x1d, 0xf7, 0xf3, 0xa8, 0xcd, 0x81, 0x03, 0x07, 0x4e, 0x9f,
    0x3e, 0x3d, 0x37, 0x37, 0x77, 0xf2, 0xe4, 0xc9, 0xf7, 0xdf, 0x7f, 0x7f, 0xe7, 0xce, 0x5d, 0xa3,
    0x53, 0x2d, 0xc4, 0x97, 0xe7, 0xe2, 0x8b, 0x2f, 0xbe, 0xe6, 0x9a, 0x6b, 0x6f, 0xbe, 0x79, 0xd8,
    0xae, 0xbb, 0x56, 0x17, 0x81, 0x01, 0x00, 0x60, 0x07, 0xcc, 0xbf, 0x1b, 0xb7, 0x96, 0x29, 0x53,
    0xfe, 0x55, 0x94, 0x50, 0x10, 0xc5, 0xcc, 0x10, 0x5b, 0xfa, 0x94, 0x40, 0xe9, 0xd7, 0xaf, 0x5f,
    0x48, 0x46, 0xe9, 0x4f, 0x2f, 0xec, 0xed, 0xd5, 0xeb, 0xc8, 0xf8, 0x72, 0xe2, 0x94, 0xb4, 0xe7,
    0x9e, 0x4d, 0x37, 0xfe, 0xb4, 0x7c, 0xfc, 0xf1, 0xc7, 0x77, 0xdc, 0x71, 0xc7, 0x99, 0x67, 0x9e,
    0xb5, 0xef, 0xbe, 0xfb, 0x55, 0xac, 0x58, 0xa9, 0xd8, 0x53, 0x70, 0x14, 0x2d, 0x6b, 0xd6, 0xac,
    0xb5, 0x7c, 0xf9, 0x8a, 0xe8, 0x88, 0x0f, 0x3d, 0xf4, 0x50, 0xf2, 0x98, 0xde, 0xc1, 0x83, 0x7f,
    0x3b, 0x68, 0xd0, 0xa0, 0x81, 0x03, 0xc3, 0x5f, 0xe7, 0x9e, 0x75, 0xd6, 0x59, 0x47, 0x1d, 0x75,
    0x74, 0x94, 0xcb, 0xd2, 0xa4, 0xda, 0xb0, 0xaf, 0x71, 0xe3, 0xc6, 0xd9, 0xd9, 0xd9, 0xa9, 0xb2,
    0x7c, 0xc6, 0xbf, 0x15, 0x6c, 0x3a, 0x81, 0xf3, 0xcf, 0xbf, 0x20, 0x3a, 0xbd, 0xfb, 0xef, 0x7f,
    0xa0, 0x6e, 0xdd, 0x7a, 0x45, 0xe9, 0x5a, 0xad, 0x53, 0xa7, 0xee, 0xdc, 0xb9, 0x9f, 0x6f, 0x2c,
    0x60, 0xc9, 0xc9, 0x39, 0x24, 0xf1, 0x7a, 0xc3, 0xab, 0x3f, 0xff, 0xf9, 0xcf, 0xd1, 0xae, 0xf9,
    0xf3, 0x17, 0x44, 0x17, 0x32, 0x6d, 0xda, 0xf4, 0x3c, 0xef, 0x6a, 0xdf, 0xbe, 0x43, 0xd8, 0x5e,
    0xaf, 0x5e, 0xfd, 0xcb, 0x2e, 0xfb, 0xc3, 0x35, 0xd7, 0x5c, 0x33, 0x34, 0x83, 0x72, 0xd5, 0x55,
    0x57, 0xdd, 0x7a, 0xeb, 0x6d, 0x1b, 0x36, 0x6c, 0x88, 0x5a, 0x68, 0xd4, 0xa8, 0x91, 0xfc, 0x0b,
    0x00, 0x00, 0x3b, 0x72, 0xfe, 0x7d, 0xee, 0xb9, 0x7f, 0x16, 0x31, 0xff, 0x4e, 0x9a, 0x34, 0x79,
    0x63, 0x89, 0x95, 0x7e, 0xfd, 0x4e, 0xd8, 0x66, 0xfe, 0x3d, 0xe4, 0x90, 0x43, 0x13, 0xf3, 0x6f,
    0x94, 0xf2, 0x9e, 0x7e, 0xfa, 0xe9, 0x54, 0x6d, 0xae, 0x5b, 0xb7, 0x6e, 0xc6, 0x8c, 0x99, 0x97,
    0x5c, 0x72, 0x69, 0x42, 0x9c, 0xcc, 0xca, 0xe4, 0x4a, 0xb7, 0x99, 0x52, 0xab, 0x56, 0xad, 0x36,
    0x73, 0xe6, 0xcc, 0xc4, 0x63, 0x8d, 0x18, 0x31, 0x3c, 0x4e, 0xa6, 0xd1, 0x8b, 0xe4, 0xf3, 0xf9,
    0xe8, 0xa3, 0x8f, 0xba, 0x77, 0xef, 0x9e, 0xe6, 0x32, 0xc3, 0xae, 0xc5, 0x8b, 0x17, 0xcf, 0x9d,
    0x3b, 0x37, 0x34, 0xfe, 0xfa, 0xeb, 0xff, 0x7e, 0xe9, 0xa5, 0x97, 0x1e, 0x7f, 0xfc, 0xf1, 0x9b,
    0x6f, 0x1e, 0x36, 0x64, 0xc8, 0xef, 0x4e, 0x3c, 0xf1, 0xa4, 0x9c, 0x9c, 0x9c, 0x16, 0x2d, 0x5a,
    0x6e, 0x33, 0x1a, 0x47, 0xa5, 0x4e, 0x9d, 0x7a, 0x8b, 0x16, 0x2d, 0x8a, 0x0f, 0xdd, 0xb6, 0x6d,
    0xdb, 0xa2, 0xe4, 0xdf, 0xcb, 0x2f, 0xbf, 0xbc, 0x10, 0x9f, 0xe9, 0x07, 0x1f, 0x7c, 0x50, 0xad,
    0x5a, 0xb5, 0xc4, 0x9e, 0xfa, 0xdd, 0x77, 0x6f, 0xb2, 0x64, 0xc9, 0x92, 0xc4, 0x94, 0x9a, 0xfc,
    0xae, 0x11, 0x23, 0x46, 0x84, 0xed, 0x6d, 0xdb, 0xb6, 0xfb, 0xe1, 0x87, 0x1f, 0x0a, 0xf7, 0x5d,
    0xca, 0xce, 0x6e, 0x20, 0xff, 0x02, 0x00, 0x80, 0xfc, 0x5b, 0x94, 0xa6, 0x42, 0x0b, 0x25, 0x97,
    0x7f, 0xfb, 0xf4, 0x39, 0xb6, 0xe0, 0xf9, 0xb7, 0x42, 0xf5, 0xea, 0x35, 0x7e, 0xfb, 0xdb, 0x8b,
    0xef, 0xbe, 0xfb, 0xee, 0x31, 0x63, 0xc6, 0x4e, 0x9f, 0xfe, 0x66, 0x48, 0x8e, 0xa9, 0xda, 0xbf,
    0xf7, 0xde, 0x7b, 0x43, 0xa4, 0xda, 0x66, 0xe7, 0x69, 0xd8, 0x5b, 0xa9, 0x52, 0xe5, 0x9a, 0x35,
    0x6b, 0xa5, 0x1f, 0x84, 0x1c, 0xed, 0x08, 0x47, 0x4c, 0x3c, 0xc4, 0xb4, 0x69, 0xd3, 0xe2, 0xf7,
    0x74, 0xe9, 0xd2, 0x25, 0xd5, 0x99, 0xd4, 0xae, 0x5d, 0x27, 0xd5, 0xb3, 0xb1, 0x7b, 0xef, 0xdd,
    0x2a, 0xf3, 0x3b, 0xb6, 0x66, 0xcd, 0x9a, 0x4f, 0x3e, 0xf9, 0x24, 0x37, 0x77, 0x52, 0xc8, 0xc8,
    0xc3, 0x86, 0x6d, 0xca, 0xc8, 0xa7, 0x9c, 0x72, 0x6a, 0xaf, 0x5e, 0x47, 0xf6, 0xe8, 0xd1, 0x63,
    0xcf, 0x3d, 0x9b, 0x4e, 0x98, 0x30, 0x21, 0xae, 0xd9, 0xbf, 0x7f, 0xff, 0x22, 0x7e, 0xf4, 0x9f,
    0x7d, 0xf6, 0xe3, 0x8d, 0xed, 0xdb, 0xf7, 0xe7, 0x69, 0xc6, 0x27, 0xb7, 0x6a, 0xd5, 0xea, 0xa9,
    0xa7, 0x9e, 0x8a, 0x2b, 0x1f, 0x76, 0xd8, 0x11, 0x79, 0xba, 0xc5, 0xef, 0xbc, 0xf3, 0x1f, 0xd1,
    0xae, 0x5b, 0x6f, 0xbd, 0x2d, 0x1a, 0x53, 0x7d, 0xce, 0x39, 0x03, 0x07, 0x0e, 0x1c, 0xf4, 0xc6,
    0x1b, 0x53, 0xa3, 0xed, 0xaf, 0xbc, 0xf2, 0xca, 0xe6, 0x76, 0x5a, 0x2f, 0x5f, 0xbe, 0x5c, 0xfe,
    0x05, 0x00, 0x00, 0xb6, 0x6f, 0xfe, 0x5d, 0xb2, 0x64, 0xc9, 0xb8, 0x71, 0xe3, 0xc2, 0x3f, 0x8b,
    0xe2, 0xd9, 0x67, 0x9f, 0x7b, 0xf1, 0xc5, 0xf1, 0xab, 0x56, 0x7d, 0x53, 0xe8, 0xfc, 0x9b, 0x27,
    0x85, 0x55, 0xac, 0x58, 0xa9, 0x61, 0xc3, 0x46, 0xdd, 0xba, 0x1d, 0x10, 0xc2, 0x54, 0x6e, 0x6e,
    0x6e, 0x72, 0x2c, 0x5a, 0xbf, 0x7e, 0xfd, 0x25, 0x97, 0x5c, 0x92, 0xbe, 0x7b, 0x37, 0xec, 0xc8,
    0xc9, 0x39, 0xe4, 0x8b, 0x2f, 0xbe, 0x78, 0xe8, 0xa1, 0x87, 0x4f, 0x3b, 0xed, 0xf4, 0x54, 0x0f,
    0xf0, 0xc6, 0x8f, 0xf7, 0x3e, 0xfa, 0xe8, 0x63, 0x89, 0x87, 0x38, 0xef, 0xbc, 0xf3, 0xa2, 0xed,
    0x57, 0x5c, 0x71, 0x65, 0xaa, 0x74, 0x16, 0xd2, 0x7a, 0xbe, 0x27, 0x10, 0x36, 0xdd, 0x78, 0xe3,
    0x8d, 0xc5, 0xf2, 0x63, 0xc2, 0xaa, 0x55, 0xab, 0xe2, 0xd7, 0x9f, 0x7d, 0xf6, 0x59, 0x11, 0x47,
    0x80, 0xff, 0xf4, 0x5b, 0xf4, 0x5c, 0xaa, 0x1b, 0x98, 0x78, 0x8f, 0xe2, 0xfa, 0x21, 0xdb, 0x26,
    0x1e, 0x3a, 0xbc, 0xee, 0xd9, 0xb3, 0x67, 0xb4, 0x6b, 0xfa, 0xf4, 0xe9, 0x89, 0x4f, 0x49, 0xc7,
    0x83, 0xdb, 0xc3, 0x67, 0x97, 0x27, 0xff, 0x0e, 0x1b, 0x76, 0xf3, 0x3d, 0x69, 0xcb, 0x5d, 0x77,
    0xfd, 0xe3, 0xe1, 0x87, 0x1f, 0xfe, 0xe6, 0x9b, 0xd5, 0xf2, 0x2f, 0x00, 0x00, 0xc8, 0xbf, 0xc5,
    0x9b, 0x7f, 0x27, 0x4c, 0x98, 0x50, 0x5c, 0x73, 0x5e, 0xbd, 0xff, 0xfe, 0x7b, 0x45, 0xc9, 0xbf,
    0x09, 0x7b, 0xf3, 0x99, 0x6f, 0x2a, 0x44, 0xad, 0x99, 0x33, 0xdf, 0x4b, 0x1a, 0x84, 0x3c, 0x6b,
    0xeb, 0x10, 0xe2, 0xfc, 0x3b, 0x76, 0xff, 0xf3, 0x9f, 0xff, 0x24, 0xd6, 0x5f, 0xbb, 0x76, 0xdd,
    0xf0, 0xe1, 0xc3, 0x4f, 0x3a, 0xe9, 0xa4, 0x90, 0xc8, 0x12, 0xc7, 0x1e, 0xef, 0xb4, 0xd3, 0xce,
    0xd1, 0x8b, 0x31, 0x63, 0xc6, 0x26, 0xd6, 0x3f, 0xf0, 0xc0, 0x03, 0x93, 0xcf, 0xe4, 0x67, 0x3f,
    0x3b, 0x2c, 0x1e, 0xf7, 0x3b, 0x7b, 0xf6, 0xec, 0x1a, 0x35, 0x6a, 0x26, 0x5f, 0x6c, 0xd8, 0xd2,
    0xbe, 0x7d, 0x87, 0xb8, 0x5a, 0x28, 0x9f, 0x7f, 0xfe, 0xf9, 0x63, 0x8f, 0x3d, 0x36, 0x69, 0xd2,
    0xa4, 0x69, 0xd3, 0xa6, 0x7f, 0xfc, 0xf1, 0xc7, 0x21, 0x95, 0xaf, 0x5a, 0xf5, 0xcd, 0xf7, 0xdf,
    0x7f, 0x5f, 0xa0, 0x3e, 0xe2, 0xa6, 0x4d, 0x9b, 0x15, 0x7d, 0xf2, 0xab, 0xb8, 0xc1, 0xcb, 0x2f,
    0xbf, 0x3c, 0x93, 0x99, 0xca, 0x66, 0xcd, 0xfa, 0x28, 0xaa, 0xff, 0x97, 0xbf, 0xfc, 0xe5, 0xa7,
    0xf9, 0x37, 0x2b, 0x6e, 0xed, 0xbb, 0xef, 0xbe, 0xeb, 0xd8, 0xb1, 0x53, 0xfc, 0x3b, 0x46, 0xfb,
    0xf6, 0xed, 0xa3, 0xed, 0xaf, 0xbd, 0xf6, 0x5a, 0x9e, 0xfc, 0x9b, 0xc9, 0x17, 0x69, 0xd7, 0x5d,
    0xab, 0xc7, 0xbd, 0xff, 0xf2, 0x2f, 0x00, 0x00, 0xc8, 0xbf, 0xc5, 0x95, 0x7f, 0xa3, 0x84, 0x52,
    0xf4, 0x52, 0xab, 0x56, 0x9d, 0x8f, 0x3e, 0xfa, 0x28, 0x7d, 0xfe, 0x4d, 0x7c, 0xa8, 0x36, 0x6d,
    0xfe, 0xad, 0xf0, 0xd3, 0xa9, 0x96, 0x36, 0xe5, 0xac, 0x83, 0x0f, 0xce, 0x59, 0xb1, 0x62, 0x45,
    0x72, 0x2a, 0x0c, 0x09, 0xb4, 0x5e, 0xbd, 0xdd, 0x52, 0x1d, 0xee, 0xf5, 0xd7, 0x5f, 0xcf, 0x37,
    0x4b, 0x86, 0xa6, 0xde, 0x7f, 0xff, 0xfd, 0x87, 0x1e, 0x7a, 0x68, 0xd0, 0xa0, 0x73, 0x9b, 0x37,
    0x6f, 0xfe, 0xc4, 0x13, 0x4f, 0x8c, 0x1c, 0x79, 0x7f, 0x4e, 0x4e, 0x4e, 0x78, 0xcb, 0x9c, 0x39,
    0x73, 0xe2, 0x6a, 0xaf, 0xbe, 0xfa, 0x6a, 0xbe, 0xe7, 0x36, 0x74, 0xe8, 0xd5, 0x51, 0x85, 0x85,
    0x0b, 0x17, 0x36, 0x6b, 0xd6, 0x2c, 0xd5, 0xd1, 0x9b, 0x35, 0x6b, 0xbe, 0x70, 0xe1, 0xa2, 0xad,
    0xd1, 0x7b, 0x6d, 0xcf, 0x9e, 0x07, 0x47, 0x35, 0xeb, 0xd6, 0xad, 0xd7, 0xa8, 0xd1, 0xee, 0x6d,
    0xdb, 0xb6, 0xeb, 0xdc, 0xb9, 0xcb, 0x61, 0x87, 0x1d, 0x7e, 0xfc, 0xf1, 0xc7, 0xff, 0xe6, 0x37,
    0x17, 0x5d, 0x7f, 0xfd, 0x0d, 0xe1, 0x7c, 0xc2, 0xc7, 0x31, 0x7b, 0xf6, 0x7f, 0xd6, 0xae, 0x5d,
    0x93, 0x7c, 0xce, 0x43, 0x86, 0x0c, 0x29, 0xfa, 0xf2, 0x4c, 0x89, 0xdf, 0xa2, 0xa1, 0x43, 0xff,
    0x94, 0x49, 0xfe, 0x7d, 0xe9, 0xa5, 0x97, 0xa3, 0xfa, 0x77, 0xdd, 0x75, 0x57, 0xf2, 0xdd, 0xf8,
    0xe0, 0x83, 0x0f, 0xb7, 0x0e, 0xa5, 0x3e, 0x2e, 0xfe, 0x70, 0x3b, 0x75, 0xea, 0x94, 0x26, 0xff,
    0xee, 0xbf, 0x7f, 0x97, 0x1e, 0x3d, 0x7a, 0xe6, 0xfb, 0xa3, 0xc1, 0x55, 0x57, 0xfd, 0x31, 0x7c,
    0x9a, 0x3b, 0xed, 0x54, 0xf5, 0x8b, 0x2f, 0xbe, 0x90, 0x7f, 0x01, 0x00, 0x40, 0xfe, 0x2d, 0x89,
    0xfc, 0xdb, 0xba, 0x75, 0x9b, 0x8b, 0x2e, 0x1a, 0x3c, 0x70, 0xe0, 0xa0, 0x82, 0x3a, 0xf7, 0xdc,
    0xf3, 0xce, 0x38, 0xe3, 0x8c, 0xea, 0xd5, 0x6b, 0xd4, 0xa8, 0x51, 0x33, 0x7d, 0xfe, 0x8d, 0xb6,
    0x54, 0xae, 0x5c, 0x25, 0x8a, 0x90, 0xa9, 0xf2, 0x6f, 0xf4, 0x20, 0x70, 0x87, 0x0e, 0x1d, 0xe2,
    0x14, 0x1c, 0xfe, 0x1c, 0x75, 0xd4, 0xd1, 0x89, 0xe3, 0x81, 0x07, 0x0f, 0xbe, 0x38, 0xb1, 0x6b,
    0x75, 0xdd, 0xba, 0x6f, 0xf3, 0x1d, 0x15, 0x1c, 0xcd, 0x75, 0x1c, 0x27, 0xd0, 0xf9, 0xf3, 0xe7,
    0x85, 0x8b, 0x4d, 0x7c, 0x63, 0x72, 0x79, 0xfa, 0xe9, 0x31, 0xe1, 0x42, 0x12, 0xb7, 0xb4, 0x69,
    0xb3, 0x4f, 0x72, 0xe8, 0x8b, 0x4f, 0x7e, 0xd5, 0xaa, 0x95, 0xd1, 0x93, 0xc8, 0xa9, 0xee, 0x73,
    0x28, 0x89, 0x9d, 0xbc, 0xe1, 0x3e, 0x67, 0xfe, 0x93, 0x42, 0xd3, 0xa6, 0x3f, 0xce, 0x86, 0xfd,
    0xef, 0x7f, 0xff, 0xbb, 0x58, 0xd6, 0x26, 0x2e, 0x44, 0xfe, 0x1d, 0x3b, 0x76, 0x5c, 0x54, 0x7f,
    0xcc, 0x98, 0x31, 0xc9, 0xb7, 0x22, 0x1e, 0xe6, 0x3d, 0x6c, 0xd8, 0xb0, 0x4c, 0xf2, 0x6f, 0x9d,
    0x3a, 0x75, 0xc2, 0xdf, 0xab, 0x57, 0x7f, 0xd3, 0xb0, 0x61, 0xa3, 0x3c, 0x9f, 0x7b, 0x8b, 0x16,
    0x2d, 0xa3, 0x3a, 0xb7, 0xdd, 0x76, 0xeb, 0xfc, 0xf9, 0xf3, 0xe5, 0x5f, 0x00, 0x00, 0x90, 0x7f,
    0x4b, 0x22, 0xff, 0xfe, 0xe6, 0x37, 0x17, 0x15, 0xe5, 0x19, 0xd5, 0x10, 0xeb, 0xaa, 0x55, 0xdb,
    0x25, 0x4d, 0xfe, 0x8d, 0x02, 0xdd, 0x53, 0x4f, 0x3d, 0x35, 0x78, 0xf0, 0xe0, 0x34, 0xf9, 0x37,
    0xbc, 0xa8, 0x52, 0x65, 0xa7, 0xcd, 0x0f, 0xfc, 0x6e, 0x18, 0x3e, 0x7c, 0x44, 0x54, 0xf3, 0xd7,
    0xbf, 0x1e, 0x10, 0xd7, 0x5c, 0xbd, 0x7a, 0x75, 0xe7, 0xce, 0x5d, 0xc2, 0xc6, 0x90, 0x9e, 0xd6,
    0xaf, 0xff, 0x31, 0x57, 0x8e, 0x1a, 0x35, 0x2a, 0xd5, 0xba, 0xbd, 0x37, 0xdc, 0x70, 0x43, 0x54,
    0xe7, 0x93, 0x4f, 0x3e, 0xad, 0x5d, 0xbb, 0x4e, 0xd3, 0xa6, 0xcd, 0x0e, 0x39, 0xe4, 0x90, 0xeb,
    0xaf, 0xbf, 0x21, 0x79, 0xb1, 0x9e, 0x50, 0x42, 0x70, 0x0b, 0x6f, 0x79, 0xe1, 0x85, 0x17, 0xe2,
    0x2d, 0x77, 0xdd, 0x75, 0x77, 0xf2, 0xd2, 0xb7, 0xfb, 0xef, 0xbf, 0x7f, 0xfc, 0x18, 0x72, 0xa7,
    0x4e, 0xfb, 0xa7, 0x9f, 0x05, 0xfa, 0xd8, 0x63, 0xfb, 0xc6, 0xad, 0xfd, 0xe7, 0x3f, 0x1f, 0x57,
    0xad, 0x5a, 0x2d, 0x93, 0xd4, 0x59, 0xa9, 0x52, 0xe5, 0x19, 0x33, 0x66, 0x6c, 0xed, 0x3b, 0x5e,
    0x93, 0xc9, 0x8a, 0xcf, 0x19, 0xc6, 0xea, 0xa4, 0x0e, 0xe5, 0x6d, 0x94, 0xfb, 0xee, 0xbb, 0x2f,
    0xaa, 0xff, 0xf2, 0xcb, 0x2f, 0x27, 0x7f, 0xac, 0xe7, 0x9d, 0x77, 0x5e, 0xb4, 0xf7, 0xa9, 0xa7,
    0x9e, 0xce, 0x24, 0xff, 0x7e, 0xf6, 0xd9, 0x67, 0xd1, 0x8b, 0x97, 0x5e, 0x7a, 0x39, 0xe1, 0x11,
    0xec, 0x4d, 0xe5, 0xd9, 0x67, 0x9f, 0x4d, 0x1c, 0xec, 0x2d, 0xff, 0x02, 0x00, 0x40, 0xb9, 0x0c,
    0xb6, 0x05, 0x4d, 0x2e, 0x63, 0xc7, 0x8e, 0xcb, 0xfc, 0x5d, 0x99, 0xe4, 0xdf, 0xf3, 0xcf, 0xbf,
    0xb0, 0xd0, 0xe1, 0x37, 0x64, 0xc0, 0xe8, 0x71, 0xda, 0x54, 0xf9, 0x37, 0x3a, 0x8b, 0x11, 0x23,
    0xee, 0x8d, 0xf6, 0xd6, 0xac, 0x59, 0x3b, 0xd5, 0xfc, 0x57, 0x15, 0x2b, 0x56, 0x4a, 0x6c, 0xf9,
    0x87, 0x1f, 0xbe, 0xff, 0xd5, 0xaf, 0xfa, 0x67, 0x67, 0x37, 0x8c, 0x06, 0xd9, 0xae, 0x58, 0xb1,
    0x22, 0xa4, 0xc2, 0xb8, 0x53, 0x38, 0xfc, 0xfd, 0xd6, 0x5b, 0x6f, 0xc5, 0x95, 0xa3, 0x64, 0x9d,
    0xef, 0xbd, 0x8d, 0xeb, 0xdc, 0x71, 0xc7, 0x1d, 0x79, 0x6e, 0x4e, 0xcd, 0x9a, 0xb5, 0xe2, 0xbd,
    0x9f, 0x7e, 0xfa, 0x69, 0xb4, 0xb1, 0x71, 0xe3, 0x3d, 0xe2, 0xb1, 0xd6, 0x8b, 0x16, 0x2d, 0xda,
    0x63, 0x8f, 0x26, 0x79, 0x2e, 0x27, 0x71, 0x9d, 0xe2, 0xee, 0xdd, 0x7b, 0xa4, 0xcd, 0xbf, 0x59,
    0x9b, 0x23, 0xfc, 0xaf, 0xe3, 0xfa, 0x6f, 0xbe, 0x39, 0x3d, 0xfd, 0x1c, 0x56, 0x5b, 0x97, 0x82,
    0x1a, 0x93, 0xe1, 0x21, 0xe2, 0xb3, 0x6a, 0xdf, 0xbe, 0xfd, 0x0f, 0x3f, 0xfc, 0xb0, 0x68, 0xd1,
    0xe2, 0x34, 0xbe, 0xfc, 0xf2, 0xcb, 0xb8, 0xd9, 0x6f, 0xbe, 0xf9, 0x66, 0xfe, 0xfc, 0x05, 0x69,
    0x2a, 0x2f, 0x5b, 0xb6, 0x7c, 0xd4, 0xa8, 0xd1, 0xb7, 0xdc, 0x32, 0x2c, 0xaa, 0xff, 0xce, 0x3b,
    0xef, 0x24, 0xe7, 0xdf, 0xc3, 0x0f, 0xef, 0x15, 0xed, 0xfd, 0xf0, 0xc3, 0x59, 0x99, 0xe4, 0xdf,
    0xeb, 0xaf, 0xbf, 0x21, 0x79, 0x44, 0x77, 0xf8, 0xf3, 0xf3, 0x9f, 0xff, 0x3c, 0xde, 0x7e, 0xc1,
    0x05, 0xbf, 0xf9, 0xe0, 0x83, 0x0f, 0xe4, 0x5f, 0x00, 0x00, 0x28, 0x7f, 0xe1, 0x37, 0x84, 0xa9,
    0x8b, 0x2e, 0x1a, 0x7c, 0xce, 0x39, 0x83, 0xd2, 0xeb, 0xd7, 0xef, 0x84, 0x38, 0x20, 0xcc, 0x98,
    0x31, 0xe3, 0xa4, 0x93, 0x4e, 0x4e, 0x5f, 0x7f, 0xd0, 0xa0, 0x73, 0xcf, 0x38, 0xe3, 0x8c, 0x5a,
    0xb5, 0x6a, 0xe7, 0x9b, 0x0a, 0xf3, 0xe4, 0xdf, 0x9e, 0x3d, 0x0f, 0x7e, 0xe4, 0x91, 0x87, 0xf3,
    0xcc, 0xc4, 0x7b, 0xf7, 0xdd, 0x77, 0xdf, 0x79, 0xe7, 0x9d, 0xf1, 0x48, 0xd4, 0xdc, 0xdc, 0xdc,
    0xbf, 0xff, 0xfd, 0xef, 0xd1, 0xae, 0xdb, 0x6f, 0xbf, 0xfd, 0xfa, 0xeb, 0xaf, 0x0f, 0x71, 0x72,
    0xc4, 0x88, 0x11, 0xb7, 0xdd, 0x76, 0xfb, 0x6e, 0xbb, 0xd5, 0xdf, 0x75, 0xd7, 0x1a, 0x69, 0xf2,
    0x6f, 0xc7, 0x8e, 0x9d, 0xe2, 0x93, 0x1f, 0x3d, 0x7a, 0x74, 0xf4, 0x3c, 0x6f, 0x72, 0xfe, 0xad,
    0x5a, 0xb5, 0x5a, 0x1c, 0x93, 0xe3, 0xf2, 0x87, 0x3f, 0x5c, 0x16, 0x76, 0x8d, 0x1a, 0x35, 0x2a,
    0x71, 0x28, 0x72, 0x14, 0x9a, 0x6a, 0xd5, 0xaa, 0x93, 0x58, 0x33, 0xd5, 0x28, 0xe8, 0x9b, 0x6f,
    0x1e, 0x96, 0x6f, 0x9d, 0xf0, 0x22, 0xb4, 0x19, 0xef, 0x3a, 0xeb, 0xac, 0xb3, 0xe3, 0x5c, 0x9c,
    0x38, 0x11, 0x56, 0x8f, 0x1e, 0x07, 0xe5, 0xb9, 0x9c, 0xfa, 0xf5, 0x1b, 0xc4, 0x7b, 0x73, 0x72,
    0x0e, 0xdd, 0xe6, 0x64, 0x5f, 0xa1, 0x24, 0x46, 0xf5, 0x93, 0x4e, 0x3a, 0x29, 0xfd, 0xb4, 0xd5,
    0x47, 0x1e, 0x79, 0x54, 0x5c, 0xf9, 0x89, 0x27, 0x46, 0x65, 0x32, 0xf2, 0x39, 0xb1, 0x57, 0xba,
    0x18, 0xcb, 0xeb, 0xaf, 0xbf, 0xd1, 0xaf, 0x5f, 0xbf, 0x3b, 0xee, 0xb8, 0x33, 0xe4, 0xd3, 0x76,
    0xed, 0xda, 0x25, 0xe7, 0xdf, 0x6e, 0xdd, 0x0e, 0x88, 0x6a, 0x7e, 0xf9, 0xe5, 0xbc, 0xf8, 0xee,
    0xed, 0xbd, 0xf7, 0xde, 0x69, 0x9e, 0xff, 0x5d, 0xb0, 0x60, 0x61, 0xf4, 0x7a, 0xe5, 0xca, 0x95,
    0xd9, 0xd9, 0x0d, 0xa3, 0xb7, 0x7c, 0xfe, 0xf9, 0xe7, 0xd1, 0xc6, 0x2f, 0xbe, 0xf8, 0xa2, 0x52,
    0xa5, 0xca, 0x9e, 0xff, 0x05, 0x00, 0x80, 0x72, 0x99, 0x7f, 0x7f, 0xf1, 0x8b, 0x5f, 0x94, 0xdc,
    0x52, 0xbc, 0xed, 0xda, 0xed, 0x9b, 0x49, 0xfe, 0x4d, 0x53, 0x5e, 0x7a, 0xe9, 0xa5, 0xa8, 0xe6,
    0xc9, 0x27, 0x9f, 0x12, 0x6f, 0x6c, 0xdd, 0xba, 0x4d, 0xf4, 0x34, 0x68, 0x26, 0xf3, 0x5f, 0x45,
    0x59, 0xf5, 0xba, 0xeb, 0xae, 0x8b, 0xcf, 0xaa, 0x57, 0xaf, 0x5e, 0x9d, 0x3b, 0x77, 0x4d, 0xca,
    0xbf, 0x5b, 0xa6, 0x7d, 0xde, 0x65, 0x97, 0xea, 0xf1, 0xd0, 0xdf, 0xad, 0x43, 0x97, 0x3f, 0x4e,
    0x35, 0xbc, 0xf9, 0xd4, 0x53, 0x4f, 0x8d, 0xab, 0x0d, 0x1b, 0x76, 0x4b, 0x72, 0x54, 0x0c, 0xff,
    0xde, 0x63, 0x8f, 0x26, 0xf1, 0x63, 0xbf, 0x97, 0x5e, 0xfa, 0x7f, 0x09, 0x3d, 0xc8, 0x15, 0x26,
    0x4c, 0x18, 0xbf, 0x75, 0x2a, 0xe9, 0x8f, 0xe2, 0x91, 0xc9, 0xe1, 0xef, 0xb6, 0x6d, 0xdb, 0xc6,
    0xcd, 0xfe, 0xf9, 0xcf, 0x7f, 0x4e, 0xea, 0xce, 0xfe, 0xb1, 0x4f, 0xb9, 0x77, 0xef, 0xa3, 0x33,
    0xe9, 0x9c, 0xad, 0x51, 0xa3, 0xe6, 0xbc, 0x79, 0xf3, 0xe3, 0x77, 0x75, 0xee, 0xdc, 0x39, 0x55,
    0xd7, 0xfc, 0x01, 0x07, 0x1c, 0x10, 0x57, 0xcb, 0xcd, 0x9d, 0x94, 0xe1, 0x82, 0x47, 0x89, 0xbd,
    0xae, 0xc5, 0x58, 0xde, 0x7e, 0xfb, 0x9d, 0x34, 0x63, 0x09, 0x36, 0x77, 0x3a, 0x77, 0x5c, 0xb7,
    0x6e, 0x5d, 0x34, 0xc1, 0xd7, 0x90, 0x21, 0x43, 0x86, 0x0e, 0x1d, 0x7a, 0xe5, 0x95, 0x57, 0xfe,
    0xe3, 0x1f, 0x77, 0xa5, 0xc9, 0xbf, 0x4d, 0x9b, 0x36, 0x4b, 0x68, 0xff, 0xed, 0xb0, 0xe5, 0xac,
    0xb3, 0xce, 0x4e, 0xfc, 0xc6, 0xd6, 0xa9, 0x53, 0x77, 0xde, 0xbc, 0x2f, 0xe5, 0x5f, 0x00, 0x00,
    0x28, 0x7f, 0xf9, 0xb7, 0x4f, 0x9f, 0x3e, 0x25, 0x14, 0x7e, 0x43, 0xe8, 0x88, 0x26, 0x5c, 0xca,
    0x24, 0xff, 0xa6, 0xea, 0xb8, 0x0c, 0x15, 0x12, 0x97, 0x7f, 0x8d, 0xca, 0xa2, 0x45, 0x9b, 0x26,
    0x95, 0x9a, 0x37, 0x6f, 0x5e, 0xef, 0xde, 0xbd, 0x33, 0x99, 0xff, 0x39, 0xaa, 0xb3, 0x61, 0xc3,
    0x86, 0xa8, 0xc2, 0x7b, 0xef, 0xcd, 0x0c, 0x99, 0x34, 0x4f, 0x9f, 0x6c, 0x28, 0x2d, 0x5b, 0xb6,
    0x8c, 0x93, 0xd6, 0x9f, 0xfe, 0xf4, 0xa7, 0xc4, 0x6b, 0x99, 0x36, 0x6d, 0x7a, 0xf5, 0xea, 0x35,
    0x92, 0x9b, 0xad, 0x5c, 0xb9, 0x4a, 0xbc, 0xc8, 0xd1, 0x07, 0x1f, 0x7c, 0xb0, 0xf3, 0xce, 0x55,
    0xf3, 0x3d, 0xf4, 0xd3, 0x4f, 0x3f, 0xbd, 0xb5, 0x9d, 0x69, 0xf1, 0xe1, 0xf6, 0xda, 0xab, 0xc5,
    0xea, 0xd5, 0x5b, 0xd6, 0x99, 0xbd, 0xe6, 0x9a, 0x6b, 0xf3, 0x3c, 0x8e, 0x9a, 0x67, 0xee, 0xa9,
    0xd4, 0xf9, 0xb7, 0x77, 0x06, 0xf9, 0x77, 0x53, 0xdc, 0x3e, 0xfe, 0xf8, 0xe3, 0x13, 0x57, 0x6e,
    0x4a, 0x95, 0x28, 0xc3, 0x9d, 0x99, 0x30, 0x61, 0xcb, 0x6f, 0x0e, 0x75, 0xeb, 0xd6, 0xcb, 0x30,
    0xfd, 0x25, 0xe6, 0xdf, 0xb9, 0x73, 0xe7, 0x86, 0x2f, 0x55, 0xcf, 0x9e, 0x3d, 0x0f, 0x49, 0x2a,
    0x89, 0xfd, 0xdd, 0x23, 0x47, 0xde, 0xd7, 0xb9, 0x73, 0x97, 0xe4, 0x3a, 0x5d, 0xbb, 0x76, 0xbb,
    0xe9, 0xa6, 0x9b, 0x13, 0xf3, 0x6f, 0x9a, 0x83, 0xb6, 0x6a, 0xd5, 0x66, 0xd9, 0xb2, 0x65, 0xa9,
    0xbe, 0x81, 0xa9, 0xd6, 0x3f, 0xfa, 0xeb, 0x5f, 0xff, 0x16, 0xd7, 0x39, 0xe1, 0x84, 0x5f, 0xbe,
    0xf9, 0xe6, 0xdb, 0xd1, 0xeb, 0x27, 0x9f, 0x7c, 0x32, 0xec, 0x6d, 0xd4, 0xa8, 0xb1, 0xfc, 0x0b,
    0x00, 0x00, 0xe5, 0x3e, 0xff, 0x4e, 0x99, 0xf2, 0xaf, 0x57, 0x5f, 0x7d, 0xf5, 0xb5, 0xfc, 0x4a,
    0xe2, 0xa4, 0x4c, 0x4b, 0x96, 0x2c, 0x99, 0x30, 0x61, 0x42, 0xbe, 0xd5, 0x5e, 0x79, 0xe5, 0x95,
    0x99, 0x33, 0x67, 0x96, 0x68, 0xfe, 0x0d, 0x87, 0x8e, 0xcf, 0xe4, 0xf7, 0xbf, 0xff, 0x7d, 0x86,
    0xeb, 0x1f, 0xe5, 0x99, 0xc6, 0xf9, 0xba, 0xeb, 0xae, 0x8b, 0x27, 0x46, 0x8e, 0x5a, 0xb8, 0xf7,
    0xde, 0x4d, 0xf3, 0x2c, 0x9d, 0x72, 0xca, 0x8f, 0xbd, 0xcc, 0x47, 0x1e, 0x79, 0xd4, 0xaa, 0x55,
    0xab, 0xe2, 0xb7, 0x7c, 0xf5, 0xd5, 0xd7, 0xf9, 0xf6, 0x50, 0xf7, 0xed, 0xfb, 0xf3, 0xf4, 0x69,
    0x34, 0x9a, 0x2f, 0x2b, 0xae, 0x73, 0xf8, 0xe1, 0x87, 0x47, 0x6f, 0x1c, 0x39, 0x72, 0x64, 0xaa,
    0xb1, 0xd3, 0xd1, 0x6c, 0x5d, 0xd1, 0xae, 0x10, 0xdb, 0x93, 0x33, 0x75, 0xfc, 0xc6, 0x33, 0xce,
    0x38, 0x33, 0xb3, 0xfe, 0xd9, 0xac, 0xcd, 0xb7, 0xfd, 0xb9, 0x84, 0x5b, 0xf7, 0x87, 0x7c, 0x07,
    0x36, 0x47, 0x67, 0xd2, 0xbf, 0x7f, 0xff, 0x9f, 0xfd, 0xec, 0x67, 0x99, 0x47, 0xbf, 0xc4, 0xfc,
    0xfb, 0xe1, 0x87, 0x1f, 0x46, 0xbf, 0x03, 0xa4, 0x7f, 0x8a, 0xfc, 0x8a, 0x2b, 0xae, 0x48, 0x55,
    0x27, 0x5c, 0x54, 0x86, 0xf9, 0x77, 0xef, 0xbd, 0x5b, 0xa5, 0x99, 0x52, 0x3b, 0xcd, 0xfa, 0xbf,
    0x53, 0xa7, 0x4e, 0x4d, 0xae, 0x1f, 0xed, 0xda, 0x7d, 0xf7, 0x3d, 0xe4, 0x5f, 0x00, 0x00, 0x28,
    0xf7, 0xf9, 0xb7, 0x56, 0xad, 0x5a, 0x45, 0x9f, 0xff, 0xaa, 0x57, 0xaf, 0x23, 0x4b, 0x2e, 0xff,
    0x0e, 0x1f, 0x3e, 0x22, 0x3e, 0x8d, 0x9b, 0x6e, 0xba, 0x29, 0xf3, 0xf5, 0x7f, 0xa3, 0x6a, 0xd3,
    0xa7, 0x4f, 0x8f, 0x27, 0xf8, 0x4d, 0xcc, 0xbf, 0x89, 0xd3, 0x22, 0x9d, 0x78, 0xe2, 0x49, 0xf1,
    0x10, 0xe5, 0x10, 0xaf, 0x12, 0xf3, 0xd1, 0x2b, 0xaf, 0x4c, 0x3c, 0xfd, 0xf4, 0x33, 0xc2, 0x99,
    0xc4, 0x8f, 0x39, 0x9f, 0x79, 0xe6, 0x59, 0x89, 0x93, 0x57, 0xdf, 0x77, 0xdf, 0x7d, 0xf9, 0x1d,
    0x7a, 0x53, 0x53, 0x6b, 0xd7, 0xae, 0xfd, 0xe9, 0x94, 0xce, 0x15, 0xd2, 0xbc, 0x2b, 0xfc, 0xf3,
    0x92, 0x4b, 0x2e, 0xf9, 0x69, 0x2e, 0xcb, 0xca, 0x37, 0xff, 0x0e, 0x1c, 0x38, 0x28, 0xf3, 0x2e,
    0xda, 0x70, 0x39, 0xf1, 0x69, 0xac, 0x5c, 0xb9, 0x32, 0xcf, 0x1a, 0x40, 0xc9, 0xb7, 0xab, 0x40,
    0x5f, 0xa4, 0x38, 0xff, 0x86, 0x0f, 0x22, 0x7c, 0x1c, 0xa9, 0x3e, 0xd3, 0x6d, 0xae, 0x7f, 0x14,
    0x36, 0x86, 0x8b, 0xca, 0x30, 0xff, 0x86, 0xac, 0x1a, 0xcf, 0xa9, 0x35, 0x7a, 0xf4, 0x93, 0xe1,
    0x7b, 0xf5, 0xcc, 0x33, 0xcf, 0xe6, 0xe6, 0x4e, 0x4a, 0x9b, 0x7f, 0xb3, 0xf2, 0x3c, 0x79, 0xbd,
    0xf5, 0x7c, 0xae, 0x96, 0x7f, 0x01, 0x00, 0x60, 0xc7, 0xc9, 0xbf, 0xf5, 0xeb, 0xd7, 0xcf, 0x24,
    0xff, 0x46, 0xeb, 0x1f, 0xa5, 0x2a, 0xc7, 0x1c, 0xd3, 0xa7, 0x24, 0xf2, 0xef, 0xa9, 0xa7, 0xfe,
    0xba, 0x67, 0xcf, 0x83, 0xe3, 0x73, 0x78, 0xec, 0xb1, 0x27, 0xe2, 0x37, 0x66, 0x92, 0x7f, 0xa3,
    0x6a, 0x89, 0x6b, 0xda, 0xc6, 0xe5, 0xf1, 0xc7, 0x1f, 0x8f, 0x5f, 0x2f, 0x5d, 0xba, 0xb4, 0x77,
    0xef, 0x63, 0x7e, 0xba, 0x0c, 0x6e, 0xb3, 0xa5, 0x4b, 0x97, 0x64, 0x38, 0xe4, 0xfb, 0x85, 0x17,
    0x5e, 0x4c, 0x75, 0xe8, 0x21, 0x43, 0x86, 0xe4, 0xe9, 0x67, 0xac, 0x5c, 0xb9, 0x4a, 0xc8, 0x5c,
    0xb3, 0x67, 0xcf, 0x4e, 0x5e, 0x5d, 0x28, 0xfc, 0xf3, 0xd0, 0x43, 0x7f, 0x96, 0xf0, 0xbb, 0x44,
    0xed, 0x3c, 0xbd, 0xc3, 0xf1, 0xae, 0x8b, 0x2f, 0xbe, 0x38, 0xe3, 0xfc, 0xbb, 0x29, 0xf7, 0x9d,
    0x76, 0xda, 0x69, 0x09, 0x83, 0xba, 0xa7, 0x15, 0xcb, 0xaa, 0xbe, 0xdb, 0x31, 0xff, 0x36, 0x6e,
    0xbc, 0x7b, 0x9c, 0x7f, 0xe3, 0x8f, 0xac, 0x79, 0xf3, 0xe6, 0x69, 0xf2, 0x6f, 0xd6, 0x8f, 0x4b,
    0x53, 0xfd, 0x25, 0x3e, 0x99, 0x7f, 0xfd, 0xeb, 0x5f, 0xf1, 0x57, 0x4e, 0xfe, 0x05, 0x00, 0x80,
    0x1d, 0x21, 0xff, 0xa6, 0xf9, 0x7f, 0xfb, 0x19, 0xae, 0xff, 0xbb, 0xb9, 0xc1, 0x63, 0x0b, 0x91,
    0x7f, 0x53, 0x95, 0x89, 0x13, 0x27, 0x46, 0x35, 0x07, 0x0c, 0x38, 0x3d, 0xfc, 0xf3, 0x82, 0x0b,
    0x2e, 0x08, 0xaf, 0x9f, 0x7f, 0xfe, 0xf9, 0xc4, 0x39, 0x91, 0x32, 0xce, 0xbf, 0x9b, 0x52, 0xcf,
    0xc7, 0x1f, 0x7f, 0x92, 0x2a, 0xbd, 0xae, 0x5d, 0xbb, 0x36, 0xfa, 0x05, 0xe0, 0x81, 0x07, 0x1e,
    0x0c, 0x39, 0x31, 0x3e, 0x44, 0xfb, 0xf6, 0xed, 0x33, 0xcc, 0xbf, 0xd1, 0xaa, 0xb2, 0xf9, 0xde,
    0x96, 0x0e, 0x1d, 0x3a, 0xae, 0x5f, 0xbf, 0x3e, 0xaa, 0x16, 0xb2, 0x6d, 0x42, 0xcf, 0x75, 0xed,
    0xe8, 0xdc, 0xf2, 0xd4, 0xef, 0xda, 0xb5, 0x5b, 0xdc, 0xec, 0x5e, 0x7b, 0xed, 0x95, 0x2a, 0xff,
    0x5e, 0x7d, 0xf5, 0xd5, 0x05, 0x1a, 0xa5, 0x1c, 0x4a, 0xfc, 0xd0, 0x71, 0x28, 0xfb, 0xed, 0xd7,
    0xbe, 0x58, 0xf2, 0x5d, 0x62, 0xfe, 0x9d, 0x35, 0x6b, 0xd6, 0x2e, 0xbb, 0xec, 0xba, 0xcd, 0x5f,
    0x51, 0xae, 0xbc, 0xf2, 0xca, 0x54, 0x75, 0xce, 0x3c, 0xf3, 0xec, 0xcc, 0xfb, 0x7f, 0xe3, 0xac,
    0x9a, 0xc9, 0xfa, 0x47, 0x89, 0x93, 0x6f, 0xb7, 0x68, 0xd1, 0x32, 0x7e, 0x24, 0xfc, 0xaf, 0x7f,
    0xfd, 0x6b, 0xdc, 0x35, 0x2c, 0xff, 0x02, 0x00, 0x80, 0xfc, 0x5b, 0xa2, 0xf9, 0xb7, 0x7a, 0xf5,
    0xea, 0xbd, 0x7a, 0x1d, 0x99, 0x38, 0x0f, 0x52, 0x4e, 0x4e, 0x4e, 0xf7, 0xee, 0xdd, 0xdf, 0x79,
    0xe7, 0x9d, 0xa8, 0xe6, 0x8d, 0x37, 0xde, 0xd4, 0xa5, 0x4b, 0xd7, 0x76, 0xed, 0xda, 0x9d, 0x7e,
    0xfa, 0x19, 0xe1, 0x45, 0x8f, 0x1e, 0x07, 0x85, 0x14, 0x19, 0xad, 0x0d, 0x94, 0x61, 0xfe, 0xcd,
    0xda, 0xb2, 0x62, 0xec, 0x11, 0xf9, 0x46, 0xd7, 0x47, 0x1e, 0x79, 0x24, 0x6a, 0x6a, 0xd8, 0xb0,
    0x5b, 0xe2, 0x8d, 0x77, 0xde, 0xf9, 0x8f, 0xa8, 0x73, 0xf6, 0x9c, 0x73, 0x06, 0x26, 0x3e, 0xfe,
    0xfc, 0xcc, 0x33, 0xcf, 0x3c, 0xfb, 0xec, 0x73, 0xe1, 0x2a, 0x12, 0xbd, 0xfc, 0xf2, 0xcb, 0x7f,
    0xfa, 0xd3, 0xd0, 0x34, 0x7d, 0xd9, 0x6f, 0xbc, 0xf1, 0x46, 0xd4, 0xc2, 0x8b, 0x2f, 0x8e, 0xdf,
    0x9a, 0xb6, 0xb2, 0x52, 0x3d, 0x84, 0x9b, 0xf8, 0x64, 0x6b, 0x08, 0x74, 0x79, 0xf2, 0xef, 0xfc,
    0xf9, 0x0b, 0xb6, 0xf6, 0xa2, 0x0e, 0x4d, 0x9e, 0xec, 0x3a, 0x7d, 0xe9, 0xd9, 0xb3, 0x67, 0x7c,
    0x2d, 0xb3, 0x67, 0xcf, 0xce, 0x2a, 0xc8, 0x1a, 0xd0, 0x3f, 0x99, 0x8c, 0x39, 0x45, 0xfe, 0xfd,
    0xf4, 0xd3, 0x4f, 0xc3, 0x07, 0x14, 0xee, 0x5b, 0xf8, 0xf4, 0xf3, 0xa8, 0x51, 0xe3, 0xc7, 0xf5,
    0x8e, 0xff, 0xf6, 0xb7, 0xbf, 0x35, 0x6e, 0xbc, 0x7b, 0x72, 0x9d, 0x3d, 0xf6, 0x68, 0x72, 0xe5,
    0x95, 0x7f, 0x2c, 0xd1, 0xfc, 0x1b, 0xdd, 0xa5, 0x78, 0x68, 0x41, 0xf4, 0xd3, 0xc7, 0x3e, 0xfb,
    0xb4, 0xd5, 0xff, 0x0b, 0x00, 0x00, 0xf2, 0x6f, 0x29, 0xe4, 0xdf, 0x2e, 0x5d, 0xba, 0x14, 0x6a,
    0x8a, 0xe9, 0x15, 0x05, 0xcd, 0xbf, 0x3b, 0xef, 0x5c, 0xf5, 0xa3, 0x8f, 0x66, 0xe5, 0x69, 0xe7,
    0xde, 0x7b, 0xef, 0x8b, 0xda, 0x39, 0xed, 0xb4, 0xd3, 0xf3, 0xec, 0x5a, 0xbd, 0x7a, 0xf5, 0xf8,
    0xf1, 0xe3, 0x5b, 0xb6, 0x6c, 0xf9, 0xd2, 0x4b, 0x2f, 0x47, 0x5b, 0xd6, 0xaf, 0x5f, 0xdf, 0xb8,
    0x71, 0xe3, 0xd4, 0xb1, 0x30, 0x6f, 0xec, 0x8d, 0x4b, 0x3c, 0xad, 0xf1, 0x97, 0x5f, 0x7e, 0xb9,
    0xdb, 0x6e, 0xf5, 0xd3, 0xb4, 0x10, 0xfe, 0x6e, 0xd2, 0x64, 0xcf, 0x78, 0xed, 0xe3, 0xee, 0xdd,
    0xbb, 0xe7, 0xc9, 0xbf, 0x8b, 0x17, 0x7f, 0x15, 0xed, 0xba, 0xe3, 0x8e, 0x3b, 0xf2, 0xac, 0x4a,
    0x5c, 0xa7, 0x4e, 0xbd, 0x86, 0x0d, 0x1b, 0x36, 0x48, 0x51, 0x76, 0xdb, 0x5c, 0xe2, 0x24, 0xbe,
    0xb9, 0x63, 0xfd, 0xb4, 0x9a, 0x35, 0x6b, 0x36, 0xc8, 0xb8, 0x64, 0x67, 0x67, 0x6f, 0x3e, 0xf9,
    0xac, 0x3c, 0x8f, 0x24, 0xc7, 0xa9, 0xf3, 0x87, 0x1f, 0x7e, 0x58, 0xb6, 0x6c, 0xf9, 0xb2, 0xf0,
    0x27, 0xa9, 0x7c, 0xfd, 0xf5, 0xd7, 0x89, 0x91, 0x73, 0xe9, 0xd2, 0xa5, 0xc9, 0x75, 0xc2, 0xc6,
    0xb8, 0x87, 0xba, 0xc4, 0xf2, 0x6f, 0x3e, 0x23, 0xe1, 0x6f, 0xbf, 0xfd, 0xaf, 0xf2, 0x2f, 0x00,
    0x00, 0xc8, 0xbf, 0x65, 0x36, 0xff, 0xae, 0x5c, 0xb9, 0xaa, 0x40, 0xf9, 0x37, 0x6b, 0xcb, 0xa3,
    0xb8, 0xbf, 0x4b, 0x6c, 0x24, 0x71, 0x34, 0x72, 0x95, 0x2a, 0x3b, 0xe5, 0xe4, 0x1c, 0x3a, 0x7a,
    0xf4, 0xe8, 0xff, 0xfe, 0xf7, 0xbf, 0xc9, 0xa3, 0xa3, 0x43, 0x6e, 0x1d, 0x35, 0x6a, 0xd4, 0x4d,
    0x37, 0xdd, 0x14, 0xf5, 0x15, 0x6e, 0xf3, 0xde, 0x76, 0xec, 0xd8, 0xa9, 0x4b, 0x97, 0xae, 0x9d,
    0x3b, 0x77, 0x09, 0xf6, 0xdd, 0x77, 0xbf, 0xfe, 0xfd, 0xfb, 0xc7, 0xad, 0xfd, 0xee, 0x77, 0xbf,
    0x6b, 0xd7, 0x6e, 0xdf, 0x68, 0x57, 0xec, 0x80, 0x03, 0x0e, 0x6c, 0xdc, 0x78, 0xf7, 0xe8, 0x4c,
    0x12, 0x9f, 0x6c, 0xed, 0xdb, 0xf7, 0xb8, 0x3c, 0xf9, 0x77, 0xf6, 0xec, 0x2d, 0x8b, 0x2e, 0x8d,
    0x18, 0x31, 0x22, 0x71, 0x4c, 0x6f, 0x28, 0xef, 0xbd, 0xf7, 0xde, 0xc6, 0x12, 0x2e, 0x4b, 0x96,
    0x2c, 0xa9, 0x57, 0x6f, 0xb7, 0x3c, 0xa7, 0x54, 0x72, 0xeb, 0xff, 0x66, 0x9e, 0x7f, 0xa3, 0xd2,
    0xa2, 0x45, 0x8b, 0x6d, 0xcd, 0xff, 0x5c, 0x31, 0xbe, 0x4b, 0x13, 0x27, 0x4e, 0x8c, 0xe3, 0x76,
    0xb4, 0x04, 0xb3, 0xfc, 0x0b, 0x00, 0x00, 0xf2, 0x6f, 0x89, 0xe6, 0xdf, 0x16, 0x2d, 0x5a, 0x4e,
    0x99, 0xf2, 0xaf, 0x3c, 0x23, 0x8a, 0xc7, 0x8d, 0x1b, 0x17, 0x8f, 0x01, 0x9e, 0x39, 0x73, 0xe6,
    0xd8, 0xb1, 0xe3, 0x12, 0xf7, 0xbe, 0xf8, 0xe2, 0xf8, 0x87, 0x1f, 0x7e, 0xb4, 0x40, 0xf3, 0x3f,
    0x27, 0x3f, 0x85, 0x3a, 0x7f, 0xfe, 0x82, 0x7c, 0x3b, 0x61, 0xeb, 0xd4, 0xa9, 0x7b, 0xd2, 0x49,
    0x27, 0x4f, 0x9b, 0x36, 0x3d, 0x31, 0x8e, 0xcd, 0x9b, 0x37, 0xef, 0x94, 0x53, 0x4e, 0xcd, 0x77,
    0x00, 0x70, 0xbe, 0xb7, 0x62, 0xde, 0xbc, 0x4d, 0x1d, 0xb8, 0xdf, 0x6f, 0x2e, 0xeb, 0xd7, 0x7f,
    0xbf, 0x6e, 0xdd, 0xba, 0xc4, 0xd6, 0xd6, 0x87, 0x4d, 0x3f, 0x2d, 0x61, 0xe3, 0x1f, 0xff, 0xf8,
    0xc7, 0xe4, 0x5e, 0xc8, 0x3c, 0x57, 0x14, 0x5e, 0xbf, 0xf5, 0xd6, 0x96, 0x25, 0x6b, 0xef, 0xbe,
    0xfb, 0xee, 0x3c, 0xf9, 0x77, 0xca, 0x94, 0x29, 0x25, 0x9d, 0x7f, 0x3f, 0xf9, 0xe4, 0x93, 0xda,
    0xb5, 0xeb, 0x94, 0xb5, 0xfc, 0x7b, 0xcb, 0x2d, 0xb7, 0xdc, 0x73, 0xcf, 0x3d, 0x77, 0xde, 0xf9,
    0x8f, 0x27, 0x9f, 0x7c, 0x32, 0x7d, 0xfe, 0x3d, 0xf1, 0xc4, 0x93, 0x13, 0xe7, 0x22, 0x7b, 0xe5,
    0x95, 0x57, 0xe2, 0xe1, 0xee, 0xd1, 0x2f, 0x0f, 0xf2, 0x2f, 0x00, 0x00, 0xc8, 0xbf, 0xa5, 0x3f,
    0xff, 0x55, 0xbc, 0xda, 0x6f, 0x48, 0xa3, 0x69, 0x46, 0x0b, 0xa7, 0xcf, 0xbf, 0xe1, 0x9f, 0x47,
    0x1f, 0xdd, 0xfb, 0x82, 0x0b, 0x2e, 0x18, 0x38, 0x70, 0x50, 0xd0, 0xaf, 0xdf, 0x09, 0x8b, 0x16,
    0x2d, 0x8a, 0x2a, 0xaf, 0x58, 0xb1, 0xa2, 0x7f, 0xff, 0xfe, 0xd1, 0xf6, 0x50, 0x21, 0x54, 0x8b,
    0xe7, 0x41, 0x8a, 0x4a, 0x93, 0x26, 0x7b, 0x3e, 0xf8, 0xe0, 0xc3, 0x89, 0x0b, 0x01, 0xbf, 0xf7,
    0xde, 0xcc, 0x2e, 0x5d, 0xba, 0x6e, 0x33, 0x02, 0x87, 0xdd, 0x5f, 0x7d, 0xf5, 0x75, 0x41, 0x13,
    0x5f, 0x34, 0x9f, 0xd5, 0x36, 0xf3, 0x6f, 0x08, 0x86, 0xd1, 0xae, 0x31, 0x63, 0xc6, 0xe6, 0xc9,
    0xbf, 0x21, 0xfd, 0x7d, 0xfd, 0xf5, 0xd7, 0x5f, 0x96, 0x58, 0x59, 0xbc, 0x78, 0x71, 0x6e, 0x6e,
    0x6e, 0xf2, 0x94, 0xd4, 0x71, 0xfe, 0x5d, 0xb0, 0x60, 0xc1, 0xe0, 0xc1, 0xbf, 0x3d, 0xeb, 0xac,
    0xb3, 0xe3, 0x55, 0xa2, 0x62, 0xe1, 0xce, 0xc7, 0x57, 0x3a, 0x6e, 0xdc, 0x33, 0xa7, 0x9e, 0xfa,
    0xeb, 0xe4, 0x3a, 0x03, 0x06, 0x9c, 0xf6, 0xe0, 0x83, 0x0f, 0x15, 0x22, 0xff, 0xa6, 0x5a, 0xff,
    0xb7, 0x4d, 0x9b, 0x7d, 0xbe, 0xfd, 0xf6, 0xdb, 0xc4, 0xfc, 0x9b, 0x67, 0xf5, 0xe4, 0x46, 0x8d,
    0x1a, 0x6d, 0xed, 0xe2, 0x5f, 0xd3, 0xbc, 0xf9, 0x5e, 0xf5, 0xeb, 0x37, 0x88, 0xbf, 0x1e, 0xd9,
    0xd9, 0xd9, 0xf2, 0x2f, 0x00, 0x00, 0xc8, 0xbf, 0xc5, 0x9b, 0x7f, 0xf3, 0x6d, 0x2a, 0x79, 0xfd,
    0xdf, 0x54, 0x07, 0xdd, 0x66, 0xfe, 0x7d, 0xed, 0xb5, 0xdc, 0x4c, 0xe2, 0x67, 0xa8, 0x96, 0xbc,
    0xd8, 0x6e, 0x28, 0x6f, 0xbe, 0xf9, 0x66, 0x9e, 0x9a, 0xbd, 0x7b, 0xf7, 0x49, 0xbf, 0x48, 0x6e,
    0xe2, 0x1d, 0xcb, 0xbc, 0xdc, 0x7a, 0xeb, 0xad, 0x99, 0xe4, 0xdf, 0x19, 0x33, 0x66, 0x46, 0xbb,
    0xfe, 0xf9, 0xcf, 0xe7, 0xf3, 0x3c, 0xff, 0x1b, 0xe2, 0x5b, 0xc8, 0xec, 0xe1, 0xed, 0x25, 0x64,
    0x8f, 0x3d, 0x9a, 0x34, 0x6c, 0xd8, 0x28, 0xeb, 0xa7, 0x73, 0x56, 0x27, 0xe6, 0xdf, 0x0f, 0x3e,
    0xf8, 0xa0, 0x72, 0xe5, 0x2a, 0xdb, 0x9c, 0xff, 0xf9, 0xb2, 0xcb, 0x2e, 0x4b, 0x55, 0x27, 0x7e,
    0x0a, 0xbb, 0x58, 0xf2, 0x6f, 0x38, 0xe3, 0x27, 0x9e, 0x18, 0xf5, 0xc2, 0x0b, 0x2f, 0x4e, 0x9d,
    0xba, 0x69, 0xbd, 0xa7, 0xab, 0xaf, 0xbe, 0x3a, 0x9e, 0xfb, 0xab, 0x4a, 0x95, 0x9d, 0xa2, 0x23,
    0x7e, 0xf8, 0xe1, 0x87, 0xd1, 0xc6, 0x2b, 0xae, 0xb8, 0xa2, 0x6a, 0xd5, 0xaa, 0xef, 0xbc, 0xf3,
    0xee, 0x92, 0x25, 0x4b, 0xc3, 0x3f, 0x1b, 0x34, 0x90, 0x7f, 0x01, 0x00, 0x40, 0xfe, 0xfd, 0x1f,
    0xcb, 0xbf, 0xf1, 0xec, 0x55, 0x99, 0x2c, 0x60, 0x94, 0xd8, 0xb3, 0x5c, 0xbd, 0x7a, 0x8d, 0x78,
    0x0d, 0xa6, 0x3c, 0xe5, 0x9e, 0x7b, 0x86, 0x6f, 0x33, 0x02, 0x17, 0xba, 0x84, 0xe4, 0x15, 0x3f,
    0xff, 0x7b, 0xe4, 0x91, 0x47, 0xe7, 0xd9, 0x3b, 0x66, 0xcc, 0xd8, 0x7c, 0x3f, 0x8b, 0x4c, 0xe6,
    0x7f, 0x2e, 0xa6, 0x92, 0x72, 0xfe, 0xe7, 0xd2, 0x5c, 0xff, 0x37, 0x31, 0xff, 0x8e, 0x1e, 0x3d,
    0x3a, 0xdc, 0x8d, 0x67, 0x9e, 0x79, 0x66, 0xd2, 0xa4, 0x49, 0xa9, 0x46, 0x17, 0x1c, 0x76, 0xd8,
    0xe1, 0xf1, 0x09, 0xb4, 0x6a, 0xd5, 0x3a, 0xfe, 0x94, 0x7b, 0xf4, 0x38, 0x28, 0xcf, 0xea, 0xcc,
    0xf9, 0x4e, 0x68, 0x06, 0x00, 0x00, 0x94, 0x9b, 0xfc, 0x5b, 0xbd, 0xfa, 0xae, 0x69, 0x02, 0x4f,
    0x5c, 0x6d, 0xec, 0xd8, 0x71, 0x69, 0xaa, 0xc5, 0x11, 0xa3, 0x58, 0xc6, 0x3f, 0x8f, 0x1f, 0x3f,
    0x3e, 0xaa, 0xf9, 0xcb, 0x5f, 0xf6, 0x4f, 0x53, 0x6d, 0x9b, 0xf9, 0x77, 0xe8, 0xd0, 0xab, 0x43,
    0xb6, 0xdd, 0xfa, 0x58, 0xf1, 0x33, 0xaf, 0xbf, 0xfe, 0xef, 0xa8, 0xf2, 0xb7, 0xdf, 0x7e, 0xfb,
    0xe4, 0x93, 0x4f, 0x46, 0xdb, 0xc7, 0x8f, 0x9f, 0x70, 0xde, 0x79, 0xe7, 0x77, 0xea, 0xd4, 0xf9,
    0xbe, 0xfb, 0xb6, 0x4c, 0x07, 0xbd, 0xcb, 0x2e, 0xbb, 0xcc, 0x9d, 0x3b, 0x37, 0xbe, 0xf0, 0x77,
    0xdf, 0x7d, 0xf7, 0xa0, 0x83, 0x7a, 0x26, 0x46, 0xe0, 0x4b, 0x2f, 0xbd, 0xb4, 0xb8, 0x52, 0x52,
    0x68, 0xa4, 0x5a, 0xb5, 0x6a, 0x8d, 0x1a, 0x35, 0x6a, 0xd0, 0xa0, 0x41, 0xdd, 0xba, 0x75, 0x3b,
    0x74, 0xe8, 0x38, 0x6f, 0xde, 0xbc, 0x78, 0xa9, 0xdc, 0x36, 0x6d, 0xda, 0x74, 0xda, 0x5a, 0x9a,
    0x37, 0x6f, 0x9e, 0x9b, 0xbb, 0x25, 0xe2, 0x3d, 0xff, 0xfc, 0x0b, 0x65, 0x21, 0xa3, 0x95, 0x85,
    0xfc, 0x1b, 0x7f, 0x19, 0xc2, 0xfd, 0xc9, 0xf7, 0xd7, 0x95, 0xf0, 0xe2, 0xc2, 0x0b, 0x7f, 0x13,
    0xed, 0xca, 0xcd, 0x7d, 0x2d, 0x4e, 0xf1, 0xd1, 0x8b, 0x19, 0x33, 0x66, 0x44, 0xbb, 0x2e, 0xb9,
    0xe4, 0x52, 0xb1, 0x17, 0x00, 0x00, 0xca, 0x7d, 0xfe, 0x1d, 0x32, 0xe4, 0x77, 0x67, 0x9d, 0x75,
    0x76, 0xf4, 0x30, 0x6c, 0x1e, 0x27, 0x9c, 0xf0, 0xcb, 0xb8, 0x5a, 0x48, 0x0a, 0x27, 0x9f, 0x7c,
    0x4a, 0xbe, 0xd5, 0x4e, 0x3f, 0xfd, 0x8c, 0xdb, 0x6f, 0xff, 0x6b, 0x41, 0xf3, 0x6f, 0xa5, 0x4a,
    0x95, 0x27, 0x4c, 0x78, 0x69, 0xd9, 0xb2, 0xe5, 0x8b, 0x16, 0x2d, 0x4e, 0xb0, 0x68, 0xc1, 0x82,
    0x05, 0xdf, 0x7d, 0xf7, 0x5d, 0xfc, 0xa0, 0x6e, 0xf8, 0xe7, 0x4f, 0x2b, 0x2c, 0xfe, 0xe6, 0x9b,
    0xd5, 0xc3, 0x86, 0x0d, 0x2b, 0xc4, 0xfc, 0x57, 0x1d, 0x3b, 0x76, 0xda, 0x3a, 0xa5, 0xd5, 0xfc,
    0xc4, 0xed, 0x23, 0x47, 0xde, 0x1f, 0x0f, 0xe2, 0x8d, 0x52, 0x73, 0x7c, 0xd5, 0x4f, 0x3c, 0xf1,
    0x44, 0x5c, 0xed, 0xf9, 0xe7, 0xff, 0x19, 0x6f, 0xbf, 0xf1, 0xc6, 0x9b, 0x32, 0x99, 0x0e, 0x2b,
    0x93, 0xcf, 0xe2, 0xe2, 0x8b, 0xff, 0x5f, 0x41, 0xc7, 0x4b, 0xbf, 0xfb, 0xee, 0xcc, 0xb2, 0x96,
    0x7f, 0x67, 0xcd, 0x9a, 0x55, 0xa3, 0x46, 0xcd, 0x6d, 0xfe, 0x8a, 0x12, 0xcf, 0xf4, 0x95, 0x5c,
    0xe2, 0xd5, 0x96, 0x8b, 0x65, 0xfd, 0xa3, 0x3c, 0x43, 0xc7, 0x6b, 0xd4, 0xa8, 0xf1, 0xcf, 0x7f,
    0xfe, 0xb3, 0x51, 0xa3, 0xc6, 0x79, 0xb6, 0x9f, 0x78, 0xe2, 0x49, 0x0b, 0x17, 0x6e, 0x7a, 0x72,
    0xb9, 0x58, 0x3e, 0x4d, 0x00, 0x00, 0xa0, 0x8c, 0xe7, 0xdf, 0xe2, 0x2d, 0x99, 0xe7, 0xdf, 0x8a,
    0x15, 0x2b, 0x15, 0x7a, 0xd5, 0x9e, 0xa8, 0xaf, 0x36, 0xf3, 0xf5, 0x8f, 0xa2, 0x13, 0x38, 0xe4,
    0x90, 0x43, 0xa3, 0xca, 0x21, 0x44, 0xc7, 0xb9, 0x29, 0x94, 0x65, 0xcb, 0x96, 0xc5, 0x2d, 0x3f,
    0xfe, 0xf8, 0xe3, 0x9b, 0x47, 0x1a, 0x8f, 0x09, 0xaf, 0x2f, 0xb8, 0xe0, 0xc2, 0xc4, 0x41, 0xd1,
    0xa1, 0xbc, 0xff, 0xfe, 0xfb, 0x71, 0xcd, 0x68, 0x3a, 0xac, 0xa2, 0x7f, 0x16, 0xe7, 0x9e, 0x7b,
    0x5e, 0x41, 0x2f, 0xff, 0xbd, 0xf7, 0xde, 0x2f, 0x6b, 0xf9, 0xf7, 0xc3, 0x0f, 0x3f, 0xac, 0x5e,
    0x7d, 0xdb, 0xf9, 0xf7, 0xaa, 0xab, 0xae, 0x4a, 0x55, 0xe7, 0xec, 0xb3, 0xcf, 0x2e, 0xde, 0xfc,
    0x5b, 0xe4, 0xa1, 0xde, 0xfe, 0xb7, 0x02, 0x00, 0x00, 0xca, 0x43, 0xfe, 0x3d, 0xee, 0xb8, 0xbe,
    0x25, 0x94, 0x7f, 0xd7, 0xae, 0x5d, 0x93, 0xef, 0x3a, 0xb9, 0xf9, 0xf6, 0xff, 0x4e, 0x9b, 0x36,
    0x2d, 0x5e, 0x2a, 0x28, 0xf3, 0x12, 0xde, 0x72, 0xd7, 0x5d, 0x77, 0x65, 0x98, 0x7f, 0x13, 0xc7,
    0xbb, 0x26, 0xe7, 0xdf, 0x38, 0xd8, 0xde, 0x7f, 0xff, 0xfd, 0x09, 0x8f, 0x03, 0xbf, 0x14, 0xb6,
    0xd4, 0xad, 0x5b, 0x2f, 0xb9, 0x1b, 0x31, 0x94, 0x97, 0x5f, 0xde, 0xf2, 0x4c, 0xf1, 0xaa, 0x55,
    0x2b, 0xf7, 0xd8, 0xa3, 0x49, 0x9a, 0xa7, 0x98, 0x33, 0x2c, 0xa7, 0x9f, 0x7e, 0x46, 0xf4, 0xbb,
    0xc1, 0xb2, 0x4d, 0x65, 0xf9, 0x0f, 0x3f, 0xfc, 0x10, 0xff, 0x92, 0x10, 0xe2, 0xf6, 0x47, 0x49,
    0x65, 0xce, 0x9c, 0x39, 0x21, 0x9e, 0x97, 0xb5, 0xfc, 0xbb, 0x1d, 0xd7, 0xff, 0xcd, 0x37, 0xff,
    0xbe, 0xf7, 0xde, 0xfb, 0x4b, 0x96, 0x2c, 0x4d, 0x1c, 0x36, 0xb0, 0x70, 0xe1, 0xa2, 0xcd, 0xe5,
    0x27, 0x63, 0x09, 0x16, 0x2c, 0x58, 0x38, 0x6f, 0xde, 0xfc, 0x3c, 0xdb, 0xd7, 0xaf, 0x5f, 0xdf,
    0xab, 0xd7, 0x91, 0x22, 0x30, 0x00, 0x00, 0x94, 0x8f, 0xfc, 0x9b, 0x93, 0x93, 0x33, 0x67, 0xce,
    0x7f, 0x43, 0xd0, 0x48, 0x2f, 0x7e, 0x60, 0x36, 0x1a, 0x8a, 0x3c, 0x75, 0xea, 0xb4, 0xf4, 0xf5,
    0x67, 0xcc, 0x98, 0x99, 0x9b, 0x3b, 0xa9, 0x79, 0xf3, 0xbd, 0x32, 0x7c, 0xfe, 0xb7, 0x6d, 0xdb,
    0x76, 0x5d, 0xbb, 0x76, 0xeb, 0xdc, 0xb9, 0x4b, 0x81, 0x74, 0xeb, 0x76, 0x40, 0xd3, 0xa6, 0xcd,
    0x32, 0x1c, 0xff, 0x1c, 0x2d, 0x59, 0xbb, 0x75, 0xfc, 0xf3, 0xfe, 0x5b, 0x17, 0xeb, 0x59, 0x98,
    0xd8, 0xd1, 0x97, 0xbc, 0x84, 0xee, 0x45, 0x17, 0x0d, 0x4e, 0x93, 0x58, 0xe3, 0x85, 0x75, 0x1e,
    0x79, 0xe4, 0xd1, 0x7c, 0x0f, 0xba, 0xd3, 0x4e, 0x3b, 0x37, 0x6e, 0xdc, 0xb8, 0x41, 0x06, 0xa5,
    0x61, 0xc3, 0x86, 0xe1, 0x0c, 0xc3, 0x7d, 0x68, 0xdd, 0xba, 0x4d, 0x8b, 0x16, 0x7b, 0x77, 0xe9,
    0xd2, 0xf5, 0xd3, 0x4f, 0x3f, 0x8d, 0x1a, 0x1f, 0x39, 0x72, 0xe4, 0xe6, 0x6b, 0xac, 0x9d, 0x47,
    0xa8, 0x5f, 0xb3, 0x66, 0xcd, 0x12, 0x9a, 0x80, 0xab, 0x40, 0xdd, 0xa0, 0x61, 0xef, 0xfe, 0xfb,
    0xef, 0x5f, 0xec, 0xf9, 0x37, 0x7c, 0x8b, 0x0a, 0xf1, 0xfc, 0x6f, 0xeb, 0xd6, 0xad, 0x13, 0xbf,
    0x5d, 0x5f, 0x7d, 0xb5, 0xa4, 0x28, 0xe7, 0xd0, 0xb7, 0x6f, 0x5f, 0xf9, 0x17, 0x00, 0x00, 0xca,
    0x4d, 0x04, 0xce, 0xb0, 0xc4, 0x89, 0xe0, 0xc9, 0x27, 0x9f, 0x2a, 0x4a, 0x68, 0xfa, 0x69, 0xfe,
    0x7d, 0xb5, 0x58, 0xa2, 0x59, 0x8d, 0x1a, 0x35, 0x67, 0xcd, 0x9a, 0x95, 0x7a, 0xfe, 0xab, 0xac,
    0xf8, 0xfc, 0xbf, 0xfb, 0xee, 0xbb, 0x10, 0xcf, 0xe3, 0x65, 0x85, 0x97, 0x2f, 0x5f, 0xde, 0xae,
    0xdd, 0xbe, 0xad, 0x5a, 0xb5, 0x8e, 0x97, 0xc2, 0x89, 0xca, 0x73, 0xcf, 0x3d, 0x17, 0x5f, 0xef,
    0x92, 0x25, 0x4b, 0x37, 0xf7, 0x18, 0x2e, 0xce, 0x63, 0xee, 0xdc, 0xcf, 0x17, 0x2f, 0x5e, 0x9c,
    0x30, 0x7b, 0x58, 0x8d, 0xe4, 0x79, 0xb7, 0x7e, 0xf9, 0xcb, 0x5f, 0x65, 0x1e, 0xb5, 0x42, 0x04,
    0x8e, 0x4f, 0x60, 0x97, 0x5d, 0x76, 0x9d, 0x35, 0x6b, 0xcb, 0xa2, 0x3c, 0x51, 0x1f, 0x77, 0x41,
    0x63, 0xe9, 0xe6, 0xce, 0xfd, 0xe3, 0x1e, 0x7e, 0xf8, 0xe1, 0xe1, 0xc3, 0xef, 0x29, 0xa2, 0x07,
    0x1f, 0x7c, 0x70, 0xc0, 0x80, 0x01, 0xe9, 0x8f, 0xd5, 0xa1, 0x43, 0x87, 0xe8, 0x7e, 0xa6, 0x29,
    0x5f, 0x7f, 0xfd, 0x75, 0xc2, 0xf0, 0x80, 0x75, 0x4b, 0x97, 0x2e, 0x4d, 0x53, 0x79, 0xed, 0xda,
    0xb5, 0x93, 0x26, 0x4d, 0xca, 0x3c, 0xff, 0x86, 0x5b, 0x3d, 0x70, 0xe0, 0xa0, 0x33, 0xcf, 0x3c,
    0xf3, 0xda, 0x6b, 0xaf, 0x4d, 0xcc, 0xbf, 0xdf, 0x7e, 0xfb, 0x5d, 0x51, 0xf2, 0x6f, 0xbf, 0x7e,
    0xfd, 0xe4, 0x5f, 0x00, 0x00, 0xd8, 0xd1, 0x62, 0x72, 0x26, 0xeb, 0x1f, 0x65, 0xd8, 0x54, 0x9c,
    0x7f, 0x27, 0x4e, 0x9c, 0x58, 0x2c, 0xf9, 0xb7, 0x7a, 0xf5, 0x9a, 0xf1, 0x12, 0xae, 0xf9, 0xce,
    0xff, 0x5c, 0xab, 0x56, 0xad, 0x34, 0x19, 0x67, 0xd9, 0xb2, 0x65, 0xef, 0xbe, 0xfb, 0xee, 0x33,
    0xcf, 0x3c, 0x13, 0xbd, 0x37, 0x7a, 0x7b, 0x41, 0x83, 0x52, 0x94, 0x5e, 0xf3, 0x1c, 0xb7, 0x6f,
    0xdf, 0xe3, 0x32, 0x6f, 0x21, 0x3b, 0x3b, 0x3b, 0x1e, 0xc4, 0x9b, 0xd8, 0xa3, 0x7d, 0xcf, 0x3d,
    0xf7, 0x14, 0xe2, 0x86, 0x87, 0xb7, 0x5c, 0x7f, 0xfd, 0x0d, 0xc5, 0xd5, 0x15, 0xfb, 0xc0, 0x03,
    0x0f, 0xa4, 0x8f, 0xa2, 0x3b, 0xef, 0x5c, 0x75, 0xdf, 0x7d, 0xf7, 0x6b, 0xdd, 0xba, 0x4d, 0x1a,
    0x35, 0x6a, 0xfc, 0xf8, 0x29, 0xfc, 0xed, 0x6f, 0x7f, 0x6b, 0xdc, 0x78, 0xf7, 0x34, 0x95, 0xdb,
    0xb4, 0xd9, 0xa7, 0x79, 0xf3, 0xe6, 0x45, 0x5f, 0xff, 0xf7, 0x88, 0x23, 0x7a, 0x1d, 0x7b, 0x6c,
    0xdf, 0x3e, 0x3f, 0x2d, 0x47, 0x1f, 0xdd, 0xbb, 0x5f, 0xbf, 0x13, 0x3e, 0xfb, 0xec, 0xb3, 0xad,
    0xc3, 0x00, 0x16, 0x9c, 0x7c, 0xf2, 0x49, 0x61, 0x63, 0x9e, 0x6a, 0x21, 0xfc, 0x36, 0x68, 0xd0,
    0x40, 0xfe, 0x05, 0x00, 0x00, 0xf9, 0xb7, 0xe8, 0xf9, 0xb7, 0x24, 0x4a, 0xbe, 0xf9, 0xb7, 0x63,
    0xc7, 0x4e, 0xab, 0x57, 0xaf, 0x5e, 0xbe, 0x7c, 0x45, 0xfa, 0xf7, 0x3e, 0xf4, 0xd0, 0x43, 0x71,
    0x02, 0x6d, 0xdf, 0xbe, 0xe3, 0x86, 0x0d, 0x1b, 0xa2, 0xed, 0xf1, 0x8b, 0x34, 0xa5, 0x51, 0xa3,
    0x46, 0xc9, 0xc7, 0x0d, 0xe1, 0x6b, 0xcd, 0x9a, 0x35, 0x5f, 0x66, 0x50, 0xbe, 0xfb, 0xee, 0xbb,
    0xfa, 0xf5, 0x1b, 0xfc, 0x8f, 0xe6, 0xdf, 0xcc, 0x07, 0x12, 0xc4, 0x0d, 0x5e, 0x79, 0xe5, 0x95,
    0x45, 0x1f, 0x74, 0x1d, 0xf2, 0x6f, 0x88, 0xae, 0xa9, 0xce, 0x39, 0xea, 0x3e, 0x4e, 0x55, 0xda,
    0xb7, 0xef, 0x90, 0xf0, 0xb9, 0x3f, 0x6c, 0xfe, 0x2b, 0x00, 0x00, 0xa0, 0x24, 0xf2, 0xef, 0x0b,
    0x2f, 0x8c, 0x2f, 0xb9, 0xfc, 0xdb, 0xb7, 0xef, 0x71, 0xc9, 0x39, 0xb4, 0x4a, 0x95, 0x9d, 0xf6,
    0xd8, 0xa3, 0x49, 0xeb, 0xd6, 0x6d, 0x0e, 0x3a, 0xa8, 0x67, 0xdf, 0xbe, 0x7d, 0x2f, 0xbb, 0xec,
    0xf2, 0x7b, 0xef, 0x1d, 0x31, 0x63, 0xc6, 0xcc, 0x3c, 0xef, 0x1d, 0x30, 0xe0, 0xb4, 0xc4, 0x49,
    0x9e, 0x6f, 0xba, 0xe9, 0xe6, 0x78, 0xd7, 0xe0, 0xc1, 0x83, 0xbb, 0x76, 0xed, 0x76, 0x48, 0x8a,
    0x72, 0xe4, 0x91, 0x47, 0x45, 0x23, 0xa8, 0xf3, 0x1c, 0xb7, 0x6a, 0xd5, 0xaa, 0x7b, 0xee, 0xd9,
    0x2c, 0xc4, 0xb4, 0x6d, 0x6a, 0xda, 0xb4, 0x59, 0x34, 0x54, 0xbb, 0x18, 0xf3, 0xef, 0x71, 0xc7,
    0x1d, 0x17, 0x12, 0xfd, 0x3d, 0x45, 0x2e, 0x21, 0xfc, 0x9e, 0x76, 0xda, 0x80, 0x62, 0x99, 0xe3,
    0x7a, 0x9b, 0xeb, 0xff, 0x16, 0xa8, 0xb5, 0x26, 0x4d, 0xf6, 0x4c, 0x93, 0x7f, 0x27, 0x4f, 0x9e,
    0x9c, 0x66, 0x10, 0x7e, 0x08, 0xe0, 0x1e, 0xf2, 0x05, 0x00, 0x00, 0x4a, 0x3a, 0xff, 0x3e, 0xf0,
    0xc0, 0x83, 0x4b, 0x96, 0x2c, 0xf9, 0xb2, 0x04, 0xca, 0x9a, 0x35, 0x6b, 0x8e, 0x38, 0xa2, 0xd7,
    0x36, 0xd7, 0xff, 0xcd, 0x53, 0xf6, 0xdb, 0x6f, 0xbf, 0xab, 0xaf, 0xbe, 0x7a, 0xea, 0xd4, 0xa9,
    0x0d, 0x1b, 0x36, 0xca, 0x33, 0x1d, 0xf4, 0xf2, 0xe5, 0xcb, 0xa3, 0xab, 0xfe, 0xf6, 0xdb, 0x75,
    0x85, 0x7b, 0xd8, 0xb9, 0x60, 0x53, 0x4c, 0xfd, 0x38, 0x60, 0xbb, 0xa8, 0xf9, 0x37, 0xab, 0x14,
    0xe7, 0xbf, 0x2a, 0xc4, 0xb7, 0xe8, 0xc6, 0x1b, 0x6f, 0x2c, 0x96, 0x40, 0x5d, 0xa8, 0x0f, 0x65,
    0xd3, 0xf3, 0xe0, 0xf1, 0xf4, 0xda, 0xf1, 0xdc, 0x59, 0xfe, 0x33, 0x07, 0x00, 0x00, 0xf2, 0x24,
    0x97, 0x29, 0x53, 0xfe, 0x55, 0xc4, 0xfc, 0xbb, 0xdb, 0x6e, 0xf5, 0x9b, 0x34, 0xd9, 0x33, 0x93,
    0x5e, 0xd1, 0x82, 0xda, 0x73, 0xcf, 0x66, 0x55, 0xab, 0x56, 0x2d, 0xd0, 0xe9, 0xa5, 0x0a, 0xa1,
    0xd1, 0xae, 0x53, 0x4f, 0xfd, 0x75, 0x74, 0xd5, 0xe3, 0xc6, 0x8d, 0x2b, 0xb5, 0x94, 0x14, 0x8e,
    0x52, 0xaf, 0xde, 0x6e, 0x4b, 0x96, 0x6c, 0x99, 0xb8, 0xf8, 0x89, 0x27, 0x9e, 0x28, 0x1f, 0xe9,
    0x2c, 0x5c, 0xc5, 0xaf, 0x7e, 0xd5, 0xbf, 0x4f, 0x9f, 0x3e, 0xc7, 0x1f, 0xff, 0x8b, 0x56, 0xad,
    0x5a, 0x6d, 0xaf, 0x8b, 0x8a, 0xe6, 0xe5, 0x5e, 0xb5, 0xea, 0x9b, 0xc4, 0x87, 0xd0, 0xfd, 0x37,
    0x0e, 0x00, 0x00, 0xc4, 0x91, 0xe1, 0xc0, 0x03, 0x0f, 0xec, 0xd8, 0xb1, 0x63, 0xe7, 0xce, 0x9d,
    0x5b, 0xb4, 0x68, 0x59, 0xf4, 0x91, 0xab, 0x25, 0x5a, 0x0a, 0x7b, 0x56, 0x59, 0x89, 0xe1, 0x37,
    0x3a, 0xcf, 0xf0, 0x77, 0x4e, 0x4e, 0x4e, 0x29, 0x3f, 0x0a, 0x1a, 0x9d, 0x49, 0xbd, 0x7a, 0xf5,
    0x1b, 0x34, 0xc8, 0xce, 0xce, 0x6e, 0x54, 0xb3, 0x66, 0xad, 0x72, 0x13, 0xd0, 0xca, 0xc8, 0x73,
    0xb5, 0xf1, 0x39, 0x74, 0xe8, 0xd0, 0x21, 0xb1, 0xd3, 0x1f, 0x00, 0x00, 0xa0, 0xec, 0x24, 0x97,
    0xed, 0x75, 0xd5, 0xa5, 0x7e, 0xdc, 0x2c, 0x53, 0x30, 0x95, 0xda, 0x4d, 0x76, 0x2b, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xa0, 0xec, 0xa8, 0xb0, 0x9d, 0x8a, 0x3b, 0x0f, 0x00, 0x00,
    0x40, 0x29, 0x87, 0xdf, 0xca, 0x95, 0xab, 0x54, 0xaa, 0x54, 0xb9, 0xd4, 0x84, 0xc3, 0x89, 0xc0,
    0x00, 0x00, 0x00, 0x94, 0x72, 0xfe, 0x9d, 0x3a, 0x75, 0xea, 0xbb, 0xef, 0xbe, 0xfb, 0x66, 0x29,
    0x96, 0x70, 0xb8, 0x70, 0x50, 0xf9, 0x17, 0x00, 0x00, 0x80, 0xd2, 0xcc, 0xbf, 0xe3, 0xc6, 0x8d,
    0xdb, 0x58, 0xea, 0x65, 0xcc, 0x98, 0xb1, 0xf2, 0x2f, 0x00, 0x00, 0x00, 0xa5, 0x99, 0x7f, 0x77,
    0xdb, 0xad, 0xfe, 0x9c, 0x39, 0x73, 0x4a, 0x33, 0xfc, 0xfe, 0xf7, 0xbf, 0x73, 0xea, 0xd5, 0xdb,
    0x4d, 0xfe, 0x05, 0x00, 0x00, 0xa0, 0x94, 0x23, 0x70, 0x28, 0xb7, 0xdc, 0x72, 0xcb, 0x82, 0x05,
    0x0b, 0x4b, 0x3a, 0xf9, 0x86, 0x43, 0x84, 0x03, 0x79, 0xf8, 0x17, 0x00, 0x00, 0x80, 0xed, 0x18,
    0x81, 0x1b, 0x34, 0xc8, 0xbe, 0xe0, 0x82, 0x0b, 0xdf, 0x78, 0x63, 0x6a, 0x49, 0x24, 0xdf, 0xd0,
    0x6c, 0x68, 0x3c, 0x1c, 0x42, 0xf8, 0x05, 0x00, 0x00, 0x60, 0xbb, 0x46, 0xe0, 0xac, 0xc4, 0xc5,
    0x89, 0xf6, 0xd9, 0x67, 0x9f, 0x7b, 0xef, 0xbd, 0xaf, 0xe8, 0xb1, 0x37, 0x34, 0x12, 0x9a, 0xca,
    0xbb, 0xf0, 0x91, 0x1b, 0x0e, 0x00, 0x00, 0x40, 0x99, 0xe9, 0x0e, 0xee, 0xd4, 0x69, 0xff, 0xa2,
    0xe7, 0xdf, 0xd0, 0x88, 0x0e, 0x5f, 0x00, 0x00, 0x00, 0xca, 0x72, 0x04, 0xde, 0x7b, 0xef, 0x56,
    0xcb, 0x96, 0x2d, 0x2d, 0x4a, 0xf8, 0x0d, 0x6f, 0x0f, 0x8d, 0x08, 0xbf, 0x00, 0x00, 0x00, 0x94,
    0xe5, 0xfc, 0x9b, 0x9d, 0x9d, 0xfd, 0xd9, 0x67, 0x9f, 0x15, 0x25, 0xff, 0x86, 0xb7, 0x87, 0x46,
    0xe4, 0x5f, 0x00, 0x00, 0x00, 0xca, 0x72, 0xfe, 0xad, 0x58, 0xb1, 0xd2, 0xdb, 0x6f, 0xbf, 0x5d,
    0x94, 0xfc, 0x1b, 0xde, 0x1e, 0x1a, 0x91, 0x7f, 0x01, 0x00, 0x00, 0x28, 0xc3, 0xf9, 0x77, 0xd3,
    0x74, 0x58, 0xa3, 0x46, 0x8d, 0x5e, 0xb1, 0x62, 0xe5, 0xa2, 0x45, 0x8b, 0x0b, 0x21, 0xbc, 0x31,
    0xbc, 0xdd, 0x84, 0x57, 0x00, 0x00, 0x00, 0xfc, 0x4f, 0x44, 0xe0, 0x22, 0x17, 0xe1, 0x17, 0x00,
    0x00, 0x80, 0xb2, 0x99, 0x58, 0xcb, 0x72, 0x91, 0xa6, 0x01, 0x00, 0x00, 0xc4, 0xde, 0x2d, 0xa5,
    0x72, 0xe5, 0x2a, 0x95, 0x2a, 0x55, 0x2e, 0x67, 0xc2, 0x45, 0x09, 0xc2, 0x00, 0x00, 0x00, 0x62,
    0xef, 0x41, 0x07, 0xf5, 0xbc, 0xee, 0xba, 0xeb, 0x26, 0x4e, 0x9c, 0x38, 0x69, 0xd2, 0xa4, 0xb7,
    0xdf, 0x7e, 0xeb, 0xcd, 0x72, 0x57, 0xc2, 0x45, 0x85, 0x4b, 0x0b, 0x17, 0x78, 0xdd, 0x75, 0x7f,
    0xee, 0xde, 0xbd, 0xbb, 0x20, 0x0c, 0x00, 0x00, 0xb0, 0x43, 0x85, 0xdf, 0x8a, 0x15, 0x2b, 0x5f,
    0x75, 0xd5, 0x1f, 0x37, 0x6c, 0xd8, 0xb8, 0xa3, 0x95, 0x70, 0xc9, 0xe1, 0xc2, 0xc3, 0xe5, 0x8b,
    0xc0, 0x00, 0x00, 0x00, 0xe5, 0x3e, 0xfc, 0x36, 0x6d, 0xda, 0x6c, 0xea, 0xd4, 0x69, 0x1b, 0x77,
    0xe0, 0x12, 0x2e, 0x3f, 0xdc, 0x04, 0x11, 0x18, 0x00, 0x00, 0xa0, 0x1c, 0x87, 0xdf, 0x1e, 0x3d,
    0x0e, 0xda, 0xa8, 0x6c, 0x2e, 0xdd, 0xbb, 0xf7, 0x10, 0x81, 0x01, 0x00, 0x00, 0xca, 0x63, 0xfe,
    0xad, 0xb0, 0xef, 0xbe, 0xfb, 0x7e, 0xff, 0xfd, 0xf7, 0x92, 0x6f, 0x54, 0xd6, 0xaf, 0x5f, 0x1f,
    0x6e, 0xc8, 0xe6, 0x00, 0xec, 0xeb, 0x01, 0x00, 0x00, 0x50, 0x7e, 0xc2, 0x6f, 0x28, 0x32, 0x6f,
    0x72, 0xd9, 0x3a, 0x19, 0x96, 0x2f, 0x09, 0x00, 0x00, 0x40, 0x39, 0x19, 0xf9, 0x3c, 0x74, 0xe8,
    0x50, 0x69, 0x37, 0xb9, 0x84, 0xdb, 0x62, 0x14, 0x34, 0x00, 0x00, 0x40, 0xb9, 0xe9, 0xfc, 0x6d,
    0xde, 0x7c, 0xaf, 0x55, 0xab, 0x56, 0xa5, 0xca, 0x80, 0xb9, 0xb9, 0xb9, 0x23, 0x47, 0x8e, 0xbc,
    0xfb, 0xee, 0xbb, 0xef, 0x29, 0x77, 0x25, 0x5c, 0x54, 0xb8, 0xb4, 0x70, 0x81, 0xa9, 0xae, 0x7d,
    0xe5, 0xca, 0x95, 0xe1, 0xe6, 0xe8, 0x02, 0x06, 0x00, 0x00, 0x28, 0x1f, 0xf9, 0xf7, 0xd4, 0x53,
    0x7f, 0x9d, 0x2a, 0x00, 0x9e, 0x7c, 0xf2, 0x29, 0x15, 0x76, 0x80, 0x12, 0x2e, 0x33, 0xd5, 0x1d,
    0x08, 0x37, 0x47, 0xfe, 0x05, 0x00, 0x00, 0x28, 0x1f, 0xf9, 0x77, 0xf2, 0xe4, 0x49, 0xf9, 0x46,
    0xbf, 0x3d, 0xf7, 0x6c, 0xba, 0x35, 0x20, 0x66, 0x95, 0xdf, 0xcb, 0xcf, 0x8a, 0xae, 0xb0, 0x59,
    0xb3, 0xe6, 0xf9, 0xde, 0x84, 0x89, 0x13, 0x5f, 0x95, 0x7f, 0x01, 0x00, 0x00, 0xca, 0x47, 0xfe,
    0x5d, 0xb1, 0x62, 0x45, 0x72, 0xee, 0x7b, 0xf5, 0xd5, 0x57, 0x77, 0x9c, 0x47, 0x5f, 0xa3, 0x14,
    0x3c, 0x69, 0x52, 0x3e, 0xbf, 0x03, 0x2c, 0x5f, 0xbe, 0x42, 0xfe, 0x05, 0x00, 0x00, 0x28, 0x1f,
    0xf9, 0x37, 0xdf, 0x7e, 0xcf, 0x53, 0x4e, 0x29, 0xa5, 0x71, 0xbf, 0x71, 0x0f, 0x6c, 0xea, 0x92,
    0x55, 0x3a, 0xf7, 0xe1, 0x94, 0x53, 0x4e, 0x4d, 0x35, 0x0b, 0xb4, 0xef, 0x09, 0x00, 0x00, 0x40,
    0x79, 0xcd, 0xbf, 0xc7, 0x1c, 0x73, 0x4c, 0x29, 0xe4, 0xbe, 0x0c, 0xc2, 0x6f, 0x29, 0x45, 0xe0,
    0x70, 0x8c, 0x70, 0xc9, 0xf2, 0x2f, 0x00, 0x00, 0xc0, 0x8e, 0x96, 0x7f, 0xfb, 0xf4, 0xe9, 0x53,
    0x2a, 0xf9, 0xb7, 0x42, 0xaf, 0x5e, 0xbd, 0xd2, 0x2f, 0x42, 0x14, 0x2a, 0x94, 0xce, 0x99, 0x84,
    0x4b, 0x96, 0x7f, 0x01, 0x00, 0x00, 0xe4, 0xdf, 0x12, 0x3a, 0x7a, 0x87, 0x0e, 0x1d, 0x56, 0xae,
    0x5c, 0x99, 0x66, 0x05, 0xa2, 0x50, 0x41, 0xfe, 0x05, 0x00, 0x00, 0xe0, 0x7f, 0x3a, 0xff, 0x46,
    0x27, 0x90, 0xc1, 0xe8, 0xe7, 0xd2, 0x38, 0x0d, 0xf9, 0x17, 0x00, 0x00, 0x40, 0xfe, 0xdd, 0x11,
    0xee, 0x83, 0xfc, 0x0b, 0x00, 0x00, 0x20, 0xff, 0xca, 0xbf, 0x00, 0x00, 0x00, 0xc8, 0xbf, 0xf2,
    0x2f, 0x00, 0x00, 0x00, 0xf2, 0xaf, 0xfc, 0x0b, 0x00, 0x00, 0x80, 0xfc, 0x2b, 0xff, 0x02, 0x00,
    0x00, 0x50, 0x0e, 0xf2, 0x6f, 0x85, 0x52, 0x2a, 0x59, 0xf2, 0x2f, 0x00, 0x00, 0x00, 0xa5, 0x99,
    0x7f, 0xc3, 0x9b, 0x2a, 0x6c, 0xe7, 0x92, 0x55, 0xb8, 0xfb, 0x20, 0xff, 0x02, 0x00, 0x00, 0xc8,
    0xbf, 0x05, 0x0a, 0xbf, 0x95, 0x2a, 0x55, 0x1e, 0x34, 0xe8, 0xdc, 0x89, 0x13, 0x5f, 0xdd, 0x58,
    0x8a, 0x65, 0xce, 0x9c, 0x39, 0xd7, 0x5c, 0x73, 0x6d, 0xfd, 0xfa, 0x0d, 0x0a, 0x17, 0x81, 0xe5,
    0x5f, 0x00, 0x00, 0x00, 0xf9, 0xb7, 0x40, 0x43, 0x9d, 0x7b, 0xf6, 0xec, 0x39, 0x73, 0xe6, 0x8c,
    0x8d, 0xdb, 0xa9, 0x2c, 0x5c, 0xb8, 0xf0, 0xc2, 0x0b, 0x2f, 0xdc, 0xda, 0x0d, 0x2c, 0xff, 0x02,
    0x00, 0x00, 0x50, 0xcc, 0xf9, 0x37, 0x8a, 0x9c, 0x67, 0x9f, 0x7d, 0xce, 0xc6, 0x32, 0x50, 0xee,
    0xba, 0xeb, 0xee, 0x82, 0x46, 0x60, 0xf9, 0x17, 0x00, 0x00, 0x40, 0xfe, 0xcd, 0xb0, 0x9d, 0x23,
    0x8e, 0x38, 0x62, 0x63, 0x99, 0x29, 0x43, 0x86, 0x0c, 0x91, 0x7f, 0x01, 0x00, 0x00, 0x28, 0xde,
    0xfc, 0x1b, 0x75, 0xb6, 0x6e, 0x2c, 0x63, 0xa5, 0x76, 0xed, 0x3a, 0x05, 0xba, 0x04, 0xf9, 0x17,
    0x00, 0x00, 0x40, 0xfe, 0x4d, 0xdb, 0xc2, 0xa6, 0x39, 0xaf, 0x86, 0x0e, 0x1d, 0x5a, 0xd6, 0xf2,
    0xef, 0xc8, 0x91, 0xf7, 0x67, 0x3e, 0x17, 0x96, 0xfc, 0x0b, 0x00, 0x00, 0x20, 0xff, 0x6e, 0xb3,
    0x85, 0x5d, 0x77, 0xad, 0x3e, 0x7b, 0xf6, 0xc7, 0x65, 0x2d, 0xff, 0xce, 0x9b, 0xf7, 0x65, 0xc3,
    0x86, 0x0d, 0x33, 0xbf, 0x0a, 0xf9, 0x17, 0x00, 0x00, 0x40, 0xfe, 0x4d, 0xdf, 0xc2, 0x7e, 0xfb,
    0xb5, 0x5f, 0xb3, 0x66, 0xcd, 0xc6, 0xb2, 0x57, 0xba, 0x75, 0x3b, 0x40, 0xfe, 0x05, 0x00, 0x00,
    0xa0, 0xb8, 0xf2, 0xef, 0xe1, 0x87, 0xf7, 0xda, 0x58, 0x26, 0xcb, 0x51, 0x47, 0x1d, 0x29, 0xff,
    0x02, 0x00, 0x00, 0x50, 0x5c, 0xf9, 0xf7, 0x98, 0x63, 0xfa, 0x94, 0xcd, 0xfc, 0x7b, 0xf4, 0xd1,
    0xbd, 0xe5, 0x5f, 0x00, 0x00, 0x00, 0x8a, 0x2b, 0xff, 0xf6, 0xec, 0x79, 0x70, 0x19, 0x0c, 0xbf,
    0xdf, 0x7f, 0xff, 0x7d, 0xe7, 0xce, 0x9d, 0xe5, 0x5f, 0x00, 0x00, 0x00, 0x8a, 0x2b, 0xff, 0xb6,
    0x6c, 0xb9, 0xf7, 0xf2, 0xe5, 0xcb, 0xcb, 0xe0, 0xfc, 0x57, 0xd9, 0xd9, 0xd9, 0xf2, 0x2f, 0x00,
    0x00, 0x00, 0xc5, 0x95, 0x7f, 0x43, 0x19, 0x3f, 0x7e, 0x7c, 0x59, 0xcb, 0xbf, 0xb7, 0xdc, 0x72,
    0xab, 0xf5, 0x8f, 0x00, 0x00, 0x00, 0x28, 0xae, 0xfc, 0x9b, 0xb5, 0xe5, 0x11, 0xe0, 0x63, 0xca,
    0x5a, 0xfe, 0xdd, 0x79, 0xe7, 0xaa, 0x05, 0xba, 0x04, 0xf9, 0x17, 0x00, 0x00, 0x40, 0xfe, 0xcd,
    0xa4, 0x9d, 0xe7, 0x9f, 0x7f, 0xb1, 0xec, 0x84, 0xdf, 0x01, 0x03, 0x06, 0x14, 0xf4, 0xfc, 0xe5,
    0x5f, 0x00, 0x00, 0x00, 0xf9, 0x37, 0x93, 0x76, 0xea, 0xd5, 0xdb, 0x6d, 0xc1, 0x82, 0x05, 0x65,
    0x21, 0xfc, 0xfe, 0xdf, 0xff, 0xfd, 0xbe, 0xc2, 0x96, 0xa1, 0xcf, 0xf2, 0x2f, 0x00, 0x00, 0x00,
    0xc5, 0x99, 0x7f, 0xb3, 0xb6, 0x3e, 0x08, 0x3c, 0x63, 0xc6, 0x8c, 0xed, 0x98, 0x7c, 0x17, 0x2e,
    0x5c, 0x78, 0xd8, 0x61, 0x87, 0x15, 0x34, 0xfc, 0xca, 0xbf, 0x00, 0x00, 0x00, 0xf2, 0x6f, 0x41,
    0x5b, 0xab, 0x54, 0xa9, 0xf2, 0xa0, 0x41, 0x83, 0xb6, 0x57, 0xfe, 0x7d, 0xea, 0xa9, 0xa7, 0x33,
    0x9f, 0xf3, 0x4a, 0xfe, 0x05, 0x00, 0x00, 0x90, 0x7f, 0x0b, 0x97, 0x7f, 0xe3, 0x5e, 0xe0, 0x50,
    0xce, 0x39, 0x67, 0x3b, 0xa4, 0xe0, 0x67, 0x9f, 0x7d, 0xae, 0xd0, 0xa7, 0x2d, 0xff, 0x02, 0x00,
    0x00, 0xc8, 0xbf, 0x85, 0x4b, 0xc1, 0xa5, 0x9f, 0x7f, 0x1f, 0x7a, 0xe8, 0x11, 0xf9, 0x17, 0x00,
    0x00, 0x80, 0x52, 0xcb, 0xbf, 0x51, 0xcb, 0xf7, 0xdf, 0xff, 0x40, 0x29, 0xe7, 0xdf, 0xdf, 0xff,
    0xfe, 0x0f, 0xf2, 0x2f, 0x00, 0x00, 0x00, 0xa5, 0x9c, 0x7f, 0x5b, 0xb7, 0x6e, 0xb3, 0x7e, 0xfd,
    0xfa, 0xd2, 0xcc, 0xbf, 0x39, 0x39, 0x39, 0xf2, 0x2f, 0x00, 0x00, 0x00, 0xa5, 0x99, 0x7f, 0xa3,
    0xc6, 0x7b, 0xf4, 0x38, 0xa8, 0x34, 0xf3, 0x6f, 0xe1, 0x26, 0xbf, 0x92, 0x7f, 0x01, 0x00, 0x00,
    0xe4, 0xdf, 0xa2, 0x35, 0x9e, 0x15, 0x1a, 0x39, 0xef, 0xbc, 0xf3, 0x4b, 0x27, 0xfc, 0x3e, 0xff,
    0xfc, 0xf3, 0x85, 0x3e, 0x67, 0xf9, 0x17, 0x00, 0x00, 0x40, 0xfe, 0x2d, 0x7a, 0x04, 0xae, 0x55,
    0xab, 0xf6, 0xdb, 0x6f, 0xbf, 0x5d, 0xa2, 0xe1, 0x77, 0xdd, 0xba, 0x75, 0x2d, 0x5a, 0xb4, 0x94,
    0x7f, 0x01, 0x00, 0x00, 0xd8, 0x2e, 0xf9, 0x37, 0x3e, 0x4a, 0x28, 0x07, 0x1d, 0xd4, 0x73, 0xf4,
    0xe8, 0xd1, 0x4b, 0x96, 0x2c, 0x89, 0x8f, 0xf2, 0xf1, 0xc7, 0x1f, 0x9f, 0x7f, 0xfe, 0xf9, 0xe3,
    0xc6, 0x8d, 0x2b, 0x7a, 0xfe, 0x7d, 0xf4, 0xd1, 0xc7, 0x2a, 0x6c, 0x19, 0xfd, 0x2c, 0xff, 0x02,
    0x00, 0x00, 0xb0, 0x7d, 0xf2, 0x6f, 0x56, 0xc2, 0xba, 0xc0, 0xf9, 0x96, 0x55, 0xab, 0x56, 0x15,
    0x25, 0xfc, 0x2e, 0x5a, 0xb4, 0xa8, 0x28, 0xe1, 0x57, 0xfe, 0x05, 0x00, 0x00, 0x90, 0x7f, 0x4b,
    0xe7, 0x1c, 0x0e, 0x38, 0xe0, 0x80, 0x42, 0x87, 0xdf, 0x0d, 0x1b, 0x36, 0xec, 0xb7, 0x5f, 0xfb,
    0xa2, 0xcf, 0x56, 0x2d, 0xff, 0x02, 0x00, 0x00, 0xc8, 0xbf, 0xa5, 0x70, 0x1a, 0x0d, 0x1a, 0x34,
    0x58, 0xb3, 0x66, 0x75, 0x41, 0xc3, 0xef, 0xd2, 0xa5, 0x4b, 0x6b, 0xd7, 0xae, 0x5d, 0x2c, 0x53,
    0x55, 0xcb, 0xbf, 0x00, 0x00, 0x00, 0xf2, 0x6f, 0xe9, 0x9c, 0x49, 0xb3, 0x66, 0xcd, 0xa7, 0x4c,
    0x99, 0x92, 0x79, 0xf8, 0x7d, 0xed, 0xb5, 0xdc, 0x86, 0x0d, 0x1b, 0x15, 0xd3, 0x3c, 0x5d, 0xf2,
    0x2f, 0x00, 0x00, 0x80, 0xfc, 0x5b, 0x7a, 0x27, 0x13, 0xca, 0xf1, 0xc7, 0x1f, 0xff, 0xfa, 0xeb,
    0xaf, 0xa7, 0x4f, 0xbe, 0x93, 0x27, 0x4f, 0x3e, 0xe2, 0x88, 0x5e, 0x45, 0x7c, 0xe6, 0x57, 0xfe,
    0x05, 0x00, 0x00, 0x90, 0x7f, 0xb7, 0x4b, 0xfe, 0x4d, 0x4c, 0xc1, 0x39, 0x39, 0x87, 0xdc, 0x70,
    0xc3, 0x0d, 0xef, 0xbc, 0xf3, 0x6e, 0x7c, 0x4a, 0xdf, 0x7c, 0xf3, 0xcd, 0x8c, 0x19, 0x33, 0x2f,
    0xbf, 0xfc, 0xf2, 0x03, 0x0e, 0x38, 0xb0, 0x18, 0x93, 0xaf, 0xfc, 0x0b, 0x00, 0x00, 0x20, 0xff,
    0x6e, 0xc7, 0xb3, 0xda, 0x66, 0x29, 0xf6, 0x23, 0xca, 0xbf, 0x00, 0x00, 0x00, 0xf2, 0xef, 0x8e,
    0x70, 0x1f, 0xe4, 0x5f, 0x00, 0x00, 0x00, 0xf9, 0x57, 0xfe, 0x05, 0x00, 0x00, 0x40, 0xfe, 0x95,
    0x7f, 0x01, 0x00, 0x00, 0xf8, 0x1f, 0xcd, 0xbf, 0xc7, 0x1c, 0x73, 0xcc, 0x8e, 0x96, 0x7f, 0xc3,
    0x25, 0xcb, 0xbf, 0x00, 0x00, 0x00, 0x3b, 0x5a, 0xfe, 0xed, 0xdb, 0xb7, 0xef, 0x8e, 0x96, 0x7f,
    0xc3, 0x25, 0xcb, 0xbf, 0x00, 0x00, 0x00, 0x3b, 0x5a, 0xfe, 0x1d, 0x3a, 0xf4, 0xea, 0x1d, 0x2d,
    0xff, 0x5e, 0x7b, 0xed, 0xb5, 0xf2, 0x2f, 0x00, 0x00, 0x40, 0x39, 0xce, 0x7d, 0x9f, 0x7f, 0xfe,
    0x79, 0x72, 0xe8, 0x5b, 0xb1, 0x62, 0x45, 0x49, 0x2c, 0x33, 0x54, 0x66, 0x6f, 0x42, 0x28, 0xe1,
    0x92, 0x93, 0xef, 0xc3, 0xdc, 0xb9, 0x73, 0xe5, 0x5f, 0x00, 0x00, 0x80, 0xf2, 0x11, 0xfd, 0x86,
    0x0d, 0x1b, 0x96, 0x6f, 0xbf, 0xe7, 0x23, 0x8f, 0x3c, 0x5a, 0x42, 0x8b, 0xed, 0x96, 0xb5, 0xe4,
    0x1b, 0xca, 0x63, 0x8f, 0x3d, 0x96, 0xef, 0x4d, 0x08, 0x37, 0x47, 0xfe, 0x05, 0x00, 0x00, 0x28,
    0x1f, 0x01, 0xb0, 0x57, 0xaf, 0x5e, 0x1b, 0x53, 0x94, 0x69, 0xd3, 0xa6, 0xb7, 0x6b, 0xd7, 0xae,
    0x42, 0xb9, 0x2e, 0x6d, 0xdb, 0xb6, 0x9b, 0x3e, 0x7d, 0x7a, 0xaa, 0x3b, 0x10, 0x6e, 0x8e, 0xfc,
    0x0b, 0x00, 0x00, 0x50, 0x6e, 0x3a, 0x40, 0xa7, 0x4c, 0x99, 0xbc, 0x51, 0x49, 0x2a, 0x93, 0x27,
    0x4f, 0xde, 0x71, 0x06, 0x81, 0x03, 0x00, 0x00, 0x94, 0xf7, 0xfc, 0x9b, 0x15, 0xf2, 0xdd, 0x21,
    0x87, 0x1c, 0x2a, 0xed, 0x26, 0x97, 0x70, 0x5b, 0xb6, 0xc4, 0x5f, 0x5f, 0x15, 0x00, 0x00, 0x80,
    0xf2, 0x12, 0x81, 0x87, 0x0f, 0x1f, 0x2e, 0xf0, 0x26, 0x96, 0x7b, 0xee, 0x19, 0x2e, 0xfc, 0x02,
    0x00, 0x00, 0x94, 0xbf, 0x51, 0xd0, 0x95, 0x2a, 0x55, 0x9e, 0x3a, 0x75, 0xaa, 0xd8, 0x1b, 0x95,
    0x70, 0x2b, 0xc2, 0x0d, 0x31, 0xf2, 0x19, 0x00, 0x00, 0xa0, 0x5c, 0x46, 0xe0, 0x50, 0x9e, 0x7d,
    0xf6, 0x39, 0xe1, 0x77, 0xec, 0xd8, 0x71, 0x1e, 0xfb, 0x05, 0x00, 0x00, 0x28, 0xf7, 0x11, 0x78,
    0xc0, 0x80, 0xd3, 0x76, 0xe4, 0xf0, 0x1b, 0x2e, 0x5f, 0xf8, 0x05, 0x00, 0x00, 0xd8, 0x41, 0x22,
    0x70, 0x28, 0x03, 0x07, 0x0e, 0x9c, 0x31, 0x63, 0xc6, 0xe2, 0xc5, 0x5f, 0xed, 0x08, 0x99, 0x37,
    0x5c, 0x66, 0xb8, 0xd8, 0x70, 0xc9, 0xe5, 0x7e, 0xbd, 0x63, 0x00, 0x00, 0x00, 0xf2, 0x4b, 0xc1,
    0x59, 0xcd, 0x9b, 0xef, 0x75, 0xf0, 0xc1, 0x39, 0xbd, 0x7b, 0xf7, 0xee, 0xd3, 0xe7, 0xd8, 0x3e,
    0xe5, 0xb0, 0x1c, 0x1b, 0x2e, 0x2d, 0x5c, 0x60, 0xb8, 0xcc, 0x68, 0x12, 0x30, 0xc9, 0x17, 0x00,
    0x00, 0x60, 0x47, 0xee, 0x0b, 0xde, 0x41, 0x8a, 0x4f, 0x1c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x32, 0xf7, 0xff, 0x01, 0x4b, 0x87, 0xd4, 0x84, 0x36, 0x30, 0x2a,
    0x00,
};

/* Z93C 原厂开机 Logo 在 boot 分区 RSCE 第二个阶段的 logo.bmp /
 * logo_kernel.bmp 中，格式为 1280x720、24 位、BI_RGB 未压缩、标准 BMP
 * (positive height, bottom-up rows)，U-Boot 会把它缩放显示到 1920x1080 LVDS。
 * 自定义 Logo 必须同格式/分辨率，写入前校验并统一成标准 bottom-up BMP。 */
static int validate_logo_bmp(const unsigned char *b, size_t len,
                             char *err, size_t errsz)
{
    if (len < 54 || b[0] != 'B' || b[1] != 'M') {
        snprintf(err, errsz, "不是有效的 BMP 文件");
        return -1;
    }
    if (len > Z93C_LOGO_MAX) {
        snprintf(err, errsz, "文件过大（%zu 字节，最大 %u 字节）", len, Z93C_LOGO_MAX);
        return -1;
    }
    uint32_t dib = rd_le32(b + 14);
    uint32_t off = rd_le32(b + 10);
    int32_t w = (int32_t)rd_le32(b + 18);
    int32_t h = (int32_t)rd_le32(b + 22);
    int32_t ah = h < 0 ? -h : h;
    uint16_t planes = rd_le16(b + 26);
    uint16_t bpp = rd_le16(b + 28);
    uint32_t comp = rd_le32(b + 30);
    if (dib < 40 || off < 54 || off > len) {
        snprintf(err, errsz, "BMP 文件头损坏（DIB=%u, 数据偏移=%u）", dib, off);
        return -1;
    }
    if (w != Z93C_LOGO_W || ah != Z93C_LOGO_H) {
        snprintf(err, errsz, "分辨率必须是 1280×720（当前 %d×%d）", (int)w, (int)ah);
        return -1;
    }
    if (planes != 1 || bpp != 24) {
        snprintf(err, errsz, "必须是 24 位 RGB BMP（当前 %u 位，planes=%u）",
                 (unsigned)bpp, (unsigned)planes);
        return -1;
    }
    if (comp != 0) {
        snprintf(err, errsz, "BMP 不能压缩（compression=%u，需要 BI_RGB=0）",
                 (unsigned)comp);
        return -1;
    }
    size_t stride = ((size_t)w * 3u + 3u) & ~(size_t)3u;
    if ((size_t)off + stride * (size_t)ah > len) {
        snprintf(err, errsz, "BMP 像素数据不完整（文件被截断）");
        return -1;
    }
    return 0;
}

static void normalize_logo_bmp(unsigned char *b, size_t len)
{
    /* U-Boot/Z93C RSCE 使用标准 BMP：height>0 且像素行自下而上。
     * 若输入是负 height（row0 在顶部），反转为标准 bottom-up 并改成 +720；
     * 已经是正 height 的标准 BMP 保持原样。 */
    int32_t h = (int32_t)rd_le32(b + 22);
    if (h >= 0) return;
    uint32_t ah = (uint32_t)(-h);
    uint32_t off = rd_le32(b + 10);
    int32_t w = (int32_t)rd_le32(b + 18);
    size_t stride = ((size_t)w * 3u + 3u) & ~(size_t)3u;
    if ((size_t)off + stride * (size_t)ah > len) return;
    unsigned char *data = b + off;
    for (int32_t y = 0; y < (int32_t)ah / 2; y++) {
        unsigned char *r1 = data + (size_t)y * stride;
        unsigned char *r2 = data + (size_t)(ah - 1 - (uint32_t)y) * stride;
        for (size_t i = 0; i < stride; i++) {
            unsigned char t = r1[i]; r1[i] = r2[i]; r2[i] = t;
        }
    }
    b[22] = (unsigned char)(ah & 0xff);
    b[23] = (unsigned char)((ah >> 8) & 0xff);
    b[24] = (unsigned char)((ah >> 16) & 0xff);
    b[25] = (unsigned char)((ah >> 24) & 0xff);
}

/* Load a custom boot logo from any uncompressed 24/32-bit BMP and scale it
 * to the 1280x720 24-bit BI_RGB bottom-up BMP used by the Z93C RSCE
 * resource.  This lets the GUI accept normal desktop BMPs such as
 * 1920x1080 24-bit images directly (no external convert step needed). */
static int load_custom_logo(const char *path, unsigned char **out, size_t *outlen,
                            char *err, size_t errsz)
{
    *out = NULL;
    *outlen = 0;
    unsigned char *in = NULL;
    size_t inlen = 0;
    if (read_whole_file(path, &in, &inlen, err, errsz) != 0) return -1;
    if (inlen < 54 || in[0] != 'B' || in[1] != 'M') {
        snprintf(err, errsz, "不是有效的 BMP 文件");
        free(in);
        return -1;
    }
    uint32_t dib = rd_le32(in + 14);
    uint32_t off = rd_le32(in + 10);
    int32_t iw = (int32_t)rd_le32(in + 18);
    int32_t ih = (int32_t)rd_le32(in + 22);
    int32_t ah = ih < 0 ? -ih : ih;
    uint16_t planes = rd_le16(in + 26);
    uint16_t bpp = rd_le16(in + 28);
    uint32_t comp = rd_le32(in + 30);
    if (dib < 40 || off < 54 || off > inlen) {
        snprintf(err, errsz, "BMP 文件头损坏（DIB=%u, 数据偏移=%u）", dib, off);
        free(in);
        return -1;
    }
    if (planes != 1 || (bpp != 24 && bpp != 32)) {
        snprintf(err, errsz, "必须是未压缩 24 位或 32 位 BMP（当前 %u 位，planes=%u）",
                 (unsigned)bpp, (unsigned)planes);
        free(in);
        return -1;
    }
    if (comp != 0) {
        snprintf(err, errsz, "BMP 不能压缩（compression=%u，需要 BI_RGB=0）",
                 (unsigned)comp);
        free(in);
        return -1;
    }
    if (iw <= 0 || ah <= 0 || iw > 8192 || ah > 8192) {
        snprintf(err, errsz, "BMP 尺寸无效（%d×%d，支持 1..8192）", (int)iw, (int)ah);
        free(in);
        return -1;
    }
    size_t ibytes = bpp / 8u;
    size_t istride = ((size_t)iw * ibytes + 3u) & ~(size_t)3u;
    if ((size_t)off + istride * (size_t)ah > inlen) {
        snprintf(err, errsz, "BMP 像素数据不完整（文件被截断）");
        free(in);
        return -1;
    }
    const int W = Z93C_LOGO_W, H = Z93C_LOGO_H;
    size_t olen = 54u + (size_t)W * 3u * (size_t)H;
    unsigned char *o = calloc(1, olen);
    if (!o) {
        snprintf(err, errsz, "内存不足，无法转换启动 logo");
        free(in);
        return -1;
    }
    o[0] = 'B'; o[1] = 'M';
    put_le32(o + 2, (uint32_t)olen);
    put_le32(o + 10, 54);
    put_le32(o + 14, 40);
    put_le32(o + 18, (uint32_t)W);
    put_le32(o + 22, (uint32_t)H);
    put_le16(o + 26, 1);
    put_le16(o + 28, 24);
    put_le32(o + 30, 0);
    put_le32(o + 34, (uint32_t)((size_t)W * 3u * (size_t)H));
    put_le32(o + 38, 2835);
    put_le32(o + 42, 2835);
    const unsigned char *px = in + off;
    unsigned char *dst = o + 54;
    size_t ostride = (size_t)W * 3u;
    for (int oy = 0; oy < H; oy++) {
        /* output BMP row 0 is the bottom row of the image */
        int oy_top = H - 1 - oy;
        float fy = (H > 1) ? (float)oy_top * (float)(ah - 1) / (float)(H - 1) : 0.0f;
        int y0 = (int)fy;
        int y1 = (y0 + 1 < ah) ? y0 + 1 : y0;
        float wy = fy - (float)y0;
        for (int ox = 0; ox < W; ox++) {
            float fx = (W > 1) ? (float)ox * (float)(iw - 1) / (float)(W - 1) : 0.0f;
            int x0 = (int)fx;
            int x1 = (x0 + 1 < iw) ? x0 + 1 : x0;
            float wx = fx - (float)x0;
            /* sample input row by top-down image coordinate */
            int sy0 = ih < 0 ? y0 : (ah - 1 - y0);
            int sy1 = ih < 0 ? y1 : (ah - 1 - y1);
            const unsigned char *p00 = px + (size_t)sy0 * istride + (size_t)x0 * ibytes;
            const unsigned char *p10 = px + (size_t)sy0 * istride + (size_t)x1 * ibytes;
            const unsigned char *p01 = px + (size_t)sy1 * istride + (size_t)x0 * ibytes;
            const unsigned char *p11 = px + (size_t)sy1 * istride + (size_t)x1 * ibytes;
            unsigned char *d = dst + (size_t)oy * ostride + (size_t)ox * 3u;
            for (int c = 0; c < 3; c++) {
                float v0 = (float)p00[c] * (1.0f - wx) + (float)p10[c] * wx;
                float v1 = (float)p01[c] * (1.0f - wx) + (float)p11[c] * wx;
                float v = v0 * (1.0f - wy) + v1 * wy;
                int iv = (int)(v + 0.5f);
                if (iv < 0) iv = 0;
                if (iv > 255) iv = 255;
                d[c] = (unsigned char)iv;
            }
        }
    }
    free(in);
    if (validate_logo_bmp(o, olen, err, errsz) != 0) {
        free(o);
        return -1;
    }
    normalize_logo_bmp(o, olen);
    *out = o;
    *outlen = olen;
    return 0;
}

static int build_logo_resource(const unsigned char *logo, size_t logo_len,
                               const unsigned char *dtb, size_t dtb_len,
                               unsigned char **out, size_t *out_len,
                               char *err, size_t errsz)
{
    if (validate_logo_bmp(logo, logo_len, err, errsz) != 0) return -1;
    if (dtb_len < 4 || dtb[0] != 0xd0 || dtb[1] != 0x0d || dtb[2] != 0xfe || dtb[3] != 0xed) {
        snprintf(err, errsz, "内核 DTB 不是有效的 FDT 文件");
        return -1;
    }
    /* Z93C 原厂 RSCE 资源包含两个 rk-kernel.dtb 条目 + logo.bmp +
     * logo_kernel.bmp（另有充电 battery_*.bmp，普通启动不需要）。U-Boot
     * 从 RSCE 读取控制 DTB 和开机 Logo；把我们的 DTB 以同名条目放入，
     * 避免 U-Boot 找不到 DTB。 */
    struct { const char *name; const unsigned char *data; size_t len; uint32_t off; } ents[4] = {
        { "rk-kernel.dtb", dtb, dtb_len, 0 },
        { "rk-kernel.dtb", dtb, dtb_len, 0 },
        { "logo.bmp", logo, logo_len, 0 },
        { "logo_kernel.bmp", logo, logo_len, 0 },
    };
    const uint32_t n = 4;
    uint32_t sec = 1 + n;              /* 0x200 header + n * 0x200 entries */
    size_t total = 0;
    for (uint32_t i = 0; i < n; i++) {
        ents[i].off = sec;
        uint32_t ds = (uint32_t)((ents[i].len + RSCE_PAGE - 1) / RSCE_PAGE);
        sec += ds;
        total = (size_t)sec * RSCE_PAGE;
    }
    if (total > RSCE_SECOND_MAX) {
        snprintf(err, errsz, "启动 logo resource 过大 (%zu bytes > 16 MiB)", total);
        return -1;
    }
    unsigned char *buf = calloc(1, total);
    if (!buf) {
        snprintf(err, errsz, "内存不足，无法生成启动 logo resource");
        return -1;
    }
    memcpy(buf, "RSCE", 4);
    buf[8] = 1; buf[9] = 1; buf[10] = 1; /* match vendor RSCE header flags */
    put_le32(buf + 12, n);                /* entry count */
    for (uint32_t i = 0; i < n; i++) {
        unsigned char *e = buf + RSCE_HDR_SIZE + (size_t)i * RSCE_ENTRY_SIZE;
        memcpy(e, "ENTR", 4);
        strncpy((char *)e + 4, ents[i].name, 255);
        put_le32(e + 0x104, ents[i].off);      /* offset in 512-byte sectors */
        put_le32(e + 0x108, (uint32_t)ents[i].len);
        memcpy(buf + (size_t)ents[i].off * RSCE_PAGE, ents[i].data, ents[i].len);
    }
    *out = buf;
    *out_len = total;
    return 0;
}

/* Load the boot logo.  If logo_override is non-empty, use that custom raw BMP
 * (validated 1280x720 24-bit); otherwise load bootfs/sunniwell-logo.bmp.gz.
 * Returns 0 with *logo=NULL when the built-in file is absent and no custom
 * logo was given (old images keep working without the splash). */
static int load_default_logo(unsigned char **logo, size_t *logo_len,
                             char *err, size_t errsz)
{
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
        snprintf(err, errsz, "zlib 初始化失败");
        return -1;
    }
    unsigned char *buf = malloc(Z93C_LOGO_MAX);
    if (!buf) {
        inflateEnd(&zs);
        snprintf(err, errsz, "内存不足，无法解压启动 logo");
        return -1;
    }
    zs.next_in = (Bytef *)Z93C_DEFAULT_LOGO_GZ;
    zs.avail_in = (uInt)sizeof(Z93C_DEFAULT_LOGO_GZ);
    zs.next_out = buf;
    zs.avail_out = (uInt)Z93C_LOGO_MAX;
    int rc = inflate(&zs, Z_FINISH);
    size_t len = (size_t)zs.total_out;
    inflateEnd(&zs);
    if (rc != Z_STREAM_END || len == 0) {
        snprintf(err, errsz, "内置启动 logo 解压失败 (zlib=%d)", rc);
        free(buf);
        return -1;
    }
    if (validate_logo_bmp(buf, len, err, errsz) != 0) {
        char e[256];
        snprintf(e, sizeof(e), "%s", err);
        snprintf(err, errsz, "内置启动 logo 无效: %s", e);
        free(buf);
        return -1;
    }
    *logo = buf;
    *logo_len = len;
    return 0;
}

/* Load the boot logo: custom 1280x720 24-bit BMP if provided, otherwise the
 * embedded original Z93C splash (China Mobile cloud computer). */
static int load_boot_logo(const char *bootfs, const char *logo_override,
                          unsigned char **logo, size_t *logo_len,
                          char *err, size_t errsz)
{
    (void)bootfs;
    if (logo_override && logo_override[0]) {
        char e[320] = "";
        if (load_custom_logo(logo_override, logo, logo_len, e, sizeof(e)) != 0) {
            snprintf(err, errsz, "自定义开机 Logo 无效 (%.400s): %s", logo_override, e);
            return -1;
        }
        return 0;
    }
    return load_default_logo(logo, logo_len, err, errsz);
}

static uint32_t rd_be32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void wr_be32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

/* Exact match of a property name in the FDT strings block. */
static int fdt_has_prop_name(const unsigned char *d, size_t len, const char *want)
{
    if (len < 40 || rd_be32(d) != 0xd00dfeedu) return 0;
    uint32_t off = rd_be32(d + 12), size = rd_be32(d + 32);
    if ((uint64_t)off + size > len || !size) return 0;
    size_t wl = strlen(want), i = 0;
    while (i < size) {
        const char *s = (const char *)(d + off + i);
        size_t l = strnlen(s, size - i);
        if (l == wl && memcmp(s, want, wl) == 0) return 1;
        i += l + 1;
    }
    return 0;
}

static int fdt_find_node_prop_end(const unsigned char *d, uint32_t off, uint32_t sz,
                                  size_t pos, const char *target,
                                  size_t *insert_pos, int *found, int depth)
{
    if (depth > 64 || pos + 4 > sz) return -1;
    if (rd_be32(d + off + pos) != 1) return -1;
    const char *name = (const char *)(d + off + pos + 4);
    size_t nl = strnlen(name, sz - pos - 4);
    if (pos + 4 + nl >= sz) return -1;
    size_t p = pos + 4 + ((nl + 1 + 3u) & ~(size_t)3u);
    while (p + 4 <= sz) {
        uint32_t t = rd_be32(d + off + p);
        if (t == 3) {
            if (p + 12 > sz) return -1;
            uint32_t l = rd_be32(d + off + p + 4);
            size_t adv = 12u + (((size_t)l + 3u) & ~(size_t)3u);
            if (p + adv > sz) return -1;
            p += adv;
        } else if (t == 4) {
            p += 4;
        } else {
            break;
        }
    }
    if (strcmp(name, target) == 0) {
        *insert_pos = p;
        *found = 1;
        return 0;
    }
    while (p + 4 <= sz) {
        uint32_t t = rd_be32(d + off + p);
        if (t == 2) return (int)(p + 4);
        if (t == 4) { p += 4; continue; }
        if (t == 1) {
            int r = fdt_find_node_prop_end(d, off, sz, p, target, insert_pos, found, depth + 1);
            if (r < 0) return -1;
            if (*found) return r;
            p = (size_t)r;
            continue;
        }
        return -1;
    }
    return -1;
}

/* Ensure a boolean property exists in a given node, editing the FDT in
 * memory (adds the property at the end of the node's property list and
 * appends its name to the strings block).  Used so the vendor U-Boot sees
 * the unprefixed "dual-channel" property even with bootfs prepared from an
 * older Armbian image (kernel driver accepts this name too). */
static int fdt_add_bool_prop(unsigned char **dtb, size_t *dlen,
                             const char *node, const char *prop,
                             char *err, size_t errsz)
{
    unsigned char *d = *dtb;
    size_t len = *dlen;
    if (len < 40 || rd_be32(d) != 0xd00dfeedu) {
        snprintf(err, errsz, "DTB 不是有效的 FDT 文件");
        return -1;
    }
    if (fdt_has_prop_name(d, len, prop)) return 0;
    uint32_t total = rd_be32(d + 4);
    uint32_t off_struct = rd_be32(d + 8);
    uint32_t off_str = rd_be32(d + 12);
    uint32_t size_str = rd_be32(d + 32);
    uint32_t size_struct = rd_be32(d + 36);
    if (total > len || (uint64_t)off_struct + size_struct > total ||
        (uint64_t)off_str + size_str > total) {
        snprintf(err, errsz, "DTB 头部/数据块损坏");
        return -1;
    }
    size_t insert_pos = 0;
    int found = 0;
    if (fdt_find_node_prop_end(d, off_struct, size_struct, 0, node,
                               &insert_pos, &found, 0) < 0 || !found) {
        snprintf(err, errsz, "DTB 中找不到节点 %s，无法添加 %s 属性", node, prop);
        return -1;
    }
    size_t plen = strlen(prop) + 1;
    size_t newlen = (size_t)total + 12u + plen;
    newlen = (newlen + 3u) & ~(size_t)3u;
    unsigned char *buf = calloc(1, newlen);
    if (!buf) {
        snprintf(err, errsz, "内存不足，无法修补 DTB");
        return -1;
    }
    size_t pre = (size_t)off_struct + insert_pos;
    memcpy(buf, d, pre);
    wr_be32(buf + pre, 3);              /* FDT_PROP */
    wr_be32(buf + pre + 4, 0);          /* len = 0 (boolean) */
    wr_be32(buf + pre + 8, size_str);   /* nameoff into strings block */
    memcpy(buf + pre + 12, d + pre, (size_t)total - pre);
    size_t append_at = (size_t)off_str + 12u + size_str;
    if (append_at + plen > newlen) {
        free(buf);
        snprintf(err, errsz, "DTB 重排空间计算错误");
        return -1;
    }
    memcpy(buf + append_at, prop, plen);
    wr_be32(buf + 4, (uint32_t)newlen);
    wr_be32(buf + 12, (uint32_t)(off_str + 12u));
    wr_be32(buf + 32, (uint32_t)(size_str + plen));
    wr_be32(buf + 36, (uint32_t)(size_struct + 12u));
    free(d);
    *dtb = buf;
    *dlen = newlen;
    return 0;
}

/* Return position just after the END_NODE of the node starting at pos. */
static int fdt_node_skip(const unsigned char *d, uint32_t off, uint32_t sz,
                         size_t pos, int depth)
{
    if (depth > 64 || pos + 4 > sz) return -1;
    if (rd_be32(d + off + pos) != 1) return -1;
    const char *name = (const char *)(d + off + pos + 4);
    size_t nl = strnlen(name, sz - pos - 4);
    if (pos + 4 + nl >= sz) return -1;
    size_t p = pos + 4 + ((nl + 1 + 3u) & ~(size_t)3u);
    while (p + 4 <= sz) {
        uint32_t t = rd_be32(d + off + p);
        if (t == 3) {
            if (p + 12 > sz) return -1;
            uint32_t l = rd_be32(d + off + p + 4);
            size_t adv = 12u + (((size_t)l + 3u) & ~(size_t)3u);
            if (p + adv > sz) return -1;
            p += adv;
        } else if (t == 4) {
            p += 4;
        } else {
            break;
        }
    }
    while (p + 4 <= sz) {
        uint32_t t = rd_be32(d + off + p);
        if (t == 2) return (int)(p + 4);
        if (t == 4) { p += 4; continue; }
        if (t == 1) {
            int nxt = fdt_node_skip(d, off, sz, p, depth + 1);
            if (nxt < 0) return -1;
            p = (size_t)nxt;
            continue;
        }
        return -1;
    }
    return -1;
}

/* Does a specific node already contain a property with this name? */
static int fdt_node_has_prop(const unsigned char *d, uint32_t off, uint32_t sz,
                             size_t pos, const char *target, const char *prop,
                             int depth)
{
    if (depth > 64 || pos + 4 > sz) return 0;
    if (rd_be32(d + off + pos) != 1) return 0;
    const char *name = (const char *)(d + off + pos + 4);
    size_t nl = strnlen(name, sz - pos - 4);
    if (pos + 4 + nl >= sz) return 0;
    size_t p = pos + 4 + ((nl + 1 + 3u) & ~(size_t)3u);
    uint32_t str_base = rd_be32(d + 12);
    while (p + 4 <= sz) {
        uint32_t t = rd_be32(d + off + p);
        if (t == 3) {
            if (p + 12 > sz) return 0;
            uint32_t l = rd_be32(d + off + p + 4);
            uint32_t noff = rd_be32(d + off + p + 8);
            size_t adv = 12u + (((size_t)l + 3u) & ~(size_t)3u);
            if (p + adv > sz) return 0;
            if (strcmp(name, target) == 0) {
                const char *pn = (const char *)(d + str_base + noff);
                if (strcmp(pn, prop) == 0) return 1;
            }
            p += adv;
        } else if (t == 4) {
            p += 4;
        } else {
            break;
        }
    }
    if (strcmp(name, target) == 0) return 0;
    while (p + 4 <= sz) {
        uint32_t t = rd_be32(d + off + p);
        if (t == 2) return 0;
        if (t == 4) { p += 4; continue; }
        if (t == 1) {
            if (fdt_node_has_prop(d, off, sz, p, target, prop, depth + 1)) return 1;
            /* skip over this child node */
            int skip = fdt_node_skip(d, off, sz, p, depth + 1);
            if (skip < 0) return 0;
            p = (size_t)skip;
            continue;
        }
        return 0;
    }
    return 0;
}

/* Ensure a u32 property exists on a given node. */
static int fdt_add_u32_prop(unsigned char **dtb, size_t *dlen,
                            const char *node, const char *prop, uint32_t val,
                            char *err, size_t errsz)
{
    unsigned char *d = *dtb;
    size_t len = *dlen;
    if (len < 40 || rd_be32(d) != 0xd00dfeedu) {
        snprintf(err, errsz, "DTB 不是有效的 FDT 文件");
        return -1;
    }
    uint32_t total = rd_be32(d + 4);
    uint32_t off_struct = rd_be32(d + 8);
    uint32_t off_str = rd_be32(d + 12);
    uint32_t size_str = rd_be32(d + 32);
    uint32_t size_struct = rd_be32(d + 36);
    if (total > len || (uint64_t)off_struct + size_struct > total ||
        (uint64_t)off_str + size_str > total) {
        snprintf(err, errsz, "DTB 头部/数据块损坏");
        return -1;
    }
    if (fdt_node_has_prop(d, off_struct, size_struct, 0, node, prop, 0)) return 0;
    size_t insert_pos = 0;
    int found = 0;
    if (fdt_find_node_prop_end(d, off_struct, size_struct, 0, node,
                               &insert_pos, &found, 0) < 0 || !found) {
        snprintf(err, errsz, "DTB 中找不到节点 %s，无法添加 %s 属性", node, prop);
        return -1;
    }
    size_t plen = strlen(prop) + 1;
    size_t newlen = (size_t)total + 16u + plen;
    newlen = (newlen + 3u) & ~(size_t)3u;
    unsigned char *buf = calloc(1, newlen);
    if (!buf) {
        snprintf(err, errsz, "内存不足，无法修补 DTB");
        return -1;
    }
    size_t pre = (size_t)off_struct + insert_pos;
    memcpy(buf, d, pre);
    wr_be32(buf + pre, 3);              /* FDT_PROP */
    wr_be32(buf + pre + 4, 4);          /* len = 4 */
    wr_be32(buf + pre + 8, size_str);   /* nameoff into strings block */
    wr_be32(buf + pre + 12, val);       /* big-endian u32 */
    memcpy(buf + pre + 16, d + pre, (size_t)total - pre);
    size_t append_at = (size_t)off_str + 16u + size_str;
    if (append_at + plen > newlen) {
        free(buf);
        snprintf(err, errsz, "DTB 重排空间计算错误");
        return -1;
    }
    memcpy(buf + append_at, prop, plen);
    wr_be32(buf + 4, (uint32_t)newlen);
    wr_be32(buf + 12, (uint32_t)(off_str + 16u));
    wr_be32(buf + 32, (uint32_t)(size_str + plen));
    wr_be32(buf + 36, (uint32_t)(size_struct + 16u));
    free(d);
    *dtb = buf;
    *dlen = newlen;
    return 0;
}

static int build_boot_a(const char *bootfs, const char *logo_override,
                        const char *outpath, char *err, size_t errsz)
{
    char p_image[1024], p_dtb[1024];
    snprintf(p_image, sizeof(p_image), "%s/Image", bootfs);
    snprintf(p_dtb, sizeof(p_dtb), "%s/dtb/rockchip/rk3568-z93c.dtb", bootfs);
    unsigned char *kernel = NULL, *ramdisk = NULL, *dtb = NULL;
    unsigned char *logo = NULL, *second = NULL;
    size_t klen = 0, rlen = 0, dlen = 0, llen = 0, slen = 0;
    if (read_whole_file(p_image, &kernel, &klen, err, errsz) != 0) return -1;
    if (load_raw_initrd(bootfs, &ramdisk, &rlen, err, errsz) != 0) { free(kernel); return -1; }
    if (read_whole_file(p_dtb, &dtb, &dlen, err, errsz) != 0) {
        free(kernel); free(ramdisk); return -1;
    }
    /* Vendor U-Boot needs the unprefixed "dual-channel" property on &lvds;
     * older card bootfs DTBs only carry "rockchip,dual-channel". */
    if (fdt_add_bool_prop(&dtb, &dlen, "lvds", "dual-channel", err, errsz) != 0) {
        free(kernel); free(ramdisk); free(dtb); return -1;
    }
    /* Vendor U-Boot's dwmac/eqos driver reads max-speed from the GMAC
     * controller node, and 1G TX on this board is unreliable: force 100M
     * in every boot_a we build (kernel already has PHY-node max-speed). */
    if (fdt_add_u32_prop(&dtb, &dlen, "ethernet@fe010000", "max-speed", 100,
                         err, errsz) != 0) {
        free(kernel); free(ramdisk); free(dtb); return -1;
    }
    if (load_boot_logo(bootfs, logo_override, &logo, &llen, err, errsz) != 0) {
        free(kernel); free(ramdisk); free(dtb); return -1;
    }
    if (build_logo_resource(logo, llen, dtb, dlen, &second, &slen, err, errsz) != 0) {
        free(kernel); free(ramdisk); free(dtb); free(logo); return -1;
    }
    const uint32_t page = 2048;
    const uint32_t base = 0x10000000u;
    const uint32_t kernel_addr = base + 0x00008000u;
    const uint32_t ramdisk_addr = base + 0x01000000u;
    const uint32_t tags_addr = base + 0x00000100u;
    const uint64_t dtb_addr = (uint64_t)base + 0x01f00000ull;
    const char *cmdline =
        "root=/dev/mmcblk0p17 rootwait rootfstype=ext4 console=ttyFIQ0,1500000 "
        "earlycon=uart8250,mmio32,0xfe660000 consoleblank=0 loglevel=7 cma=256M "
        "panic=20 softlockup_panic=1 softlockup_all_cpu_backtrace=1 "
        "hardlockup_all_cpu_backtrace=1 hung_task_panic=1 "
        "rcupdate.rcu_cpu_stall_timeout=30 sysrq_always_enabled";
    const uint32_t os_version = (11u << 14);
    const uint32_t os_patch_level = (21u << 4) | 7u;

    unsigned char hdr[2048];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "ANDROID!", 8);
    put_le32(hdr + 8, (uint32_t)klen);
    put_le32(hdr + 12, kernel_addr);
    put_le32(hdr + 16, (uint32_t)rlen);
    put_le32(hdr + 20, ramdisk_addr);
    put_le32(hdr + 24, (uint32_t)slen);
    put_le32(hdr + 28, slen ? (base + 0x00f00000u) : 0);
    put_le32(hdr + 32, tags_addr);
    put_le32(hdr + 36, page);
    put_le32(hdr + 40, 2);
    put_le32(hdr + 44, (os_version << 11) | os_patch_level);
    size_t cl = strlen(cmdline);
    if (cl > 511) cl = 511;
    memcpy(hdr + 64, cmdline, cl);

    SHA1Ctx sh;
    sha1_init(&sh);
    sha1_update(&sh, kernel, klen);
    unsigned char sz[4];
    put_le32(sz, (uint32_t)klen); sha1_update(&sh, sz, 4);
    sha1_update(&sh, ramdisk, rlen);
    put_le32(sz, (uint32_t)rlen); sha1_update(&sh, sz, 4);
    if (second && slen) {
        sha1_update(&sh, second, slen);
        put_le32(sz, (uint32_t)slen); sha1_update(&sh, sz, 4);
    } else {
        put_le32(sz, 0); sha1_update(&sh, sz, 4);
    }
    put_le32(sz, 0); sha1_update(&sh, sz, 4);
    sha1_update(&sh, dtb, dlen);
    put_le32(sz, (uint32_t)dlen); sha1_update(&sh, sz, 4);
    unsigned char id[20];
    sha1_final(&sh, id);
    memcpy(hdr + 576, id, 20);

    put_le32(hdr + 1632, 0);
    put_le64(hdr + 1636, 0);
    put_le32(hdr + 1644, 1660);
    put_le32(hdr + 1648, (uint32_t)dlen);
    put_le64(hdr + 1652, dtb_addr);

    int fd = open(outpath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        snprintf(err, errsz, "无法创建 %s: %s", outpath, strerror(errno));
        free(kernel); free(ramdisk); free(dtb); free(logo); free(second);
        return -1;
    }
    int rc = 0;
    if (write_padded(fd, hdr, 1660, page) != 0) rc = -1;
    if (!rc && write_padded(fd, kernel, klen, page) != 0) rc = -1;
    if (!rc && write_padded(fd, ramdisk, rlen, page) != 0) rc = -1;
    if (!rc && second && slen && write_padded(fd, second, slen, page) != 0) rc = -1;
    if (!rc && write_padded(fd, dtb, dlen, page) != 0) rc = -1;
    if (!rc && ftruncate(fd, (off_t)BOOTIMG_SIZE) != 0) rc = -1;
    if (!rc && fsync(fd) != 0) rc = -1;
    if (rc != 0) snprintf(err, errsz, "写入 %s 失败: %s", outpath, strerror(errno));
    close(fd);
    free(kernel); free(ramdisk); free(dtb); free(logo); free(second);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Embedded card-only serial agent + one-shot systemd unit            */
/* ------------------------------------------------------------------ */

static const char *AGENT_SCRIPT =
    "#!/bin/sh\n"
    "# Injected by sunniwell-z93c-flasher; runs ONLY on the prepared USB/TF card.\n"
    "FLAG=/root/recovery/z93c_agent_active\n"
    "BOOTIMG=/root/recovery/boot_a_armbian.img\n"
    "LOG=/run/z93c_agent.log\n"
    "DST=/dev/mmcblk0p17\n"
    "BOOT=/dev/mmcblk0p7\n"
    "RECOV=/dev/mmcblk0p8\n"
    "BKBOOT=/root/recovery/bk_boot_prev.img\n"
    "BKRECOV=/root/recovery/bk_recovery_prev.img\n"
    "LOGO=/root/recovery/custom_logo.bmp\n"
    "LOGOHELPER=/usr/local/bin/z93c-logo-patch.py\n"
    "say() { printf '%s\\n' \"$*\"; printf '%s\\n' \"$*\" >> \"$LOG\" 2>/dev/null; }\n"
    "SRC=$(findmnt -no SOURCE / 2>/dev/null)\n"
    "if [ \"$SRC\" != \"/dev/sda2\" ]; then\n"
    "    say \"Z93C_AGENT_SKIP root=$SRC\"\n"
    "    rm -f \"$FLAG\"\n"
    "    exit 0\n"
    "fi\n"
    "[ -f \"$FLAG\" ] || { say \"Z93C_AGENT_SKIP no-flag\"; exit 0; }\n"
    "[ -f \"$BOOTIMG\" ] || { say \"Z93C_AGENT_ERROR missing-bootimg\"; exit 1; }\n"
    "\n"
    "precheck() {\n"
    "    case \"$SRC\" in\n"
    "      /dev/mmcblk*) echo \"root-on-emmc\"; return 1;;\n"
    "      /dev/sd*) ;;\n"
    "      *) echo \"root-not-usb:$SRC\"; return 1;;\n"
    "    esac\n"
    "    [ -f \"$FLAG\" ] || { echo \"no-agent-flag\"; return 1; }\n"
    "    [ -f \"$BOOTIMG\" ] || { echo \"missing-bootimg\"; return 1; }\n"
    "    [ \"$(stat -c%s \"$BOOTIMG\" 2>/dev/null)\" = \"167772160\" ] || { echo \"bad-bootimg-size\"; return 1; }\n"
    "    [ -b \"$DST\" ] || { echo \"missing-$DST\"; return 1; }\n"
    "    [ \"$(cat /sys/class/block/mmcblk0p17/partition 2>/dev/null)\" = \"17\" ] || { echo \"unexpected-p17\"; return 1; }\n"
    "    findmnt -rn \"$DST\" >/dev/null 2>&1 && { echo \"$DST-mounted\"; return 1; }\n"
    "    [ -b \"$BOOT\" ] || { echo \"missing-$BOOT\"; return 1; }\n"
    "    findmnt -rn \"$BOOT\" >/dev/null 2>&1 && { echo \"$BOOT-mounted\"; return 1; }\n"
    "    SRC_SZ=$(blockdev --getsize64 \"$SRC\" 2>/dev/null)\n"
    "    DST_SZ=$(blockdev --getsize64 \"$DST\" 2>/dev/null)\n"
    "    P7_SZ=$(blockdev --getsize64 \"$BOOT\" 2>/dev/null)\n"
    "    [ -n \"$SRC_SZ\" ] && [ -n \"$DST_SZ\" ] && [ -n \"$P7_SZ\" ] || { echo \"blockdev-failed\"; return 1; }\n"
    "    [ \"$DST_SZ\" -ge \"$SRC_SZ\" ] || { echo \"p17-smaller-than-rootfs\"; return 1; }\n"
    "    # Boot layout: original Z93C has p7 (boot 40MiB) + p8 (recovery 120MiB);\n"
    "    # merged layout has one p7 (boot 160MiB) and no p8.\n"
    "    P7_START=$(cat /sys/class/block/mmcblk0p7/start 2>/dev/null)\n"
    "    P7_SECT=$(cat /sys/class/block/mmcblk0p7/size 2>/dev/null)\n"
    "    LAYOUT=bad\n"
    "    if [ \"$P7_START\" = \"51200\" ] && [ \"$P7_SECT\" = \"327680\" ] && [ ! -e /dev/mmcblk0p8 ]; then\n"
    "        LAYOUT=merged\n"
    "    elif [ -b \"$RECOV\" ]; then\n"
    "        findmnt -rn \"$RECOV\" >/dev/null 2>&1 && { echo \"$RECOV-mounted\"; return 1; }\n"
    "        P8_START=$(cat /sys/class/block/mmcblk0p8/start 2>/dev/null)\n"
    "        P8_SECT=$(cat /sys/class/block/mmcblk0p8/size 2>/dev/null)\n"
    "        if [ \"$P7_START\" = \"51200\" ] && [ \"$P7_SECT\" = \"81920\" ] && \\\n"
    "           [ \"$P8_START\" = \"133120\" ] && [ \"$P8_SECT\" = \"245760\" ]; then\n"
    "            LAYOUT=standard\n"
    "        fi\n"
    "    fi\n"
    "    [ \"$LAYOUT\" != \"bad\" ] || { echo \"merge-layout-mismatch\"; return 1; }\n"
    "    # Data layout: original Z93C has p16 super 3GiB + p17 userdata 24.5GiB;\n"
    "    # merged layout deletes p16 and expands p17 to 27.5GiB (p17 starts at\n"
    "    # original p16 start 3366912, ends 61079488).\n"
    "    P17_START=$(cat /sys/class/block/mmcblk0p17/start 2>/dev/null)\n"
    "    P17_SECT=$(cat /sys/class/block/mmcblk0p17/size 2>/dev/null)\n"
    "    DATA=bad\n"
    "    if [ -b /dev/mmcblk0p16 ] && \\\n"
    "       [ \"$(cat /sys/class/block/mmcblk0p16/start 2>/dev/null)\" = \"3366912\" ] && \\\n"
    "       [ \"$P17_START\" = \"9740288\" ] && [ \"$P17_SECT\" = \"51339201\" ]; then\n"
    "        findmnt -rn /dev/mmcblk0p16 >/dev/null 2>&1 && { echo \"mmcblk0p16-mounted\"; return 1; }\n"
    "        DATA=orig\n"
    "    elif [ ! -e /sys/class/block/mmcblk0p16 ] && \\\n"
    "         [ \"$P17_START\" = \"3366912\" ] && [ \"$P17_SECT\" = \"57712577\" ]; then\n"
    "        DATA=merged\n"
    "    fi\n"
    "    [ \"$DATA\" != \"bad\" ] || { echo \"data-layout-mismatch\"; return 1; }\n"
    "    if [ \"$LAYOUT\" = \"standard\" ] || [ \"$DATA\" = \"orig\" ]; then\n"
    "        command -v sgdisk >/dev/null 2>&1 || { echo \"missing-tool-sgdisk\"; return 1; }\n"
    "    fi\n"
    "    FREE_KB=$(df -Pk / 2>/dev/null | awk 'NR==2{print $4}')\n"
    "    [ -n \"$FREE_KB\" ] || { echo \"not-enough-free-space-for-backup\"; return 1; }\n"
    "    [ \"$FREE_KB\" -ge 409600 ] || { echo \"not-enough-free-space-for-backup\"; return 1; }\n"
    "    for c in dd sha256sum e2fsck resize2fs fsfreeze findmnt blockdev stat df head sync sleep python3; do\n"
    "        command -v \"$c\" >/dev/null 2>&1 || { echo \"missing-tool-$c\"; return 1; }\n"
    "    done\n"
    "    echo \"OK root=$SRC bootimg=167772160 p7=$P7_SZ p17=$DST_SZ rootfs=$SRC_SZ free_kb=$FREE_KB layout=$LAYOUT data=$DATA\"\n"
    "    return 0\n"
    "}\n"
    "\n"
    "say \"Z93C_AGENT_READY root=$SRC size=$(stat -c%s \"$BOOTIMG\" 2>/dev/null) ver=3\"\n"
    "while IFS= read -r line; do\n"
    "    case \"$line\" in\n"
    "      *Z93C_AGENT_PING*) say \"Z93C_AGENT_PONG\"; ;;\n"
    "      *Z93C_AGENT_CHECK*)\n"
    "        R=$(precheck 2>/dev/null)\n"
    "        if [ \"${R%% *}\" = \"OK\" ]; then say \"Z93C_AGENT_CHECK_OK $R\"; else say \"Z93C_AGENT_CHECK_FAIL reason=${R:-unknown}\"; fi\n"
    "        ;;\n"
    "      *Z93C_LOGO_ONLY_NOW*)\n"
    "        [ -f \"$LOGO\" ] || { say \"Z93C_LOGO_ONLY_FAIL reason=no-custom-logo\"; continue; }\n"
    "        [ -f \"$LOGOHELPER\" ] || { say \"Z93C_LOGO_ONLY_FAIL reason=missing-logo-helper\"; continue; }\n"
    "        [ -b \"$BOOT\" ] || { say \"Z93C_LOGO_ONLY_FAIL reason=missing-p7\"; continue; }\n"
    "        R=$(precheck 2>/dev/null)\n"
    "        [ \"${R%% *}\" = \"OK\" ] || { say \"Z93C_LOGO_ONLY_FAIL reason=precheck-${R:-unknown}\"; continue; }\n"
    "        say \"Z93C_AGENT_ACK logo=$LOGO\"\n"
    "        say \"Z93C_EMMC_INSTALL_STEP backup_logo\"\n"
    "        dd if=\"$BOOT\" of=\"$BKBOOT\" bs=4M conv=fsync status=progress >>\"$LOG\" 2>&1 || { say \"Z93C_LOGO_ONLY_FAIL reason=logo-backup-failed\"; exit 1; }\n"
    "        sync\n"
    "        say \"Z93C_EMMC_INSTALL_STEP write_logo\"\n"
    "        OUT=$(python3 \"$LOGOHELPER\" patch \"$BOOT\" \"$LOGO\" 2>&1)\n"
    "        rc=$?\n"
    "        if [ \"$rc\" -ne 0 ]; then say \"Z93C_LOGO_ONLY_FAIL reason=logo-write-failed\"; printf '%s\\n' \"$OUT\" >> \"$LOG\"; exit 1; fi\n"
    "        sync\n"
    "        say \"Z93C_LOGO_ONLY_OK $OUT\"\n"
    "        ;;\n"
    "      *Z93C_FLASH_EMMC_NOW*|*Z93C_MERGE_EMMC_NOW*)\n"
    "        R=$(precheck 2>/dev/null)\n"
    "        if [ \"${R%% *}\" != \"OK\" ]; then say \"Z93C_EMMC_INSTALL_FAIL precheck-${R:-unknown}\"; exit 1; fi\n"
    "        say \"Z93C_AGENT_ACK bootimg=$BOOTIMG precheck=$R\"\n"
    "        LAYOUT=$(printf '%s\\n' \"$R\" | sed -n 's/.*layout=\\([^ ]*\\).*/\\1/p')\n"
    "        DATA=$(printf '%s\\n' \"$R\" | sed -n 's/.*data=\\([^ ]*\\).*/\\1/p')\n"
    "        if [ \"$LAYOUT\" = \"standard\" ] || [ \"$DATA\" = \"orig\" ]; then\n"
    "            say \"Z93C_EMMC_INSTALL_STEP backup_gpt\"\n"
    "            cp -f /root/recovery/emmc_gpt_before_merge.bin /root/recovery/emmc_gpt_before_merge.prev.bin 2>/dev/null || true\n"
    "            sgdisk --backup=/root/recovery/emmc_gpt_before_merge.bin /dev/mmcblk0 >>\"$LOG\" 2>&1 || { say \"Z93C_EMMC_INSTALL_FAIL merge-backup-failed\"; exit 1; }\n"
    "            [ -s /root/recovery/emmc_gpt_before_merge.bin ] || { say \"Z93C_EMMC_INSTALL_FAIL merge-backup-failed\"; exit 1; }\n"
    "            sgdisk --print /dev/mmcblk0 > /root/recovery/emmc_gpt_before_merge.txt 2>>\"$LOG\" || true\n"
    "            if [ \"$LAYOUT\" = \"standard\" ]; then\n"
    "                say \"Z93C_EMMC_INSTALL_STEP backup_old_boot\"\n"
    "                dd if=\"$BOOT\" of=\"$BKBOOT\" bs=4M conv=fsync status=progress >>\"$LOG\" 2>&1 || { say \"Z93C_EMMC_INSTALL_FAIL old-boot-backup-failed\"; exit 1; }\n"
    "                say \"Z93C_EMMC_INSTALL_STEP backup_old_recovery\"\n"
    "                dd if=\"$RECOV\" of=\"$BKRECOV\" bs=4M conv=fsync status=progress >>\"$LOG\" 2>&1 || { say \"Z93C_EMMC_INSTALL_FAIL old-recovery-backup-failed\"; exit 1; }\n"
    "            elif [ ! -f \"$BKBOOT\" ]; then\n"
    "                say \"Z93C_EMMC_INSTALL_STEP backup_boot_a\"\n"
    "                dd if=\"$BOOT\" of=\"$BKBOOT\" bs=4M conv=fsync status=progress >>\"$LOG\" 2>&1 || { say \"Z93C_EMMC_INSTALL_FAIL boot-a-backup-failed\"; exit 1; }\n"
    "            fi\n"
    "            say \"Z93C_EMMC_INSTALL_STEP merge_gpt\"\n"
    "            SGOPT=\"\"\n"
    "            if [ \"$LAYOUT\" = \"standard\" ]; then\n"
    "                # p7 boot 51200..133119 (40MiB) + p8 recovery 133120..378879 (120MiB)\n"
    "                # -> one p7 boot 51200..378879 (160MiB); keep p9..p17 numbers unchanged.\n"
    "                SGOPT=\"$SGOPT --delete=7 --delete=8 --new=7:51200:378879 --typecode=7:8300 --change-name=7:boot\"\n"
    "            fi\n"
    "            if [ \"$DATA\" = \"orig\" ]; then\n"
    "                say \"Z93C_EMMC_INSTALL_STEP merge_data_gpt\"\n"
    "                # p16 super 3GiB (3366912..9740287) + p17 userdata 24.5GiB\n"
    "                # (9740288..61079488) -> one p17 userdata 3366912..61079488\n"
    "                # (27.5GiB).  p16 is Android super and unused by Armbian.\n"
    "                SGOPT=\"$SGOPT --delete=16 --delete=17 --new=17:3366912:61079488 --typecode=17:8300 --change-name=17:userdata\"\n"
    "            fi\n"
    "            sgdisk $SGOPT /dev/mmcblk0 >>\"$LOG\" 2>&1 || { say \"Z93C_EMMC_INSTALL_FAIL merge-sgdisk-failed\"; exit 1; }\n"
    "            sync\n"
    "            blockdev --rereadpt /dev/mmcblk0 >>\"$LOG\" 2>&1 || true\n"
    "            command -v partprobe >/dev/null 2>&1 && partprobe /dev/mmcblk0 >>\"$LOG\" 2>&1 || true\n"
    "            i=0\n"
    "            NOW_OK=0\n"
    "            while [ \"$i\" -lt 20 ]; do\n"
    "                NOW_OK=1\n"
    "                if [ \"$LAYOUT\" = \"standard\" ]; then\n"
    "                    [ \"$(blockdev --getsize64 \"$BOOT\" 2>/dev/null)\" = \"167772160\" ] && [ ! -e /dev/mmcblk0p8 ] || NOW_OK=0\n"
    "                fi\n"
    "                if [ \"$DATA\" = \"orig\" ]; then\n"
    "                    [ -b \"$DST\" ] && [ ! -e /dev/mmcblk0p16 ] && \\\n"
    "                    [ \"$(cat /sys/class/block/mmcblk0p17/start 2>/dev/null)\" = \"3366912\" ] && \\\n"
    "                    [ \"$(cat /sys/class/block/mmcblk0p17/size 2>/dev/null)\" = \"57712577\" ] || NOW_OK=0\n"
    "                fi\n"
    "                [ \"$NOW_OK\" = \"1\" ] && break\n"
    "                sleep 1; i=$((i+1))\n"
    "            done\n"
    "            [ \"$NOW_OK\" = \"1\" ] || { say \"Z93C_EMMC_INSTALL_FAIL merge-reread-failed\"; exit 1; }\n"
    "        else\n"
    "            say \"Z93C_EMMC_INSTALL_STEP merge_gpt_already\"\n"
    "            if [ ! -f \"$BKBOOT\" ]; then\n"
    "                say \"Z93C_EMMC_INSTALL_STEP backup_boot_a\"\n"
    "                dd if=\"$BOOT\" of=\"$BKBOOT\" bs=4M conv=fsync status=progress >>\"$LOG\" 2>&1 || { say \"Z93C_EMMC_INSTALL_FAIL boot-a-backup-failed\"; exit 1; }\n"
    "            fi\n"
    "        fi\n"
    "        R=$(precheck 2>/dev/null)\n"
    "        [ \"${R%% *}\" = \"OK\" ] || { say \"Z93C_EMMC_INSTALL_FAIL post-merge-${R:-unknown}\"; exit 1; }\n"
    "        say \"Z93C_AUTO_INSTALL: start root=$SRC\"\n"
    "        rm -f /etc/systemd/system/serial-getty@ttyFIQ0.service\n"
    "        rm -f /etc/systemd/system/multi-user.target.wants/z93c-serial-agent.service\n"
    "        rm -f /etc/systemd/system/z93c-serial-agent.service\n"
    "        rm -f \"$FLAG\"\n"
    "        sed -i '/[[:space:]]\\/boot[[:space:]]/d' /etc/fstab 2>/dev/null || true\n"
    "        mkdir -p /root/recovery\n"
    "        say \"Z93C_EMMC_INSTALL_STEP copy_rootfs\"\n"
    "        sync\n"
    "        # fsfreeze blocks journald/rootfs writers for the whole copy; the TF\n"
    "        # boot has hung_task_panic=1 (30 s), which would panic mid-install.\n"
    "        echo 0 > /proc/sys/kernel/hung_task_panic 2>/dev/null || true\n"
    "        echo 0 > /proc/sys/kernel/hung_task_timeout_secs 2>/dev/null || true\n"
    "        echo 0 > /proc/sys/kernel/softlockup_panic 2>/dev/null || true\n"
    "        echo 0 > /proc/sys/kernel/hardlockup_panic 2>/dev/null || true\n"
    "        fsfreeze -f / || { say \"Z93C_EMMC_INSTALL_FAIL fsfreeze-failed\"; exit 1; }\n"
    "        dd if=\"$SRC\" of=\"$DST\" bs=4M conv=fsync status=progress >>\"$LOG\" 2>&1\n"
    "        rc=$?\n"
    "        fsfreeze -u / >/dev/null 2>&1 || true\n"
    "        [ \"$rc\" -eq 0 ] || { say \"Z93C_EMMC_INSTALL_FAIL rootfs-copy-failed-rc=$rc\"; exit 1; }\n"
    "        sync\n"
    "        say \"Z93C_EMMC_INSTALL_STEP resize\"\n"
    "        rc=0\n"
    "        e2fsck -f -y \"$DST\" >>\"$LOG\" 2>&1 || rc=$?\n"
    "        [ \"$rc\" -le 1 ] || { say \"Z93C_EMMC_INSTALL_FAIL e2fsck-rc=$rc\"; exit 1; }\n"
    "        resize2fs \"$DST\" >>\"$LOG\" 2>&1 || { say \"Z93C_EMMC_INSTALL_FAIL resize2fs-failed\"; exit 1; }\n"
    "        rc=0\n"
    "        e2fsck -f -y \"$DST\" >>\"$LOG\" 2>&1 || rc=$?\n"
    "        [ \"$rc\" -le 1 ] || { say \"Z93C_EMMC_INSTALL_FAIL post-resize-e2fsck-rc=$rc\"; exit 1; }\n"
    "        say \"Z93C_EMMC_INSTALL_STEP write_boot_a\"\n"
    "        dd if=\"$BOOTIMG\" of=\"$BOOT\" bs=4M conv=fsync status=progress >>\"$LOG\" 2>&1 || { say \"Z93C_EMMC_INSTALL_FAIL boot-a-write-failed\"; exit 1; }\n"
    "        sync\n"
    "        WANT=$(sha256sum \"$BOOTIMG\" | awk '{print $1}')\n"
    "        ACTUAL=$(sha256sum \"$BOOT\" | awk '{print $1}')\n"
    "        [ \"$ACTUAL\" = \"$WANT\" ] || { say \"Z93C_EMMC_INSTALL_FAIL boot-a-checksum-mismatch\"; exit 1; }\n"
    "        say \"Z93C_EMMC_INSTALL_OK boot_a=$ACTUAL\"\n"
    "        sync\n"
    "        sleep 1\n"
    "        echo b > /proc/sysrq-trigger 2>/dev/null || /usr/sbin/reboot -f 2>/dev/null || /sbin/reboot -f 2>/dev/null || reboot\n"
    "        exit 0\n"
    "        ;;\n"
    "    esac\n"
    "done\n";

static const char *AGENT_UNIT =
    "[Unit]\n"
    "Description=Sunniwell Z93C USB/TF serial flash agent (card only)\n"
    "After=local-fs.target systemd-udevd.service\n"
    "Before=display-manager.service\n"
    "Conflicts=serial-getty@ttyFIQ0.service\n"
    "ConditionPathExists=/root/recovery/z93c_agent_active\n"
    "\n"
    "[Service]\n"
    "Type=simple\n"
    "ExecStart=/usr/local/bin/z93c-serial-agent.sh\n"
    "StandardInput=tty\n"
    "StandardOutput=tty\n"
    "StandardError=tty\n"
    "TTYPath=/dev/ttyFIQ0\n"
    "TTYReset=no\n"
    "TTYVHangup=no\n"
    "TTYVTDisallocate=no\n"
    "TimeoutStartSec=0\n";

/* In-place eMMC boot RSCE logo updater, run by the serial agent on the card.
 * It reads the existing p7 Android boot v2 RSCE resource, overwrites only
 * logo.bmp and logo_kernel.bmp in place (same 1280x720 24-bit size), and
 * verifies the bytes read back.  Kernel/ramdisk/DTB are untouched. */
static const char *LOGO_HELPER_PY =
    "#!/usr/bin/env python3\n"
    "import sys, struct, os\n"
    "def parse(dev):\n"
    "    with open(dev, 'rb', buffering=0) as f:\n"
    "        h = f.read(2048)\n"
    "        if len(h) < 40 or h[:8] != b'ANDROID!': raise ValueError('not-android-boot')\n"
    "        klen = struct.unpack_from('<I', h, 8)[0]\n"
    "        rlen = struct.unpack_from('<I', h, 16)[0]\n"
    "        slen = struct.unpack_from('<I', h, 24)[0]\n"
    "        page = struct.unpack_from('<I', h, 36)[0]\n"
    "        if page < 512 or slen == 0: raise ValueError('bad-header')\n"
    "        ks = (klen + page - 1) // page\n"
    "        rs = (rlen + page - 1) // page\n"
    "        off = page * (1 + ks + rs)\n"
    "        f.seek(off); rh = f.read(512)\n"
    "        if rh[:4] != b'RSCE': raise ValueError('no-rsce')\n"
    "        n = struct.unpack_from('<I', rh, 12)[0]\n"
    "        if n < 2 or n > 64: raise ValueError('bad-rsce-count')\n"
    "        ents = f.read(n * 512)\n"
    "        out = {}\n"
    "        for i in range(n):\n"
    "            e = ents[i*512:(i+1)*512]\n"
    "            if e[:4] != b'ENTR': continue\n"
    "            name = e[4:260].split(b'\\0', 1)[0]\n"
    "            eo, el = struct.unpack_from('<II', e, 0x104)\n"
    "            out[name] = (off + eo * 512, el)\n"
    "        return out\n"
    "def main():\n"
    "    if len(sys.argv) >= 3 and sys.argv[1] == 'info':\n"
    "        for k, v in sorted(parse(sys.argv[2]).items()):\n"
    "            print(k.decode('latin1'), v[0], v[1])\n"
    "        return 0\n"
    "    if len(sys.argv) >= 4 and sys.argv[1] == 'patch':\n"
    "        dev, logo_path = sys.argv[2], sys.argv[3]\n"
    "        data = open(logo_path, 'rb').read()\n"
    "        if len(data) != 2764854 or data[:2] != b'BM': raise ValueError('bad-logo-size')\n"
    "        ents = parse(dev)\n"
    "        pos = []\n"
    "        for nm in (b'logo.bmp', b'logo_kernel.bmp'):\n"
    "            if nm not in ents: raise ValueError('missing-' + nm.decode())\n"
    "            o, l = ents[nm]\n"
    "            if l != len(data): raise ValueError('logo-length-mismatch')\n"
    "            pos.append(o)\n"
    "        with open(dev, 'r+b', buffering=0) as f:\n"
    "            for o in pos:\n"
    "                f.seek(o); f.write(data); f.flush(); os.fsync(f.fileno())\n"
    "            for o in pos:\n"
    "                f.seek(o); got = f.read(len(data))\n"
    "                if got != data: raise ValueError('logo-checksum-mismatch')\n"
    "        print('OK bytes=%d entries=logo.bmp,logo_kernel.bmp' % len(data))\n"
    "        return 0\n"
    "    print('usage: z93c-logo-patch.py patch DEV LOGO.bmp | info DEV', file=sys.stderr)\n"
    "    return 2\n"
    "if __name__ == '__main__':\n"
    "    try:\n"
    "        sys.exit(main())\n"
    "    except Exception as e:\n"
    "        print('FAIL %s' % e, file=sys.stderr)\n"
    "        sys.exit(1)\n";

/* ------------------------------------------------------------------ */
/* Host helpers                                                       */
/* ------------------------------------------------------------------ */

static int mkdir_p(const char *path, mode_t mode)
{
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (len == 0) return -1;
    if (tmp[len-1] == '/') tmp[len-1] = 0;
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int write_file_mode(const char *path, const char *data, size_t len, mode_t mode)
{
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%.1100s.tmp.%d", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return -1;
    int rc = write_all_fd(fd, data, len);
    if (rc == 0) rc = fsync(fd);
    close(fd);
    if (rc != 0) { unlink(tmp); return -1; }
    if (chmod(tmp, mode) != 0) { unlink(tmp); return -1; }
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

static long long block_size_bytes(const char *dev)
{
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    unsigned long long sz = 0;
    int rc = ioctl(fd, BLKGETSIZE64, &sz);
    close(fd);
    if (rc != 0) return -1;
    return (long long)sz;
}

static char *trim_dup(const char *s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n-1])) n--;
    char *r = malloc(n + 1);
    if (!r) return NULL;
    memcpy(r, s, n); r[n] = 0;
    return r;
}

static void human_size(long long bytes, char *out, size_t outsz)
{
    if (bytes < 1024LL*1024*1024)
        snprintf(out, outsz, "%.0f MiB", bytes / (1024.0*1024.0));
    else
        snprintf(out, outsz, "%.1f GiB", bytes / (1024.0*1024.0*1024.0));
}

static int device_is_root_disk(const char *name)
{
    FILE *f = fopen("/proc/mounts", "re");
    if (!f) return 0;
    char line[1024];
    int isroot = 0;
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "/dev/%s", name);
    size_t plen = strlen(prefix);
    while (fgets(line, sizeof(line), f)) {
        char src[512], mp[512];
        if (sscanf(line, "%511s %511s", src, mp) != 2) continue;
        if (strcmp(mp, "/") == 0 &&
            strncmp(src, prefix, plen) == 0 &&
            (src[plen] == 0 || isdigit((unsigned char)src[plen]))) {
            isroot = 1;
        }
    }
    fclose(f);
    return isroot;
}

static int valid_usb_dev_path(const char *dev)
{
    if (strncmp(dev, "/dev/sd", 7) != 0) return 0;
    const char *p = dev + 7;
    if (!*p || *p == '/') return 0;
    if (!device_is_root_disk(p)) return 1;
    return 0;
}

static int scan_devices(AppState *st)
{
    DevInfo list[16];
    int n = 0;
    DIR *d = opendir("/sys/block");
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) && n < 16) {
        if (strncmp(de->d_name, "sd", 2) != 0) continue;
        if (strlen(de->d_name) >= sizeof(list[n].name)) continue;
        if (device_is_root_disk(de->d_name)) continue;
        char p[512], s[256];
        snprintf(p, sizeof(p), "/sys/block/%s/removable", de->d_name);
        int rem = 0;
        FILE *f = fopen(p, "re");
        if (f) { if (fgets(s, sizeof(s), f)) rem = atoi(s); fclose(f); }
        snprintf(p, sizeof(p), "/sys/block/%s/device", de->d_name);
        char rp[PATH_MAX];
        int usb = 0;
        if (realpath(p, rp) && strstr(rp, "/usb")) usb = 1;
        if (!rem && !usb) continue;
        memset(&list[n], 0, sizeof(list[n]));
        snprintf(list[n].name, sizeof(list[n].name), "%s", de->d_name);
        snprintf(list[n].dev, sizeof(list[n].dev), "/dev/%s", de->d_name);
        list[n].usb = usb;
        snprintf(p, sizeof(p), "/sys/block/%s/device/model", de->d_name);
        f = fopen(p, "re");
        if (f) {
            if (fgets(s, sizeof(s), f)) {
                char *m = trim_dup(s);
                if (m) { snprintf(list[n].model, sizeof(list[n].model), "%s", m); free(m); }
            }
            fclose(f);
        }
        if (!list[n].model[0]) snprintf(list[n].model, sizeof(list[n].model), "USB/TF card");
        snprintf(p, sizeof(p), "/sys/block/%s/size", de->d_name);
        long long sectors = 0;
        f = fopen(p, "re");
        if (f) { if (fgets(s, sizeof(s), f)) sectors = atoll(s); fclose(f); }
        human_size(sectors * 512LL, list[n].size, sizeof(list[n].size));
        n++;
    }
    closedir(d);
    state_lock(st);
    memcpy(st->devs, list, sizeof(list[0]) * n);
    st->ndev = n;
    if (st->seldev >= n) st->seldev = 0;
    st->dirty = 1;
    state_unlock(st);
    return n;
}

static void scan_serials(AppState *st)
{
    char list[8][64];
    int n = 0;
    glob_t g;
    memset(&g, 0, sizeof(g));
    if (glob("/dev/ttyUSB*", 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc && n < 8; i++)
            snprintf(list[n++], sizeof(list[0]), "%s", g.gl_pathv[i]);
    }
    globfree(&g);
    if (n == 0 && access("/dev/ttyACM0", F_OK) == 0) {
        snprintf(list[0], sizeof(list[0]), "/dev/ttyACM0"); n = 1;
    }
    state_lock(st);
    memcpy(st->serials, list, sizeof(list[0]) * n);
    st->nserial = n;
    if (st->serial_sel >= n) st->serial_sel = 0;
    if (n > 0) snprintf(st->serial, sizeof(st->serial), "%s", list[st->serial_sel]);
    st->dirty = 1;
    state_unlock(st);
}

typedef struct {
    char name[256];
    int isdir;
} PickerEnt;

static int picker_cmp(const void *a, const void *b)
{
    const PickerEnt *pa = a, *pb = b;
    if (pa->isdir != pb->isdir) return pb->isdir - pa->isdir;
    return strcasecmp(pa->name, pb->name);
}

static const char *picker_home_dir(void)
{
    /* When launched from a desktop icon via pkexec, euid is root but the
     * original desktop user is in PKEXEC_UID. */
    const char *pk = getenv("PKEXEC_UID");
    if (pk && *pk) {
        char *end = NULL;
        long uid = strtol(pk, &end, 10);
        if (end && *end == 0 && uid > 0) {
            struct passwd *pw = getpwuid((uid_t)uid);
            if (pw && pw->pw_dir && pw->pw_dir[0] && access(pw->pw_dir, R_OK | X_OK) == 0)
                return pw->pw_dir;
        }
    }
    const char *su = getenv("SUDO_USER");
    if (su && *su && strcmp(su, "root") != 0) {
        struct passwd *pw = getpwnam(su);
        if (pw && pw->pw_dir && pw->pw_dir[0] && access(pw->pw_dir, R_OK | X_OK) == 0)
            return pw->pw_dir;
    }
    const char *home = getenv("HOME");
    if (home && *home && access(home, R_OK | X_OK) == 0 && strcmp(home, "/root") != 0)
        return home;
    struct passwd *pw = getpwuid(getuid());
    if (pw && pw->pw_dir && pw->pw_dir[0]) return pw->pw_dir;
    if (home && *home) return home;
    return "/";
}

static const char *picker_quick_name(int i)
{
    static const char *names[] = {"主目录", "桌面", "下载", "文档", "根目录", "媒体"};
    if (i < 0 || i >= 6) return "";
    return names[i];
}

static int path_is_dir(const char *p)
{
    if (!p || !*p) return 0;
    struct stat sb;
    return stat(p, &sb) == 0 && S_ISDIR(sb.st_mode) && access(p, R_OK | X_OK) == 0;
}

static void expand_xdg_dir_value(const char *val, const char *home,
                                 char *out, size_t outsz)
{
    char v[PATH_MAX];
    snprintf(v, sizeof(v), "%s", val ? val : "");
    size_t n = strlen(v);
    while (n > 0 && isspace((unsigned char)v[n-1])) v[--n] = 0;
    char *p = v;
    while (*p && isspace((unsigned char)*p)) p++;
    size_t l = strlen(p);
    if (l >= 2 && ((p[0] == '"' && p[l-1] == '"') ||
                   (p[0] == '\'' && p[l-1] == '\''))) {
        p[l-1] = 0;
        p++;
    }
    if (strncmp(p, "$HOME", 5) == 0) {
        snprintf(out, outsz, "%.3000s%.1000s", home, p + 5);
    } else if (strncmp(p, "${HOME}", 7) == 0) {
        snprintf(out, outsz, "%.3000s%.1000s", home, p + 7);
    } else if (strncmp(p, "~/", 2) == 0) {
        snprintf(out, outsz, "%.3000s/%.1000s", home, p + 2);
    } else {
        snprintf(out, outsz, "%.4000s", p);
    }
}

/* Resolve XDG user directories from ~/.config/user-dirs.dirs (localized
 * names such as ~/桌面, ~/下载, ~/文档 on zh_CN Mint/Deepin), with English
 * fallback names.  Never assumes literal Desktop/Downloads/Documents. */
static int xdg_user_dir_lookup(const char *key, const char *home,
                               char *out, size_t outsz)
{
    const char *env = getenv(key);
    if (env && *env) {
        char exp[PATH_MAX];
        expand_xdg_dir_value(env, home, exp, sizeof(exp));
        if (path_is_dir(exp)) { snprintf(out, outsz, "%s", exp); return 1; }
    }
    char cfg[PATH_MAX];
    snprintf(cfg, sizeof(cfg), "%.4000s/.config/user-dirs.dirs", home);
    FILE *f = fopen(cfg, "re");
    if (f) {
        char line[PATH_MAX];
        size_t klen = strlen(key);
        while (fgets(line, sizeof(line), f)) {
            char *p = line;
            while (*p && isspace((unsigned char)*p)) p++;
            if (strncmp(p, key, klen) != 0) continue;
            char *q = p + klen;
            while (*q && isspace((unsigned char)*q)) q++;
            if (*q != '=') continue;
            q++;
            char exp[PATH_MAX];
            expand_xdg_dir_value(q, home, exp, sizeof(exp));
            if (path_is_dir(exp)) {
                snprintf(out, outsz, "%s", exp);
                fclose(f);
                return 1;
            }
        }
        fclose(f);
    }
    return 0;
}

static int picker_quick_path(int i, char *out, size_t outsz)
{
    const char *home = picker_home_dir();
    if (i == 0) {
        if (path_is_dir(home)) { snprintf(out, outsz, "%s", home); return 1; }
        return 0;
    }
    if (i == 1 || i == 2 || i == 3) {
        const char *key = i == 1 ? "XDG_DESKTOP_DIR" :
                          i == 2 ? "XDG_DOWNLOAD_DIR" : "XDG_DOCUMENTS_DIR";
        if (xdg_user_dir_lookup(key, home, out, outsz)) return 1;
        const char *cands[2];
        if (i == 1) { cands[0] = "Desktop"; cands[1] = "桌面"; }
        else if (i == 2) { cands[0] = "Downloads"; cands[1] = "下载"; }
        else { cands[0] = "Documents"; cands[1] = "文档"; }
        for (int k = 0; k < 2; k++) {
            char c[PATH_MAX];
            snprintf(c, sizeof(c), "%s/%s", home, cands[k]);
            if (path_is_dir(c)) { snprintf(out, outsz, "%s", c); return 1; }
        }
        out[0] = 0;
        return 0;
    }
    if (i == 4) {
        if (path_is_dir("/")) { snprintf(out, outsz, "/"); return 1; }
        return 0;
    }
    if (i == 5) {
        if (path_is_dir("/media")) { snprintf(out, outsz, "/media"); return 1; }
        if (path_is_dir("/mnt")) { snprintf(out, outsz, "/mnt"); return 1; }
        out[0] = 0;
        return 0;
    }
    out[0] = 0;
    return 0;
}

static int is_image_name(const char *name)
{
    size_t n = strlen(name);
    if (n < 5) return 0;
    const char *ext = name + n - 4;
    return strcasecmp(ext, ".img") == 0 || strcasecmp(ext, ".raw") == 0;
}

static int is_logo_name(const char *name)
{
    size_t n = strlen(name);
    if (n < 5) return 0;
    return strcasecmp(name + n - 4, ".bmp") == 0;
}

static void picker_load(AppState *st, const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) {
        wlogf(st, "无法打开目录 %s: %s", dir, strerror(errno));
        return;
    }
    PickerEnt *ents = calloc(256, sizeof(*ents));
    if (!ents) { closedir(d); return; }
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) && n < 256) {
        if (de->d_name[0] == '.') continue;  /* hide dotfiles/dirs by default */
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%.255s", dir, de->d_name);
        struct stat sb;
        if (stat(full, &sb) != 0) continue;
        int isdir = S_ISDIR(sb.st_mode);
        if (!isdir && !S_ISREG(sb.st_mode)) continue;
        snprintf(ents[n].name, sizeof(ents[n].name), "%s", de->d_name);
        ents[n].isdir = isdir;
        n++;
    }
    closedir(d);
    qsort(ents, (size_t)n, sizeof(*ents), picker_cmp);
    state_lock(st);
    snprintf(st->picker_dir, sizeof(st->picker_dir), "%s", dir);
    snprintf(st->picker_path_buf, sizeof(st->picker_path_buf), "%s", dir);
    st->picker_path_active = 0;
    st->picker_count = n;
    st->picker_scroll = 0;
    st->picker_sel = -1;
    for (int i = 0; i < n; i++) {
        snprintf(st->picker_items[i], sizeof(st->picker_items[i]), "%s", ents[i].name);
        st->picker_isdir[i] = ents[i].isdir;
    }
    st->picker = 1;
    st->image_active = 0;
    st->dirty = 1;
    state_unlock(st);
    free(ents);
}

static void picker_open(AppState *st, int kind)
{
    char start[PATH_MAX] = "";
    const char *home = picker_home_dir();
    /* Default to the invoking user's home directory (/home/<user>) even when
     * launched via sudo (SUDO_USER), never cwd or a hardcoded project path.
     * If a matching file is already selected, start in its directory. */
    state_lock(st);
    st->picker_kind = kind;
    const char *cur = (kind == PICKER_LOGO) ? st->logo : st->image;
    if (cur[0]) {
        char tmp[1024];
        snprintf(tmp, sizeof(tmp), "%s", cur);
        char *d = dirname(tmp);
        if (d && access(d, R_OK | X_OK) == 0) snprintf(start, sizeof(start), "%s", d);
    }
    state_unlock(st);
    if (!start[0]) snprintf(start, sizeof(start), "%s", home);
    picker_load(st, start);
}

static void picker_close(AppState *st)
{
    state_lock(st);
    st->picker = 0;
    st->dirty = 1;
    state_unlock(st);
}

static void picker_select_file(AppState *st, const char *full)
{
    int kind;
    state_lock(st);
    kind = st->picker_kind;
    state_unlock(st);
    if (kind == PICKER_LOGO) {
        char le[256] = "";
        unsigned char *lb = NULL;
        size_t llen = 0;
        if (load_custom_logo(full, &lb, &llen, le, sizeof(le)) != 0) {
            wlogf(st, "自定义开机 Logo 无效: %s（%s）", full, le);
            char body[2048];
            snprintf(body, sizeof(body),
                     "所选文件：%.500s\n%s\n\n"
                     "支持任意分辨率的未压缩 24 位/32 位 BMP（BI_RGB），工具会自动缩放为 1280×720。\n"
                     "本次没有修改任何 boot / eMMC。",
                     full, le);
            state_lock(st);
            st->result_dialog = 1;
            st->result_kind = 0;
            snprintf(st->result_title, sizeof(st->result_title), "开机 Logo 无效");
            snprintf(st->result_body, sizeof(st->result_body), "%s", body);
            st->dirty = 1;
            state_unlock(st);
            return;
        }
        free(lb);
        state_lock(st);
        snprintf(st->logo, sizeof(st->logo), "%.1000s", full);
        st->picker = 0;
        st->picker_path_active = 0;
        st->image_active = 0;
        st->dirty = 1;
        state_unlock(st);
        wlogf(st, "已选择自定义开机 Logo: %s（自动缩放为 1280×720 24位 BMP，写入 boot RSCE / 卡内 custom_logo.bmp）", full);
        return;
    }
    state_lock(st);
    snprintf(st->image, sizeof(st->image), "%.1000s", full);
    st->picker = 0;
    st->picker_path_active = 0;
    st->image_active = 0;
    st->dirty = 1;
    state_unlock(st);
    wlogf(st, "已选择镜像: %s", full);
}

static void picker_enter_path(AppState *st, const char *raw)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s", raw);
    size_t n = strlen(path);
    while (n > 0 && isspace((unsigned char)path[n-1])) path[--n] = 0;
    char *p = path;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) return;
    char expanded[PATH_MAX];
    if (p[0] == '~' && (p[1] == '/' || p[1] == 0)) {
        const char *home = getenv("HOME");
        if (!home) home = "/";
        snprintf(expanded, sizeof(expanded), "%s%s", home, p + 1);
    } else {
        snprintf(expanded, sizeof(expanded), "%s", p);
    }
    struct stat sb;
    if (stat(expanded, &sb) != 0) {
        wlogf(st, "路径不存在: %s", expanded);
        state_lock(st);
        st->picker_path_active = 1;
        snprintf(st->picker_path_buf, sizeof(st->picker_path_buf), "%s", expanded);
        st->dirty = 1;
        state_unlock(st);
        return;
    }
    char rp[PATH_MAX];
    if (!realpath(expanded, rp)) snprintf(rp, sizeof(rp), "%s", expanded);
    if (S_ISDIR(sb.st_mode)) {
        picker_load(st, rp);
    } else if (S_ISREG(sb.st_mode)) {
        picker_select_file(st, rp);
    } else {
        wlogf(st, "不是普通文件或目录: %s", rp);
    }
}

static void picker_wheel(AppState *st, int delta)
{
    state_lock(st);
    if (!st->picker) { state_unlock(st); return; }
    int count = st->picker_count;
    int scroll = st->picker_scroll + delta;
    if (scroll < 0) scroll = 0;
    int maxscroll = count - 1;
    if (scroll > maxscroll) scroll = maxscroll;
    if (scroll < 0) scroll = 0;
    st->picker_scroll = scroll;
    st->dirty = 1;
    state_unlock(st);
}

static int unmount_target(const char *dev, AppState *st, char *err, size_t errsz)
{
    FILE *f = fopen("/proc/mounts", "re");
    if (!f) { snprintf(err, errsz, "无法读取 /proc/mounts"); return -1; }
    char lines[64][1024];
    int nlines = 0;
    char line[1024];
    while (fgets(line, sizeof(line), f) && nlines < 64)
        snprintf(lines[nlines++], sizeof(lines[0]), "%s", line);
    fclose(f);
    size_t len = strlen(dev);
    for (int i = 0; i < nlines; i++) {
        char src[512], mp[512];
        if (sscanf(lines[i], "%511s %511s", src, mp) != 2) continue;
        if (strncmp(src, dev, len) == 0 &&
            (src[len] == 0 || isdigit((unsigned char)src[len]))) {
            wlogf(st, "卸载 %s (%s)", mp, src);
            if (umount2(mp, 0) != 0) {
                snprintf(err, errsz, "无法卸载 %.200s: %.200s", mp, strerror(errno));
                return -1;
            }
        }
    }
    return 0;
}

static int ensure_partition_node(const char *dev, int part, char *out, size_t outsz,
                                 char *err, size_t errsz)
{
    const char *base = strrchr(dev, '/');
    base = base ? base + 1 : dev;
    char sysp[512], devn[256];
    snprintf(devn, sizeof(devn), "%s%d", dev, part);
    snprintf(out, outsz, "%.200s", devn);
    snprintf(sysp, sizeof(sysp), "/sys/block/%.100s/%.100s%d/dev", base, base, part);
    for (int i = 0; i < 50; i++) {
        if (access(devn, F_OK) == 0) return 0;
        usleep(100 * 1000);
    }
    FILE *f = fopen(sysp, "re");
    if (!f) {
        snprintf(err, errsz, "分区 %.200s 未出现（%.200s 不可读）", devn, sysp);
        return -1;
    }
    unsigned maj = 0, min = 0;
    int ok = fscanf(f, "%u:%u", &maj, &min) == 2;
    fclose(f);
    if (!ok) { snprintf(err, errsz, "无法解析 %.200s", sysp); return -1; }
    if (mknod(devn, S_IFBLK | 0600, makedev(maj, min)) != 0 && errno != EEXIST) {
        snprintf(err, errsz, "无法创建 %.200s: %.200s", devn, strerror(errno));
        return -1;
    }
    return 0;
}

static int mount_card(const char *dev, char *tmpdir, char *bootdir, char *rootdir,
                      char *err, size_t errsz)
{
    char p1[256], p2[256];
    if (ensure_partition_node(dev, 1, p1, sizeof(p1), err, errsz) != 0) return -1;
    if (ensure_partition_node(dev, 2, p2, sizeof(p2), err, errsz) != 0) return -1;
    snprintf(tmpdir, 64, "/tmp/sunniwell-z93c-flasher-XXXXXX");
    if (!mkdtemp(tmpdir)) { snprintf(err, errsz, "mkdtemp 失败: %s", strerror(errno)); return -1; }
    snprintf(bootdir, 128, "%s/boot", tmpdir);
    snprintf(rootdir, 128, "%s/root", tmpdir);
    mkdir(bootdir, 0755);
    mkdir(rootdir, 0755);
    /* Do not pass "rw" in the filesystem option string: util-linux interprets
     * rw as a generic flag, but mount(2) passes it straight to the fs parser
     * and modern vfat/ext4 reject it with "Unrecognized mount option rw"
     * (EINVAL).  Read-write is the default without MS_RDONLY. */
    if (mount(p1, bootdir, "vfat", 0, NULL) != 0) {
        if (mount(p1, bootdir, "vfat", 0, "utf8=1") != 0) {
            snprintf(err, errsz, "挂载 bootfs %.200s 失败: %.200s", p1, strerror(errno));
            rmdir(bootdir); rmdir(rootdir); rmdir(tmpdir);
            return -1;
        }
    }
    if (mount(p2, rootdir, "ext4", 0, NULL) != 0) {
        snprintf(err, errsz, "挂载 rootfs %.200s 失败: %.200s", p2, strerror(errno));
        umount2(bootdir, MNT_DETACH);
        rmdir(bootdir); rmdir(rootdir); rmdir(tmpdir);
        return -1;
    }
    return 0;
}

static int verify_card_image(const char *bootfs, const char *rootfs,
                             char *err, size_t errsz)
{
    char p[1200];
    snprintf(p, sizeof(p), "%s/Image", bootfs);
    if (access(p, R_OK) != 0) { snprintf(err, errsz, "卡 bootfs 缺少 Image，可能还未写入 Armbian 镜像"); return -1; }
    snprintf(p, sizeof(p), "%s/dtb/rockchip/rk3568-z93c.dtb", bootfs);
    if (access(p, R_OK) != 0) { snprintf(err, errsz, "卡 bootfs 缺少 rk3568-z93c.dtb"); return -1; }
    snprintf(p, sizeof(p), "%s/etc/armbian-release", rootfs);
    if (access(p, R_OK) != 0) { snprintf(err, errsz, "卡 rootfs 缺少 /etc/armbian-release，可能不是有效 Armbian 镜像"); return -1; }
    unsigned char *buf = NULL; size_t len = 0;
    if (read_whole_file(p, &buf, &len, err, errsz) != 0) return -1;
    int ok = memmem(buf, len, "BOARD=z93c", 10) != NULL;
    free(buf);
    if (!ok) { snprintf(err, errsz, "卡内 Armbian 不是 z93c 板级镜像"); return -1; }
    return 0;
}

static int write_agent_files(const char *rootdir, char *err, size_t errsz)
{
    char p[1200];
    snprintf(p, sizeof(p), "%s/usr/local/bin", rootdir);
    if (mkdir_p(p, 0755) != 0) { snprintf(err, errsz, "mkdir %.200s: %.200s", p, strerror(errno)); return -1; }
    snprintf(p, sizeof(p), "%s/usr/local/bin/z93c-serial-agent.sh", rootdir);
    if (write_file_mode(p, AGENT_SCRIPT, strlen(AGENT_SCRIPT), 0755) != 0) {
        snprintf(err, errsz, "写入串口代理脚本失败: %.200s", strerror(errno)); return -1;
    }
    snprintf(p, sizeof(p), "%s/usr/local/bin/z93c-logo-patch.py", rootdir);
    if (write_file_mode(p, LOGO_HELPER_PY, strlen(LOGO_HELPER_PY), 0755) != 0) {
        snprintf(err, errsz, "写入 logo 修补脚本失败: %.200s", strerror(errno)); return -1;
    }
    const char *old_files[] = {
        "/root/recovery/auto_emmc_install",
        "/etc/systemd/system/sunniwell-auto-emmc-install.service",
        "/etc/systemd/system/multi-user.target.wants/sunniwell-auto-emmc-install.service",
        "/usr/local/bin/sunniwell-auto-emmc-install.sh",
        NULL
    };
    for (int i = 0; old_files[i]; i++) {
        char op[1200];
        snprintf(op, sizeof(op), "%s%s", rootdir, old_files[i]);
        unlink(op);
    }
    snprintf(p, sizeof(p), "%s/etc/systemd/system", rootdir);
    if (mkdir_p(p, 0755) != 0) { snprintf(err, errsz, "mkdir %.200s: %.200s", p, strerror(errno)); return -1; }
    snprintf(p, sizeof(p), "%s/etc/systemd/system/z93c-serial-agent.service", rootdir);
    if (write_file_mode(p, AGENT_UNIT, strlen(AGENT_UNIT), 0644) != 0) {
        snprintf(err, errsz, "写入串口代理 unit 失败: %.200s", strerror(errno)); return -1;
    }
    snprintf(p, sizeof(p), "%s/etc/systemd/system/multi-user.target.wants", rootdir);
    if (mkdir_p(p, 0755) != 0) { snprintf(err, errsz, "mkdir %.200s: %.200s", p, strerror(errno)); return -1; }
    snprintf(p, sizeof(p), "%s/etc/systemd/system/multi-user.target.wants/z93c-serial-agent.service", rootdir);
    unlink(p);
    if (symlink("/etc/systemd/system/z93c-serial-agent.service", p) != 0) {
        snprintf(err, errsz, "创建串口代理 symlink 失败: %.200s", strerror(errno)); return -1;
    }
    snprintf(p, sizeof(p), "%s/etc/systemd/system/serial-getty@ttyFIQ0.service", rootdir);
    unlink(p);
    if (symlink("/dev/null", p) != 0) {
        snprintf(err, errsz, "mask serial-getty@ttyFIQ0 失败: %.200s", strerror(errno)); return -1;
    }
    /* Also mask the template: systemd may instantiate a getty for the
     * console via serial-getty@ttyFIQ0.service generated from the template. */
    snprintf(p, sizeof(p), "%s/etc/systemd/system/serial-getty@.service", rootdir);
    unlink(p);
    if (symlink("/dev/null", p) != 0) {
        snprintf(err, errsz, "mask serial-getty@ 模板失败: %.200s", strerror(errno)); return -1;
    }
    /* Fix vendor 6.1 input_leds Oops on cards prepared with older images. */
    snprintf(p, sizeof(p), "%s/etc/modprobe.d", rootdir);
    mkdir_p(p, 0755);
    snprintf(p, sizeof(p), "%s/etc/modprobe.d/99-sunniwell-disable-input-leds.conf", rootdir);
    static const char *no_input_leds =
        "# Sunniwell Z93C: input_leds races with VT kbd LED triggers on vendor 6.1\n"
        "blacklist input_leds\n"
        "install input_leds /bin/true\n";
    if (write_file_mode(p, no_input_leds, strlen(no_input_leds), 0644) != 0) {
        snprintf(err, errsz, "写入 input_leds 禁用配置失败: %.200s", strerror(errno)); return -1;
    }
    /* If Armbian first-login setup has not completed yet, ensure the tty1
     * root autologin override exists so the setup wizard runs automatically
     * (armbian-firstlogin removes this override itself once finished or
     * aborted; an aborted wizard otherwise leaves a bare "login:" prompt). */
    char nl[1200];
    snprintf(nl, sizeof(nl), "%s/root/.not_logged_in_yet", rootdir);
    if (access(nl, F_OK) == 0) {
        snprintf(p, sizeof(p), "%s/etc/systemd/system/getty@.service.d", rootdir);
        mkdir_p(p, 0755);
        snprintf(p, sizeof(p), "%s/etc/systemd/system/getty@.service.d/override.conf", rootdir);
        static const char *autologin_root =
            "[Service]\n"
            "ExecStart=\n"
            "ExecStart=-/sbin/agetty --noissue --autologin root %I $TERM\n"
            "Type=idle\n";
        write_file_mode(p, autologin_root, strlen(autologin_root), 0644);
    }
    snprintf(p, sizeof(p), "%s/root/recovery", rootdir);
    if (mkdir_p(p, 0700) != 0) { snprintf(err, errsz, "mkdir %.200s: %.200s", p, strerror(errno)); return -1; }
    snprintf(p, sizeof(p), "%s/root/recovery/z93c_agent_active", rootdir);
    if (write_file_mode(p, "agent\n", 6, 0600) != 0) {
        snprintf(err, errsz, "写入 agent flag 失败: %.200s", strerror(errno)); return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Serial helpers                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    int fd;
    AppState *st;
    char raw[RAW_CAP + 1];
    size_t rawlen;
    char line[512];
    size_t linelen;
    int saw_agent_ready;
    int saw_agent_pong;
    int saw_agent_ack;
    int saw_getty_ttyFIQ0;
    long long getty_ms;
    int saw_check_ok;
    int saw_check_fail;
    int saw_kernel_panic;
    char check_info[300];
    char check_fail[200];
    int saw_ok;
    int saw_fail;
    char fail_msg[512];
    int saw_logo_ok;
    char logo_fail[256];
    char last_line[256];
    int step_flag;
    char step[64];
    int saw_emmc_cmdline;
    unsigned long rx_bytes;
} Serial;

static void serial_line(Serial *s, const char *line)
{
    if (!line[0]) return;
    snprintf(s->last_line, sizeof(s->last_line), "%.200s", line);
    wlogf(s->st, "TTL: %s", line);
    if (strstr(line, "Z93C_AGENT_READY")) s->saw_agent_ready = 1;
    if ((strstr(line, "Serial Getty on ttyFIQ0") && strstr(line, "Started")) ||
        strstr(line, "ttyFIQ0 login:")) {
        if (!s->saw_getty_ttyFIQ0) s->getty_ms = now_ms();
        s->saw_getty_ttyFIQ0 = 1;
    }
    if (strstr(line, "Z93C_AGENT_CHECK_OK")) {
        s->saw_check_ok = 1;
        snprintf(s->check_info, sizeof(s->check_info), "%.280s", line);
    }
    if (strstr(line, "Z93C_AGENT_CHECK_FAIL")) {
        s->saw_check_fail = 1;
        snprintf(s->check_fail, sizeof(s->check_fail), "%.180s", line);
    }
    if (strstr(line, "Kernel panic") || strstr(line, "hung_task: blocked tasks"))
        s->saw_kernel_panic = 1;
    if (strstr(line, "Z93C_AGENT_PONG")) s->saw_agent_pong = 1;
    if (strstr(line, "Z93C_AGENT_ACK")) s->saw_agent_ack = 1;
    if (strstr(line, "Z93C_EMMC_INSTALL_STEP ")) {
        const char *p = strstr(line, "Z93C_EMMC_INSTALL_STEP ") + 23;
        snprintf(s->step, sizeof(s->step), "%s", p);
        char *sp = s->step;
        while (*sp && !isspace((unsigned char)*sp)) sp++;
        *sp = 0;
        s->step_flag = 1;
    }
    if (strstr(line, "Z93C_EMMC_INSTALL_OK")) s->saw_ok = 1;
    if (strstr(line, "Z93C_EMMC_INSTALL_FAIL")) {
        s->saw_fail = 1;
        snprintf(s->fail_msg, sizeof(s->fail_msg), "%s", line);
    }
    if (strstr(line, "Z93C_LOGO_ONLY_OK")) s->saw_logo_ok = 1;
    if (strstr(line, "Z93C_LOGO_ONLY_FAIL")) {
        snprintf(s->logo_fail, sizeof(s->logo_fail), "%s", line);
    }
    if (strstr(line, "Kernel command line:") && strstr(line, "root=/dev/mmcblk0p17"))
        s->saw_emmc_cmdline = 1;
}

static void serial_poll(Serial *s, int timeout_ms)
{
    struct pollfd pfd;
    pfd.fd = s->fd;
    pfd.events = POLLIN;
    if (poll(&pfd, 1, timeout_ms) <= 0) return;
    char buf[4096];
    for (;;) {
        ssize_t n = read(s->fd, buf, sizeof(buf));
        if (n <= 0) break;
        s->rx_bytes += (unsigned long)n;
        for (ssize_t i = 0; i < n; i++) {
            unsigned char c = (unsigned char)buf[i];
            if (c == '\r' || c == '\n') {
                s->line[s->linelen] = 0;
                if (s->linelen > 0) serial_line(s, s->line);
                s->linelen = 0;
            } else if (c == '\b') {
                if (s->linelen) s->linelen--;
            } else if (c >= 32 && c < 127) {
                if (s->linelen + 1 < sizeof(s->line))
                    s->line[s->linelen++] = (char)c;
            }
        }
        if (s->rawlen + (size_t)n > RAW_CAP) {
            size_t drop = s->rawlen + (size_t)n - RAW_CAP;
            if (drop > s->rawlen) drop = s->rawlen;
            memmove(s->raw, s->raw + drop, s->rawlen - drop);
            s->rawlen -= drop;
        }
        memcpy(s->raw + s->rawlen, buf, (size_t)n);
        s->rawlen += (size_t)n;
        s->raw[s->rawlen] = 0;
    }
}

static int serial_contains(Serial *s, const char *pat)
{
    /* Binary-safe search: U-Boot emits NUL bytes during early boot (e.g.
     * between "reboot: Power down" and "DDR V1.16" on a cold boot).  Using
     * strstr() stopped at the first NUL and made the "=>" prompt undetectable,
     * leaving the Ctrl+C burst running forever and aborting autoboot. */
    size_t plen = strlen(pat);
    if (!plen) return 1;
    if (s->rawlen < plen) return 0;
    for (size_t i = 0; i + plen <= s->rawlen; i++) {
        if (memcmp(s->raw + i, pat, plen) == 0) return 1;
    }
    return 0;
}

static void serial_clear(Serial *s)
{
    s->rawlen = 0; s->raw[0] = 0; s->linelen = 0;
}

static void serial_tail(Serial *s, char *out, size_t outsz)
{
    if (!outsz) return;
    out[0] = 0;
    size_t n = s->rawlen;
    if (n >= outsz) n = outsz - 1;
    const char *p = s->raw + (s->rawlen - n);
    size_t j = 0;
    for (size_t i = 0; i < n && j + 1 < outsz; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c == '\r' || c == '\n' || c == '\t') out[j++] = ' ';
        else if (c >= 32 && c < 127) out[j++] = (char)c;
        else out[j++] = '.';
    }
    out[j] = 0;
}

static int serial_wait_prompt(Serial *s, AppState *st, int timeout_ms)
{
    long long deadline = now_ms() + timeout_ms;
    long long next_dirty = now_ms() + 5000;
    while (now_ms() < deadline) {
        serial_poll(s, 80);
        if (serial_contains(s, "=>")) return 0;
        if (now_ms() >= next_dirty) {
            state_lock(st); st->dirty = 1; state_unlock(st);
            next_dirty += 5000;
        }
    }
    return -1;
}

/* Wait until U-Boot output is quiet (no bytes for quiet_ms, bounded by max_ms).
 * Used after the Ctrl+C boot-interrupt burst: U-Boot buffers those 0x03 bytes
 * while booting and then prints dozens of "=> <INTERRUPT>" lines all at once;
 * commands sent during that storm get mangled/dropped. */
static void serial_drain(Serial *s, int quiet_ms, int max_ms)
{
    long long start = now_ms();
    long long last_activity = start;
    unsigned long last = s->rx_bytes;
    while (now_ms() - start < max_ms) {
        serial_poll(s, 50);
        long long t = now_ms();
        if (s->rx_bytes != last) {
            last = s->rx_bytes;
            last_activity = t;
        }
        if (t - last_activity >= quiet_ms) break;
    }
}

static int serial_write_all(int fd, const void *data, size_t len)
{
    const unsigned char *p = data;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) { usleep(10000); continue; }
            return -1;
        }
        p += n; len -= (size_t)n;
    }
    return 0;
}

static void serial_send_cmd(Serial *s, const char *cmd)
{
    serial_write_all(s->fd, cmd, strlen(cmd));
    serial_write_all(s->fd, "\r", 1);
}

static void serial_send_line(Serial *s, const char *line)
{
    serial_write_all(s->fd, line, strlen(line));
    serial_write_all(s->fd, "\n", 1);
}

static int serial_open(const char *path, AppState *st, Serial *s, char *err, size_t errsz)
{
    memset(s, 0, sizeof(*s));
    s->st = st;
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, errsz, "无法打开串口 %.200s: %.200s", path, strerror(errno));
        return -1;
    }
    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) {
        snprintf(err, errsz, "tcgetattr %.200s 失败: %.200s", path, strerror(errno));
        close(fd); return -1;
    }
    cfmakeraw(&tio);
    cfsetispeed(&tio, B1500000);
    cfsetospeed(&tio, B1500000);
    tio.c_cflag |= (CLOCAL | CREAD);
    tio.c_cflag &= ~(CSTOPB | PARENB | CRTSCTS);
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &tio) != 0) {
        snprintf(err, errsz, "tcsetattr %.200s 失败: %.200s", path, strerror(errno));
        close(fd); return -1;
    }
    int bits = TIOCM_DTR | TIOCM_RTS;
    (void)ioctl(fd, TIOCMBIS, &bits);
    tcflush(fd, TCIOFLUSH);
    s->fd = fd;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Worker operations                                                  */
/* ------------------------------------------------------------------ */

static int reread_partitions(const char *dev, char *err, size_t errsz)
{
    for (int attempt = 0; attempt < 8; attempt++) {
        int pfd = open(dev, O_RDWR | O_CLOEXEC);
        if (pfd < 0) {
            snprintf(err, errsz, "无法打开 %.200s 重读分区表: %.200s", dev, strerror(errno));
            return -1;
        }
        if (ioctl(pfd, BLKRRPART, 0) == 0) { close(pfd); return 0; }
        int e = errno;
        close(pfd);
        if (attempt == 7) {
            snprintf(err, errsz, "无法重读 %.200s 分区表: %.200s（确认无挂载/占用后重试）",
                     dev, strerror(e));
            return -1;
        }
        usleep(500 * 1000);
    }
    return 0;
}

static int write_image_to_device(AppState *st, const char *image, const char *dev,
                                 long long *out_size, char *err, size_t errsz)
{
    int in = open(image, O_RDONLY | O_CLOEXEC);
    if (in < 0) { snprintf(err, errsz, "无法打开镜像 %.200s: %.200s", image, strerror(errno)); return -1; }
    struct stat sb;
    if (fstat(in, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_size <= 0) {
        snprintf(err, errsz, "镜像不是有效普通文件");
        close(in); return -1;
    }
    long long image_size = (long long)sb.st_size;
    *out_size = image_size;
    long long dev_size = block_size_bytes(dev);
    if (dev_size < image_size) {
        snprintf(err, errsz, "目标 U 盘/TF 容量不足（设备 %.2f GiB < 镜像 %.2f GiB）",
                 dev_size / 1073741824.0, image_size / 1073741824.0);
        close(in);
        return -1;
    }
    int out = open(dev, O_WRONLY | O_CLOEXEC);
    if (out < 0) { snprintf(err, errsz, "无法打开目标 %.200s: %.200s", dev, strerror(errno)); close(in); return -1; }
    const size_t CHUNK = 4 * 1024 * 1024;
    unsigned char *buf = malloc(CHUNK);
    if (!buf) { snprintf(err, errsz, "内存不足"); close(in); close(out); return -1; }
    long long done = 0;
    int rc = 0;
    set_progress(st, 0);
    set_status(st, "正在写入镜像到 %.200s（卡上数据将被擦除）...", dev);
    while (done < image_size) {
        ssize_t n = read(in, buf, CHUNK);
        if (n < 0) {
            if (errno == EINTR) continue;
            snprintf(err, errsz, "读取镜像失败: %.200s", strerror(errno));
            rc = -1; break;
        }
        if (n == 0) break;
        if (write_all_fd(out, buf, (size_t)n) != 0) {
            snprintf(err, errsz, "写入 %.200s 失败: %.200s", dev, strerror(errno));
            rc = -1; break;
        }
        done += n;
        set_progress(st, (int)((done * 300) / (image_size > 0 ? image_size : 1)));
    }
    free(buf);
    if (rc == 0 && fsync(out) != 0) {
        snprintf(err, errsz, "fsync %.200s 失败: %.200s", dev, strerror(errno));
        rc = -1;
    }
    close(in);
    close(out);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Network TFTP boot support (Z93C original U-Boot has OHCI-only USB,   */
/* so the card rootfs is served over TFTP while Linux still mounts the  */
/* USB/TF card rootfs).                                                 */
/* ------------------------------------------------------------------ */

static int copy_file_to_path(const char *src, const char *dst, char *err, size_t errsz)
{
    struct stat sb;
    if (stat(src, &sb) != 0 || !S_ISREG(sb.st_mode)) {
        snprintf(err, errsz, "缺少文件 %.240s", src);
        return -1;
    }
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) { snprintf(err, errsz, "打开 %.240s 失败: %.120s", src, strerror(errno)); return -1; }
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) { snprintf(err, errsz, "创建 %.240s 失败: %.120s", dst, strerror(errno)); close(in); return -1; }
    unsigned char *buf = malloc(1024 * 1024);
    if (!buf) { snprintf(err, errsz, "内存不足"); close(in); close(out); return -1; }
    int rc = 0;
    for (;;) {
        ssize_t n = read(in, buf, 1024 * 1024);
        if (n < 0) { if (errno == EINTR) continue; snprintf(err, errsz, "读取 %.240s 失败: %.120s", src, strerror(errno)); rc = -1; break; }
        if (n == 0) break;
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0) { if (errno == EINTR) continue; snprintf(err, errsz, "写入 %.240s 失败: %.120s", dst, strerror(errno)); rc = -1; break; }
            off += w;
        }
        if (rc != 0) break;
    }
    if (rc == 0 && fsync(out) != 0) { snprintf(err, errsz, "fsync %.240s 失败: %.120s", dst, strerror(errno)); rc = -1; }
    free(buf);
    close(in);
    if (close(out) != 0 && rc == 0) { snprintf(err, errsz, "关闭 %.240s 失败: %.120s", dst, strerror(errno)); rc = -1; }
    if (rc != 0) unlink(dst);
    return rc;
}

static int cache_boot_files(const char *bootfs, char *err, size_t errsz)
{
    static const char *rel[] = {
        "Image",
        "uInitrd",
        "dtb/rockchip/rk3568-z93c.dtb"
    };
    if (mkdir_p(TFTP_ROOT_CACHE, 0755) != 0 ||
        mkdir_p(TFTP_ROOT_CACHE "/dtb", 0755) != 0 ||
        mkdir_p(TFTP_ROOT_CACHE "/dtb/rockchip", 0755) != 0) {
        snprintf(err, errsz, "创建 TFTP 缓存目录 %s 失败: %.120s", TFTP_ROOT_CACHE, strerror(errno));
        return -1;
    }
    for (size_t i = 0; i < sizeof(rel) / sizeof(rel[0]); i++) {
        char src[1400], dst[1200];
        snprintf(src, sizeof(src), "%s/%s", bootfs, rel[i]);
        snprintf(dst, sizeof(dst), "%s/%s", TFTP_ROOT_CACHE, rel[i]);
        struct stat sb;
        if (stat(src, &sb) != 0 || !S_ISREG(sb.st_mode)) {
            if (strcmp(rel[i], "uInitrd") == 0)
                snprintf(err, errsz, "bootfs 缺少 uInitrd（TFTP 引导需要）；请重新构建/写入固件镜像");
            else
                snprintf(err, errsz, "bootfs 缺少 %s（TFTP 引导需要）", rel[i]);
            return -1;
        }
        if (copy_file_to_path(src, dst, err, errsz) != 0) return -1;
    }
    return 0;
}

static int tftp_cache_check(char *err, size_t errsz)
{
    static const char *rel[] = {
        "Image",
        "uInitrd",
        "dtb/rockchip/rk3568-z93c.dtb"
    };
    for (size_t i = 0; i < sizeof(rel) / sizeof(rel[0]); i++) {
        char p[1200];
        snprintf(p, sizeof(p), "%s/%s", TFTP_ROOT_CACHE, rel[i]);
        struct stat sb;
        if (stat(p, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_size <= 0) {
            snprintf(err, errsz, "TFTP 启动文件缺失: %s", rel[i]);
            return -1;
        }
    }
    return 0;
}

static uint64_t rd_le64(const unsigned char *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static int gpt_first_partition_offset(const char *image, uint64_t *out)
{
    *out = Z93C_BOOTFS_OFFSET;
    int fd = open(image, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    unsigned char hdr[512];
    if (pread(fd, hdr, sizeof(hdr), 512) == (ssize_t)sizeof(hdr) &&
        memcmp(hdr, "EFI PART", 8) == 0) {
        uint64_t ent_lba = rd_le64(hdr + 72);
        uint32_t nent = rd_le32(hdr + 80);
        uint32_t esz = rd_le32(hdr + 84);
        if (nent >= 1 && esz >= 128 && esz <= 4096) {
            unsigned char *ent = malloc(esz);
            if (ent) {
                if (pread(fd, ent, esz, (off_t)(ent_lba * 512ULL)) == (ssize_t)esz) {
                    uint64_t first = rd_le64(ent + 32);
                    if (first > 0 && first < (1ULL << 31)) *out = first * 512ULL;
                }
                free(ent);
            }
        }
    }
    close(fd);
    return 0;
}

static int extract_boot_from_image(const char *image, char *err, size_t errsz)
{
    struct stat sb;
    if (!image || !image[0] || stat(image, &sb) != 0 || !S_ISREG(sb.st_mode)) {
        snprintf(err, errsz, "未选择有效固件镜像，且 TFTP 缓存不存在。请选择 .img 固件镜像，或先执行第 1/2 步准备卡");
        return -1;
    }
    uint64_t offset = Z93C_BOOTFS_OFFSET;
    gpt_first_partition_offset(image, &offset);
    int ctl = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
    if (ctl < 0) { snprintf(err, errsz, "打开 /dev/loop-control 失败: %.120s（请用 sudo 运行）", strerror(errno)); return -1; }
    int n = ioctl(ctl, LOOP_CTL_GET_FREE);
    close(ctl);
    if (n < 0) { snprintf(err, errsz, "获取空闲 loop 设备失败: %.120s", strerror(errno)); return -1; }
    char loopdev[64], mnt[64];
    snprintf(loopdev, sizeof(loopdev), "/dev/loop%d", n);
    snprintf(mnt, sizeof(mnt), "/tmp/sunniwell-z93c-img-XXXXXX");
    if (!mkdtemp(mnt)) { snprintf(err, errsz, "mkdtemp 失败: %.120s", strerror(errno)); return -1; }
    int imgfd = open(image, O_RDONLY | O_CLOEXEC);
    int loopfd = open(loopdev, O_RDWR | O_CLOEXEC);
    int rc = -1;
    if (imgfd < 0 || loopfd < 0) {
        snprintf(err, errsz, "打开镜像/loop 设备失败: %.120s", strerror(errno));
        goto out_open;
    }
    if (ioctl(loopfd, LOOP_SET_FD, imgfd) != 0) {
        snprintf(err, errsz, "LOOP_SET_FD %s 失败: %.120s", loopdev, strerror(errno));
        goto out_open;
    }
    struct loop_info64 li;
    memset(&li, 0, sizeof(li));
    li.lo_offset = offset;
    li.lo_flags = LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR;
    snprintf((char *)li.lo_file_name, sizeof(li.lo_file_name), "%.63s", image);
    if (ioctl(loopfd, LOOP_SET_STATUS64, &li) != 0) {
        snprintf(err, errsz, "LOOP_SET_STATUS64 失败: %.120s", strerror(errno));
        ioctl(loopfd, LOOP_CLR_FD, 0);
        goto out_open;
    }
    if (mount(loopdev, mnt, "vfat", MS_RDONLY, NULL) != 0) {
        snprintf(err, errsz, "挂载镜像 bootfs (%s offset 0x%llx) 失败: %.120s",
                 loopdev, (unsigned long long)offset, strerror(errno));
        ioctl(loopfd, LOOP_CLR_FD, 0);
        goto out_open;
    }
    if (cache_boot_files(mnt, err, errsz) == 0) rc = 0;
    umount2(mnt, MNT_DETACH);
    ioctl(loopfd, LOOP_CLR_FD, 0);
out_open:
    if (loopfd >= 0) close(loopfd);
    if (imgfd >= 0) close(imgfd);
    rmdir(mnt);
    return rc;
}

static int detect_host_net(char *ip, size_t ipsz, char *mask, size_t masksz,
                           char *ifname, size_t ifsz)
{
    char defif[IFNAMSIZ] = "";
    FILE *f = fopen("/proc/net/route", "re");
    if (f) {
        char line[512];
        if (fgets(line, sizeof(line), f)) { /* header */ }
        while (fgets(line, sizeof(line), f)) {
            char ifn[IFNAMSIZ]; unsigned long dest = 0, gw = 0; unsigned flags = 0;
            if (sscanf(line, "%15s %lx %lx %x", ifn, &dest, &gw, &flags) == 4 &&
                dest == 0 && (flags & 0x1)) {
                snprintf(defif, sizeof(defif), "%s", ifn);
                break;
            }
        }
        fclose(f);
    }
    char found_ip[INET_ADDRSTRLEN] = "", found_mask[INET_ADDRSTRLEN] = "", found_if[IFNAMSIZ] = "";
    char alt_ip[INET_ADDRSTRLEN] = "", alt_mask[INET_ADDRSTRLEN] = "", alt_if[IFNAMSIZ] = "";
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) == 0) {
        for (struct ifaddrs *i = ifa; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
            if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
            char a[INET_ADDRSTRLEN] = "", m[INET_ADDRSTRLEN] = "255.255.255.0";
            inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, a, sizeof(a));
            if (i->ifa_netmask) inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_netmask)->sin_addr, m, sizeof(m));
            if (strncmp(a, "169.254.", 8) == 0) continue;
            if (defif[0] && strcmp(i->ifa_name, defif) == 0) {
                snprintf(found_ip, sizeof(found_ip), "%s", a);
                snprintf(found_mask, sizeof(found_mask), "%s", m);
                snprintf(found_if, sizeof(found_if), "%s", i->ifa_name);
                break;
            }
            if (!alt_ip[0] && strncmp(i->ifa_name, "virbr", 5) != 0 && strncmp(i->ifa_name, "docker", 6) != 0) {
                snprintf(alt_ip, sizeof(alt_ip), "%s", a);
                snprintf(alt_mask, sizeof(alt_mask), "%s", m);
                snprintf(alt_if, sizeof(alt_if), "%s", i->ifa_name);
            }
        }
        freeifaddrs(ifa);
    }
    if (!found_ip[0] && alt_ip[0]) {
        snprintf(found_ip, sizeof(found_ip), "%s", alt_ip);
        snprintf(found_mask, sizeof(found_mask), "%s", alt_mask);
        snprintf(found_if, sizeof(found_if), "%s", alt_if);
    }
    const char *ov = getenv("Z93C_TFTP_SERVER_IP");
    if (ov && ov[0]) snprintf(found_ip, sizeof(found_ip), "%s", ov);
    if (!found_ip[0]) return -1;
    if (!found_mask[0]) snprintf(found_mask, sizeof(found_mask), "255.255.255.0");
    snprintf(ip, ipsz, "%s", found_ip);
    snprintf(mask, masksz, "%s", found_mask);
    snprintf(ifname, ifsz, "%s", found_if[0] ? found_if : "?");
    return 0;
}

static int derive_device_ip(const char *host_ip, char *out, size_t outsz)
{
    struct in_addr a;
    if (inet_pton(AF_INET, host_ip, &a) != 1) return -1;
    unsigned char b[4];
    memcpy(b, &a.s_addr, 4);
    unsigned char last = (b[3] == 200) ? 201 : 200;
    b[3] = last;
    char s[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, b, s, sizeof(s))) return -1;
    snprintf(out, outsz, "%s", s);
    return 0;
}

typedef struct {
    AppState *st;
    volatile int stop;
    volatile int state;      /* 0 starting, 1 bound, -1 bind error, 2 exited */
    char err[256];
    char root[PATH_MAX];
    int port;
    pthread_t tid;
    int started;
} TftpServer;

static void tftp_put16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)(v & 0xff);
}

static int tftp_send_wait_ack(int cs, const struct sockaddr_in *client, socklen_t clen,
                              const unsigned char *pkt, size_t pktlen, int expect,
                              TftpServer *t, int *err_code)
{
    unsigned char ack[2048];
    for (int attempt = 0; attempt < 8; attempt++) {
        if (t->stop) { if (err_code) *err_code = 1; return -1; }
        if (sendto(cs, pkt, pktlen, 0, (const struct sockaddr *)client, clen) < 0) {
            if (errno == EINTR) continue;
            if (err_code) *err_code = 2;
            return -1;
        }
        long long deadline = now_ms() + 1500;
        while (now_ms() < deadline) {
            if (t->stop) { if (err_code) *err_code = 1; return -1; }
            struct pollfd pfd = { .fd = cs, .events = POLLIN };
            int pr = poll(&pfd, 1, (int)(deadline - now_ms() > 100 ? 100 : (deadline - now_ms())));
            if (pr <= 0) continue;
            struct sockaddr_in from;
            socklen_t flen = sizeof(from);
            ssize_t n = recvfrom(cs, ack, sizeof(ack), 0, (struct sockaddr *)&from, &flen);
            if (n < 4) continue;
            if (from.sin_addr.s_addr != client->sin_addr.s_addr || from.sin_port != client->sin_port) continue;
            uint16_t op = (uint16_t)((ack[0] << 8) | ack[1]);
            if (op == 5) {
                if (err_code) *err_code = 3;
                return -1;
            }
            if (op == 4) {
                uint16_t blk = (uint16_t)((ack[2] << 8) | ack[3]);
                if (expect < 0 || blk == (uint16_t)expect) return 0;
            }
        }
    }
    if (err_code) *err_code = 4;
    return -1;
}

static int tftp_handle_rrq(TftpServer *t, const unsigned char *req, size_t len,
                           const struct sockaddr_in *client, socklen_t clen)
{
    if (len < 4) return -1;
    const char *base = (const char *)req + 2;
    const char *end = (const char *)req + len;
    const char *fn = base;
    const char *q = memchr(fn, 0, (size_t)(end - fn));
    if (!q) return -1;
    const char *mode = q + 1;
    q = memchr(mode, 0, (size_t)(end - mode));
    if (!q) return -1;
    const char *opts = q + 1;
    if (!strcasecmp(mode, "netascii")) {
        /* only octet is used by U-Boot; accept octet */
    }
    char filename[260];
    snprintf(filename, sizeof(filename), "%.255s", fn);
    int allowed = (strcmp(filename, "Image") == 0 ||
                   strcmp(filename, "uInitrd") == 0 ||
                   strcmp(filename, "dtb/rockchip/rk3568-z93c.dtb") == 0);
    int cs = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (cs < 0) return -1;
    struct sockaddr_in any;
    memset(&any, 0, sizeof(any));
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = htonl(INADDR_ANY);
    any.sin_port = 0;
    if (bind(cs, (struct sockaddr *)&any, sizeof(any)) != 0) { close(cs); return -1; }
    if (!allowed || strstr(filename, "..")) {
        unsigned char ep[64]; tftp_put16(ep, 5); tftp_put16(ep + 2, 1);
        memcpy(ep + 4, "File not found", 15);
        sendto(cs, ep, 4 + 15, 0, (const struct sockaddr *)client, clen);
        wlogf(t->st, "TFTP: 拒绝不存在/不允许的文件请求: %s", filename);
        close(cs);
        return -1;
    }
    char full[PATH_MAX];
    snprintf(full, sizeof(full), "%s/%s", t->root, filename);
    int fd = open(full, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        unsigned char ep[64]; tftp_put16(ep, 5); tftp_put16(ep + 2, 1);
        memcpy(ep + 4, "File not found", 15);
        sendto(cs, ep, 4 + 15, 0, (const struct sockaddr *)client, clen);
        wlogf(t->st, "TFTP: 打开 %s 失败: %s", full, strerror(errno));
        close(cs);
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { close(fd); close(cs); return -1; }
    int blksize = 512, req_blksize = 0, has_tsize = 0, has_timeout = 0, has_win = 0;
    char timeout_val[32] = "";
    const char *p = opts;
    while (p < end) {
        const char *k = p;
        const char *z = memchr(k, 0, (size_t)(end - k));
        if (!z) break;
        p = z + 1;
        const char *v = p;
        z = memchr(v, 0, (size_t)(end - v));
        if (!z) break;
        p = z + 1;
        char key[32];
        snprintf(key, sizeof(key), "%.31s", k);
        if (!strcasecmp(key, "blksize")) {
            req_blksize = atoi(v);
            if (req_blksize < 8) req_blksize = 8;
            if (req_blksize > TFTP_DEFAULT_BLKSIZE) req_blksize = TFTP_DEFAULT_BLKSIZE;
            blksize = req_blksize;
        } else if (!strcasecmp(key, "tsize")) {
            has_tsize = 1;
        } else if (!strcasecmp(key, "timeout")) {
            has_timeout = 1;
            snprintf(timeout_val, sizeof(timeout_val), "%.31s", v);
        } else if (!strcasecmp(key, "windowsize")) {
            has_win = 1;
        }
    }
    long long t0 = now_ms();
    wlogf(t->st, "TFTP: 开始发送 %s (%lld 字节, blksize %d, 客户端 %s:%u)",
          filename, (long long)st.st_size, blksize,
          inet_ntoa(client->sin_addr), (unsigned)ntohs(client->sin_port));
    int err_code = 0;
    if (req_blksize || has_tsize || has_timeout || has_win) {
        unsigned char oack[512];
        int n = 2;
        tftp_put16(oack, 6);
        if (req_blksize) {
            memcpy(oack + n, "blksize", 8); n += 8;
            n += snprintf((char *)oack + n, sizeof(oack) - (size_t)n, "%d", blksize) + 1;
        }
        if (has_tsize) {
            memcpy(oack + n, "tsize", 6); n += 6;
            n += snprintf((char *)oack + n, sizeof(oack) - (size_t)n, "%lld", (long long)st.st_size) + 1;
        }
        if (has_timeout) {
            memcpy(oack + n, "timeout", 8); n += 8;
            int tn = snprintf((char *)oack + n, sizeof(oack) - (size_t)n, "%.31s", timeout_val[0] ? timeout_val : "5") + 1;
            n += tn;
        }
        if (has_win) {
            memcpy(oack + n, "windowsize", 11); n += 11;
            n += snprintf((char *)oack + n, sizeof(oack) - (size_t)n, "1") + 1;
        }
        if (tftp_send_wait_ack(cs, client, clen, oack, (size_t)n, 0, t, &err_code) != 0) {
            wlogf(t->st, "TFTP: OACK 未被 ACK（%s, err=%d）", filename, err_code);
            close(fd); close(cs); return -1;
        }
    }
    unsigned char *buf = malloc((size_t)blksize);
    unsigned char *pkt = malloc((size_t)blksize + 4);
    if (!buf || !pkt) { free(buf); free(pkt); close(fd); close(cs); return -1; }
    uint16_t block = 1;
    long long total = 0;
    int rc = 0;
    for (;;) {
        ssize_t n = read(fd, buf, (size_t)blksize);
        if (n < 0) { if (errno == EINTR) continue; rc = -1; break; }
        tftp_put16(pkt, 3);
        tftp_put16(pkt + 2, block);
        if (n > 0) memcpy(pkt + 4, buf, (size_t)n);
        if (tftp_send_wait_ack(cs, client, clen, pkt, (size_t)n + 4, block, t, &err_code) != 0) {
            rc = -1;
            break;
        }
        total += n;
        if (n < blksize) break;
        block = (uint16_t)(block + 1);
    }
    long long dtms = now_ms() - t0;
    if (rc == 0)
        wlogf(t->st, "TFTP: 已发送 %s 完成（%lld 字节，%.1f 秒）",
              filename, total, dtms > 0 ? (double)dtms / 1000.0 : 0.0);
    else
        wlogf(t->st, "TFTP: 发送 %s 中断/失败（已发送 %lld 字节，err=%d）", filename, total, err_code);
    free(buf);
    free(pkt);
    close(fd);
    close(cs);
    return rc;
}

static void *tftp_server_thread(void *vp)
{
    TftpServer *t = vp;
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) {
        snprintf(t->err, sizeof(t->err), "socket 失败: %s", strerror(errno));
        t->state = -1;
        return NULL;
    }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)t->port);
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        snprintf(t->err, sizeof(t->err), "绑定 UDP %d 失败: %s（是否已有 TFTP 服务占用该端口？）",
                 t->port, strerror(errno));
        close(s);
        t->state = -1;
        return NULL;
    }
    t->state = 1;
    while (!t->stop) {
        struct pollfd pfd = { .fd = s, .events = POLLIN };
        int pr = poll(&pfd, 1, 200);
        if (pr <= 0) continue;
        unsigned char req[4096];
        struct sockaddr_in client;
        socklen_t clen = sizeof(client);
        ssize_t n = recvfrom(s, req, sizeof(req), 0, (struct sockaddr *)&client, &clen);
        if (n < 4) continue;
        uint16_t op = (uint16_t)((req[0] << 8) | req[1]);
        if (op != 1) continue;
        tftp_handle_rrq(t, req, (size_t)n, &client, clen);
    }
    close(s);
    t->state = 2;
    return NULL;
}

static int tftp_server_start(TftpServer *t, AppState *st, const char *root, int port,
                             char *err, size_t errsz)
{
    memset(t, 0, sizeof(*t));
    t->st = st;
    t->port = port;
    t->state = 0;
    snprintf(t->root, sizeof(t->root), "%s", root);
    if (pthread_create(&t->tid, NULL, tftp_server_thread, t) != 0) {
        snprintf(err, errsz, "创建 TFTP 线程失败");
        return -1;
    }
    t->started = 1;
    long long dl = now_ms() + 3000;
    while (t->state == 0 && now_ms() < dl) usleep(20 * 1000);
    if (t->state != 1) {
        if (t->state == 0) snprintf(err, errsz, "TFTP 服务启动超时");
        else snprintf(err, errsz, "%s", t->err[0] ? t->err : "TFTP 服务启动失败");
        t->stop = 1;
        pthread_join(t->tid, NULL);
        t->started = 0;
        return -1;
    }
    return 0;
}

static void tftp_server_stop(TftpServer *t)
{
    if (!t->started) return;
    t->stop = 1;
    pthread_join(t->tid, NULL);
    t->started = 0;
}

/* Inject the HDMI audio auto-route scripts into the mounted card rootfs.
 * Language/region is chosen manually at first login by armbian-firstlogin
 * (patched by fix_firstlogin_locale.py); do NOT force a locale here. */
static int apply_rootfs_assets(const char *root, AppState *st,
                               char *err, size_t errsz)
{
    char p[PATH_MAX];
    const struct { const char *rel; const char *data; size_t len; mode_t mode; } files[] = {
        { "usr/local/bin/z93c-audio-config.sh", Z93C_AUDIO_CONFIG_SH, sizeof(Z93C_AUDIO_CONFIG_SH) - 1, 0755 },
        { "usr/local/bin/z93c-audio-route.sh", Z93C_AUDIO_ROUTE_SH, sizeof(Z93C_AUDIO_ROUTE_SH) - 1, 0755 },
        { "etc/xdg/autostart/z93c-audio-route.desktop", Z93C_AUDIO_ROUTE_DESKTOP, sizeof(Z93C_AUDIO_ROUTE_DESKTOP) - 1, 0644 },
        { "usr/local/bin/z93c-hdmi-in.sh", Z93C_HDMI_IN_SH, sizeof(Z93C_HDMI_IN_SH) - 1, 0755 },
        { "usr/local/bin/z93c-hdmi-in-media.py", Z93C_HDMI_IN_MEDIA_PY, sizeof(Z93C_HDMI_IN_MEDIA_PY) - 1, 0755 },
        { "usr/local/bin/z93c-hdmi-in-route.py", Z93C_HDMI_IN_ROUTE_PY, sizeof(Z93C_HDMI_IN_ROUTE_PY) - 1, 0755 },
        { "etc/xdg/autostart/z93c-hdmi-in-route.desktop", Z93C_HDMI_IN_ROUTE_DESKTOP, sizeof(Z93C_HDMI_IN_ROUTE_DESKTOP) - 1, 0644 },
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        snprintf(p, sizeof(p), "%s/%s", root, files[i].rel);
        char *dup = strdup(p);
        if (!dup) { snprintf(err, errsz, "内存不足"); return -1; }
        char *dir = dirname(dup);
        if (mkdir_p(dir, 0755) != 0) {
            snprintf(err, errsz, "创建目录 %s 失败: %s", dir, strerror(errno));
            free(dup); return -1;
        }
        free(dup);
        if (write_file_mode(p, files[i].data, files[i].len, files[i].mode) != 0) {
            snprintf(err, errsz, "写入 %s 失败: %s", files[i].rel, strerror(errno));
            return -1;
        }
    }
    wlogf(st, "已更新卡内音频路由脚本与 HDMI 输入后台预览守护");
    return 0;
}

static int prepare_card_mounts(AppState *st, const char *dev, int inject,
                               const char *logo_override,
                               char *err, size_t errsz)
{
    char tmpdir[64] = "", bootdir[128] = "", rootdir[128] = "";
    if (mount_card(dev, tmpdir, bootdir, rootdir, err, errsz) != 0) return -1;
    int rc = 0;
    if (verify_card_image(bootdir, rootdir, err, errsz) != 0) { rc = -1; goto out; }
    if (cache_boot_files(bootdir, err, errsz) != 0) { rc = -1; goto out; }
    wlogf(st, "已缓存 TFTP 启动文件到 %s（供第 3 步网络引导）", TFTP_ROOT_CACHE);
    char bootimg[1200];
    snprintf(bootimg, sizeof(bootimg), "%s/root/recovery/boot_a_armbian.img", rootdir);
    char rrec[1200];
    snprintf(rrec, sizeof(rrec), "%s/root/recovery", rootdir);
    if (mkdir_p(rrec, 0700) != 0) {
        snprintf(err, errsz, "无法创建卡内 /root/recovery: %.200s", strerror(errno));
        rc = -1; goto out;
    }
    /* Save the normalized custom logo (1280x720 24-bit BMP) on the card so
     * the "仅更新开机 Logo" agent can patch it into the existing eMMC boot
     * RSCE without touching kernel/initrd/DTB or rewriting the rootfs. */
    char lgp[1200];
    snprintf(lgp, sizeof(lgp), "%s/root/recovery/custom_logo.bmp", rootdir);
    if (logo_override && logo_override[0]) {
        unsigned char *lb = NULL;
        size_t llen = 0;
        if (load_custom_logo(logo_override, &lb, &llen, err, errsz) != 0) {
            rc = -1; goto out;
        }
        if (write_file_mode(lgp, (const char *)lb, llen, 0600) != 0) {
            snprintf(err, errsz, "写入卡内 custom_logo.bmp 失败: %.200s", strerror(errno));
            free(lb);
            rc = -1; goto out;
        }
        free(lb);
        wlogf(st, "已保存自定义开机 Logo 到卡内 /root/recovery/custom_logo.bmp (%zu 字节)", llen);
    } else {
        unlink(lgp);
    }
    if (logo_override && logo_override[0])
        wlogf(st, "使用自定义开机 Logo：%s（嵌入 boot 镜像 RSCE）", logo_override);
    else
        wlogf(st, "使用原厂默认开机 Logo（中国移动云电脑，嵌入 boot 镜像 RSCE）");
    if (logo_override && logo_override[0])
        set_status(st, "正在构建 Z93C boot 镜像（含自定义开机 Logo）...");
    else
        set_status(st, "正在构建 Z93C boot 镜像（Android boot v2 + 原厂开机 Logo）...");
    if (build_boot_a(bootdir, logo_override, bootimg, err, errsz) != 0) { rc = -1; goto out; }
    if (logo_override && logo_override[0])
        wlogf(st, "已生成 Z93C boot 镜像（160 MiB，raw gzip initrd + DTB + RSCE 自定义 Logo: %s）", logo_override);
    else
        wlogf(st, "已生成 Z93C boot 镜像（160 MiB，Android boot v2，raw gzip initrd + DTB + RSCE 原厂 Logo）");
    if (inject) {
        if (write_agent_files(rootdir, err, errsz) != 0) { rc = -1; goto out; }
        wlogf(st, "已注入一次性串口代理（等“写入一体机 eMMC”按钮触发，不会自动刷 eMMC）");
    }
    if (apply_rootfs_assets(rootdir, st, err, errsz) != 0) { rc = -1; goto out; }
    sync();
out:
    if (umount2(rootdir, 0) != 0) {
        if (umount2(rootdir, MNT_DETACH) != 0) {
            if (rc == 0) snprintf(err, errsz, "卸载 rootfs 失败: %.200s", strerror(errno));
            rc = -1;
        }
    }
    if (umount2(bootdir, 0) != 0) {
        if (umount2(bootdir, MNT_DETACH) != 0) {
            if (rc == 0) snprintf(err, errsz, "卸载 bootfs 失败: %.200s", strerror(errno));
            rc = -1;
        }
    }
    rmdir(bootdir); rmdir(rootdir); rmdir(tmpdir);
    if (rc == 0) sync();
    return rc;
}

static int op_write_card(AppState *st, const char *image, const char *dev,
                         const char *logo)
{
    char err[512] = "";
    if (geteuid() != 0) { fail_worker(st, "写入 U 盘/TF 卡需要 root 权限（请用 sudo 启动）"); return -1; }
    if (!valid_usb_dev_path(dev)) { fail_worker(st, "拒绝：目标不是允许的 USB/TF 块设备 (%s)", dev); return -1; }
    if (block_size_bytes(dev) <= 0) { fail_worker(st, "目标块设备不可读: %s", dev); return -1; }
    if (unmount_target(dev, st, err, sizeof(err)) != 0) { fail_worker(st, "%s", err); return -1; }
    set_step(st, "写入 U 盘/TF 卡");
    long long image_size = 0;
    if (write_image_to_device(st, image, dev, &image_size, err, sizeof(err)) != 0) {
        fail_worker(st, "%s", err); return -1;
    }
    sync();
    set_progress(st, 320);
    set_status(st, "重读卡分区表...");
    if (reread_partitions(dev, err, sizeof(err)) != 0) { fail_worker(st, "%s", err); return -1; }
    usleep(500 * 1000);
    if (unmount_target(dev, st, err, sizeof(err)) != 0) { fail_worker(st, "%s", err); return -1; }
    set_step(st, "准备 U 盘/TF 卡");
    set_progress(st, 420);
    if (prepare_card_mounts(st, dev, 1, logo, err, sizeof(err)) != 0) { fail_worker(st, "%s", err); return -1; }
    wlogf(st, "写入并准备完成；现在可将卡插入一体机、接好网线，用“一键网络引导到 U 盘启动”");
    done_worker(st, "U 盘/TF 卡写入并准备完成（未写一体机 eMMC）");
    return 0;
}

static int op_prepare_card(AppState *st, const char *dev, const char *logo)
{
    char err[512] = "";
    if (geteuid() != 0) { fail_worker(st, "准备 U 盘/TF 卡需要 root 权限（请用 sudo 启动）"); return -1; }
    if (!valid_usb_dev_path(dev)) { fail_worker(st, "拒绝：目标不是允许的 USB/TF 块设备 (%s)", dev); return -1; }
    if (block_size_bytes(dev) <= 0) { fail_worker(st, "目标块设备不可读: %s", dev); return -1; }
    if (unmount_target(dev, st, err, sizeof(err)) != 0) { fail_worker(st, "%s", err); return -1; }
    set_step(st, "准备已刷好的 U 盘/TF 卡");
    set_progress(st, 200);
    if (prepare_card_mounts(st, dev, 1, logo, err, sizeof(err)) != 0) { fail_worker(st, "%s", err); return -1; }
    wlogf(st, "已写入 boot_a 与串口代理（未重写镜像、未写 eMMC）");
    done_worker(st, "已刷好的卡准备完成（注入串口代理，未写一体机 eMMC）");
    return 0;
}

static int ttl_boot_usb(AppState *st, const char *serial_path, const char *image)
{
    char err[512] = "";
    Serial ser;
    if (geteuid() != 0) {
        fail_worker(st, "网络 TFTP 引导需要 root 权限（绑定 UDP 69 端口），请用 sudo 启动本程序");
        return -1;
    }
    if (serial_open(serial_path, st, &ser, err, sizeof(err)) != 0) {
        fail_worker(st, "%s", err); return -1;
    }
    set_agent(st, 0, "未就绪");
    set_step(st, "TTL 网络 TFTP 引导");
    set_status(st, "请先将刷好的 U 盘/TF 卡插入一体机并接好 TTL 与网线；现在按一体机电源键，程序正在发送 Ctrl+C...");
    wlogf(st, "TTL: 等待 U-Boot 提示符 =>（按电源键开机；长按 12 秒可强制关机）");
    serial_clear(&ser);
    long long wait_start = now_ms();
    long long next_log = wait_start + 10000;
    long long next_ctrlc = wait_start;
    int got_prompt = 0;
    while (now_ms() - wait_start < 240000) {
        long long t = now_ms();
        if (t >= next_ctrlc) {
            unsigned char ctrlc = 0x03;
            serial_write_all(ser.fd, &ctrlc, 1);
            next_ctrlc += 100;
        }
        serial_poll(&ser, 30);
        if (serial_contains(&ser, "=>")) { got_prompt = 1; break; }
        if (now_ms() >= next_log) {
            wlogf(st, "TTL: 仍在等待 U-Boot（%lld 秒）... 请按电源键开机",
                  (now_ms() - wait_start) / 1000);
            next_log += 10000;
        }
    }
    if (!got_prompt) {
        close(ser.fd);
        fail_worker(st, "TTL 超时：未检测到 U-Boot => 提示符。检查 TTL 接线/端口和电源键操作");
        return -1;
    }
    char tail[240];
    wlogf(st, "TTL: 已进入 U-Boot => 提示符，等待 Ctrl+C 缓冲清空...");
    serial_drain(&ser, 500, 8000);
    serial_clear(&ser);
    serial_write_all(ser.fd, "\r", 1);
    if (serial_wait_prompt(&ser, st, 5000) != 0) {
        serial_tail(&ser, tail, sizeof(tail));
        close(ser.fd);
        fail_worker(st, "U-Boot 提示符同步失败（最后输出: %.160s）", tail);
        return -1;
    }
    serial_drain(&ser, 250, 3000);
    serial_clear(&ser);
    usleep(150 * 1000);
    wlogf(st, "TTL: U-Boot 提示符已就绪");
    set_progress(st, 150);

    /* Prepare the TFTP root.  Normally step 1/2 already cached the bootfs
     * files; otherwise extract them read-only from the selected image. */
    if (tftp_cache_check(err, sizeof(err)) != 0) {
        set_status(st, "TFTP 启动文件未缓存，正在从所选固件镜像提取 bootfs...");
        wlogf(st, "TFTP: %s；尝试从镜像提取 bootfs", err);
        if (extract_boot_from_image(image, err, sizeof(err)) != 0) {
            close(ser.fd);
            fail_worker(st, "%s", err);
            return -1;
        }
        if (tftp_cache_check(err, sizeof(err)) != 0) {
            close(ser.fd);
            fail_worker(st, "%s", err);
            return -1;
        }
        wlogf(st, "TFTP: 已从镜像提取启动文件到 %s", TFTP_ROOT_CACHE);
    }

    char host_ip[64] = "", netmask[64] = "", ifname[32] = "", dev_ip[64] = "";
    const char *ov_host = getenv("Z93C_TFTP_SERVER_IP");
    const char *ov_dev = getenv("Z93C_TFTP_DEVICE_IP");
    if (detect_host_net(host_ip, sizeof(host_ip), netmask, sizeof(netmask),
                        ifname, sizeof(ifname)) != 0) {
        if (ov_host && ov_host[0]) {
            snprintf(host_ip, sizeof(host_ip), "%s", ov_host);
            snprintf(netmask, sizeof(netmask), "255.255.255.0");
            snprintf(ifname, sizeof(ifname), "自定义");
        } else {
            close(ser.fd);
            fail_worker(st, "无法检测本机联网 IP：请确认电脑已接网线并与一体机在同一网段，或在 GUI“电脑IP/一体机IP”中填写自定义 IP");
            return -1;
        }
    }
    struct in_addr _va;
    if (ov_host && ov_host[0]) {
        if (inet_pton(AF_INET, ov_host, &_va) != 1) {
            close(ser.fd);
            fail_worker(st, "自定义电脑 IP 无效: %s", ov_host);
            return -1;
        }
        snprintf(host_ip, sizeof(host_ip), "%s", ov_host);
    }
    if (inet_pton(AF_INET, host_ip, &_va) != 1) {
        close(ser.fd);
        fail_worker(st, "本机 IP 无效: %s", host_ip);
        return -1;
    }
    if (ov_dev && ov_dev[0]) {
        if (inet_pton(AF_INET, ov_dev, &_va) != 1) {
            close(ser.fd);
            fail_worker(st, "自定义一体机 IP 无效: %s", ov_dev);
            return -1;
        }
        snprintf(dev_ip, sizeof(dev_ip), "%s", ov_dev);
    } else if (derive_device_ip(host_ip, dev_ip, sizeof(dev_ip)) != 0) {
        close(ser.fd);
        fail_worker(st, "本机 IP 无效: %s", host_ip);
        return -1;
    }
    wlogf(st, "TFTP: 网卡 %.16s，电脑 IP %s/%s，一体机 ipaddr %s",
          ifname, host_ip, netmask, dev_ip);

    TftpServer tftp;
    int tftp_started = 0;
    set_status(st, "启动 TFTP 服务（UDP 69）...");
    if (tftp_server_start(&tftp, st, TFTP_ROOT_CACHE, 69, err, sizeof(err)) != 0) {
        close(ser.fd);
        fail_worker(st, "TFTP 服务启动失败: %s", err);
        return -1;
    }
    tftp_started = 1;
    wlogf(st, "TFTP: 服务已监听 UDP 69，根目录 %s", TFTP_ROOT_CACHE);

    /* U-Boot network env */
    const char *env_cmds[5];
    char c_ip[96], c_srv[96], c_mask[96];
    snprintf(c_ip, sizeof(c_ip), "setenv ipaddr %s", dev_ip);
    snprintf(c_srv, sizeof(c_srv), "setenv serverip %s", host_ip);
    snprintf(c_mask, sizeof(c_mask), "setenv netmask %s", netmask);
    env_cmds[0] = c_ip;
    env_cmds[1] = c_srv;
    env_cmds[2] = c_mask;
    env_cmds[3] = "setenv tftpdstp";
    env_cmds[4] = "setenv netretry no";
    for (int i = 0; i < 5; i++) {
        set_status(st, "TTL: %.80s", env_cmds[i]);
        serial_clear(&ser);
        serial_send_cmd(&ser, env_cmds[i]);
        if (serial_wait_prompt(&ser, st, 5000) != 0) {
            serial_tail(&ser, tail, sizeof(tail));
            snprintf(err, sizeof(err), "U-Boot 设置网络失败: %.70s（最后输出: %.140s）", env_cmds[i], tail);
            goto fail_cleanup;
        }
        wlogf(st, "TTL: %.120s -> OK", env_cmds[i]);
        usleep(100 * 1000);
    }

    /* First ping primes the PHY: U-Boot probes/resets RTL8211F and starts
     * autonegotiation here, which WIPES any page 0xd08 delay bits we wrote
     * earlier.  It will fail (no PHY TX delay -> ARP gets no reply), but
     * that's expected: we only use it to finish U-Boot's PHY init. */
    char ping_cmd[96];
    snprintf(ping_cmd, sizeof(ping_cmd), "ping %s", host_ip);
    {
        serial_clear(&ser);
        serial_send_cmd(&ser, ping_cmd);
        int got_prompt = serial_wait_prompt(&ser, st, 30000);
        if (got_prompt != 0) {
            serial_write_all(ser.fd, "\x03", 1);
            serial_wait_prompt(&ser, st, 3000);
        }
        if (serial_contains(&ser, "is alive"))
            wlogf(st, "TTL: 首次 ping %s 通（U-Boot 网络正常）", host_ip);
        else
            wlogf(st, "TTL: 首次 ping %s 未通（正常：PHY 延迟尚未写入，继续）", host_ip);
    }

    /* Now U-Boot's PHY init/autoneg is done and it caches phydev->link, so
     * subsequent ping/tftp will NOT reset the PHY again.  Program RTL8211F
     * page 0xd08 PHY-side TX/RX 2ns delays now; they persist for TFTP.
     * (p7 DTB's gmac node max-speed=<100> makes U-Boot negotiate 100M, where
     * MAC delays tx_delay=0x4f/rx_delay=0x26 + these PHY delays are verified
     * working with the kernel.) */
    {
        const char *mii_cmds[] = {
            "mii device ethernet@fe010000",
            "mii write 0 0x1f 0x0d08",
            "mii write 0 0x11 0x0109",
            "mii write 0 0x15 0x0019",
            "mii read 0 0x11",
            "mii read 0 0x15",
            "mii write 0 0x1f 0x0000"
        };
        for (size_t i = 0; i < sizeof(mii_cmds) / sizeof(mii_cmds[0]); i++) {
            serial_clear(&ser);
            serial_send_cmd(&ser, mii_cmds[i]);
            if (serial_wait_prompt(&ser, st, 5000) != 0) {
                serial_tail(&ser, tail, sizeof(tail));
                snprintf(err, sizeof(err), "U-Boot 配置 RTL8211F PHY 延迟失败: %.70s（最后输出: %.140s）",
                         mii_cmds[i], tail);
                goto fail_cleanup;
            }
            wlogf(st, "TTL: PHY %.120s -> OK", mii_cmds[i]);
            usleep(60 * 1000);
        }
    }

    /* Ping again: now TX should work. */
    {
        serial_clear(&ser);
        serial_send_cmd(&ser, ping_cmd);
        int got_prompt2 = serial_wait_prompt(&ser, st, 30000);
        if (got_prompt2 == 0 && serial_contains(&ser, "is alive")) {
            wlogf(st, "TTL: 写入 PHY 延迟后 ping %s 成功（U-Boot 发送正常）", host_ip);
        } else {
            wlogf(st, "TTL: 警告：写入 PHY 延迟后 ping %s 仍未通", host_ip);
            if (got_prompt2 != 0) {
                serial_write_all(ser.fd, "\x03", 1);
                serial_wait_prompt(&ser, st, 3000);
            }
        }
        usleep(100 * 1000);
    }

    /* Load kernel, initrd and DTB over TFTP. */
    const char *loads[][2] = {
        { "0x0c000000", "dtb/rockchip/rk3568-z93c.dtb" },
        { "0xa200000",  "uInitrd" },
        { "0x280000",   "Image" }
    };
    for (int i = 0; i < 3; i++) {
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "tftp %s %s", loads[i][0], loads[i][1]);
        set_status(st, "TTL: %.120s", cmd);
        wlogf(st, "TTL: 发送 %.150s", cmd);
        serial_clear(&ser);
        serial_send_cmd(&ser, cmd);
        int good = 0;
        long long load_start = now_ms();
        long long next_load_log = load_start + 10000;
        while (now_ms() - load_start < 180000) {
            serial_poll(&ser, 80);
            if (serial_contains(&ser, "Bytes transferred")) { good = 1; break; }
            if (serial_contains(&ser, "TFTP error") ||
                serial_contains(&ser, "File not found") ||
                serial_contains(&ser, "Not retrying") ||
                serial_contains(&ser, "Retry count exceeded") ||
                serial_contains(&ser, "Starting again") ||
                serial_contains(&ser, "Unknown command") ||
                serial_contains(&ser, "Usage:") ||
                serial_contains(&ser, "** Unable") ||
                serial_contains(&ser, "** Bad")) {
                serial_tail(&ser, tail, sizeof(tail));
                snprintf(err, sizeof(err), "U-Boot tftp 失败: %.100s（最后输出: %.160s）", cmd, tail);
                goto fail_cleanup;
            }
            if (serial_contains(&ser, "=>")) {
                serial_tail(&ser, tail, sizeof(tail));
                snprintf(err, sizeof(err), "U-Boot tftp 失败（已返回提示符，无 Bytes transferred）: %.100s（最后输出: %.160s）", cmd, tail);
                goto fail_cleanup;
            }
            if (now_ms() >= next_load_log) {
                wlogf(st, "TTL: 等待 %.120s 完成（%lld 秒）...", cmd,
                      (now_ms() - load_start) / 1000);
                next_load_log += 10000;
            }
        }
        if (!good) {
            serial_tail(&ser, tail, sizeof(tail));
            snprintf(err, sizeof(err), "U-Boot tftp 超时(180 秒): %.100s（最后输出: %.160s）", cmd, tail);
            goto fail_cleanup;
        }
        if (serial_wait_prompt(&ser, st, 10000) != 0) {
            serial_tail(&ser, tail, sizeof(tail));
            snprintf(err, sizeof(err), "U-Boot tftp 完成但未返回提示符: %.100s（最后输出: %.160s）", cmd, tail);
            goto fail_cleanup;
        }
        wlogf(st, "TTL: %.150s -> OK", cmd);
        usleep(120 * 1000);
    }

    set_status(st, "TTL: 启动 TFTP 加载的 U 盘系统...");
    serial_clear(&ser);
    serial_send_cmd(&ser,
        "setenv bootargs \"root=/dev/sda2 rootwait rootfstype=ext4 "
        "console=ttyFIQ0,1500000 earlycon=uart8250,mmio32,0xfe660000 consoleblank=0 loglevel=7 cma=256M "
        "panic=20 softlockup_panic=1 softlockup_all_cpu_backtrace=1 "
        "hardlockup_all_cpu_backtrace=1 hung_task_panic=1 "
        "rcupdate.rcu_cpu_stall_timeout=30 sysrq_always_enabled\"");
    if (serial_wait_prompt(&ser, st, 5000) != 0) {
        serial_tail(&ser, tail, sizeof(tail));
        snprintf(err, sizeof(err), "U-Boot setenv bootargs 后未返回 =>（最后输出: %.160s）", tail);
        goto fail_cleanup;
    }
    usleep(100 * 1000);
    serial_clear(&ser);
    /* Drop flags collected before the kernel handoff: the previous boot's
     * "Stopping Serial Getty on ttyFIQ0" or an old agent banner must not
     * decide the result of THIS boot. */
    ser.saw_agent_ready = 0;
    ser.saw_agent_pong = 0;
    ser.saw_agent_ack = 0;
    ser.saw_getty_ttyFIQ0 = 0;
    ser.getty_ms = 0;
    ser.saw_kernel_panic = 0;
    serial_send_cmd(&ser, "booti 0x280000 0xa200000 0x0c000000");
    set_progress(st, 400);
    wlogf(st, "TTL: booti 已发送（TFTP 加载 Image/uInitrd/DTB），等待 U 盘系统启动和串口代理就绪...");
    tftp_server_stop(&tftp);
    tftp_started = 0;
    wlogf(st, "TFTP: 传输完成，服务已停止");
    set_status(st, "等待 U 盘系统启动（首次启动可能需要几十秒）...");

    int ready = 0;
    long long boot_start = now_ms();
    long long next_boot_log = boot_start + 10000;
    while (now_ms() - boot_start < 180000) {
        serial_poll(&ser, 200);
        if (ser.saw_agent_ready) { ready = 1; break; }
        if (serial_contains(&ser, "Kernel panic")) {
            serial_poll(&ser, 400);
            serial_tail(&ser, tail, sizeof(tail));
            close(ser.fd);
            fail_worker(st, "TFTP 内核启动失败（Kernel panic）: %.220s\n完整日志见 /tmp/sunniwell-z93c-flasher.log", tail);
            return -1;
        }
        if (serial_contains(&ser, "healthd: battery") || serial_contains(&ser, "console:/ #")) {
            serial_tail(&ser, tail, sizeof(tail));
            close(ser.fd);
            fail_worker(st, "TFTP 引导后串口出现原厂 Android 启动日志，Linux 没有保持运行（可能内核 panic 后自动重启回 Android）。最后输出: %.200s\n完整日志见 /tmp/sunniwell-z93c-flasher.log", tail);
            return -1;
        }
        if (ser.saw_getty_ttyFIQ0 && !ser.saw_agent_ready &&
            now_ms() - ser.getty_ms > 3000) {
            close(ser.fd);
            fail_worker(st, "U盘系统已经启动，但串口代理没有运行：ttyFIQ0 被 Serial Getty 占用。说明这张卡没有经过本程序准备（或用了旧版本准备）。请关机，在电脑上先点第 2 步“仅准备已刷好的卡（不重写）”（会注入串口代理并屏蔽 ttyFIQ0 登录），再重新引导。");
            return -1;
        }
        if (now_ms() >= next_boot_log) {
            wlogf(st, "等待 U 盘系统/串口代理就绪（%lld 秒）...",
                  (now_ms() - boot_start) / 1000);
            next_boot_log += 10000;
        }
    }
    if (!ready) {
        close(ser.fd);
        set_agent(st, 0, "未检测到串口代理");
        fail_worker(st, "TFTP 引导已发送，但 180 秒内未检测到串口代理。请查看屏幕确认系统已启动；若已启动可再点“写入一体机 eMMC”尝试");
        return -1;
    }
    close(ser.fd);
    set_agent(st, 1, "就绪（TFTP 引导的 U 盘系统已启动）");
    wlogf(st, "TTL: 检测到 Z93C_AGENT_READY，TFTP 引导的 U 盘系统已启动，串口代理就绪");
    done_worker(st, "已通过 TFTP 引导到 U 盘系统，串口代理就绪。请先验证系统；准备好后再点“写入一体机 eMMC”");
    return 0;

fail_cleanup:
    if (tftp_started) tftp_server_stop(&tftp);
    close(ser.fd);
    fail_worker(st, "%s", err[0] ? err : "TFTP 引导失败");
    return -1;
}

static const char *emmc_fail_hint(const char *msg)
{
    if (!msg) return "检查 /tmp/sunniwell-z93c-flasher.log";
    if (strstr(msg, "precheck-root-on-emmc") || strstr(msg, "root-on-emmc"))
        return "一体机当前系统运行在 eMMC 上，不是从 U 盘/TF 启动；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "merge-layout-mismatch"))
        return "eMMC 的 p7/p8 布局与本工具预期不一致（不是原厂 p7 40MiB + p8 120MiB，也不是已合并的 p7 160MiB）；没有修改 GPT，也没有写 rootfs/boot。请核对 GPT，必要时用原 GPT 备份恢复后再试。";
    if (strstr(msg, "merge-partition-mounted") || strstr(msg, "mmcblk0p7-mounted") || strstr(msg, "mmcblk0p8-mounted"))
        return "eMMC 的 p7/p8 正在被挂载，无法安全合并；已拒绝写入，未修改 GPT/rootfs。请先卸载后再试。";
    if (strstr(msg, "missing-tool-sgdisk"))
        return "卡内系统缺少 sgdisk 工具，无法合并 GPT；未修改 GPT/rootfs/boot。请重新准备一张带 gdisk 的卡再试。";
    if (strstr(msg, "merge-backup-failed"))
        return "备份 eMMC 原 GPT 失败；未修改 GPT/rootfs/boot。请检查卡内 /root/recovery 写权限和剩余空间后重试。";
    if (strstr(msg, "old-boot-backup-failed") || strstr(msg, "old-recovery-backup-failed"))
        return "备份原 p7/p8 分区失败；尚未修改 GPT 或写入 rootfs/boot。请检查卡内剩余空间后重试。";
    if (strstr(msg, "merge-sgdisk-failed"))
        return "写入合并 GPT 失败；原 GPT 备份在卡内 /root/recovery/emmc_gpt_before_merge.bin，未写 rootfs/boot。请在卡系统里执行 sgdisk --load-backup=/root/recovery/emmc_gpt_before_merge.bin /dev/mmcblk0 恢复原分区表后重试。";
    if (strstr(msg, "merge-reread-failed"))
        return "GPT 已合并，但内核尚未刷新新的 p7 大小（160MiB）或 p8 仍存在；未写 rootfs/boot。请断电重启进入 TF 卡系统后，改点“写入一体机 eMMC”继续（代理会自动跳过 GPT 合并）。";
    if (strstr(msg, "post-merge-"))
        return "GPT 已合并，但合并后的预检未通过；未写 rootfs/boot。请断电重启进入 TF 卡系统，改点“写入一体机 eMMC”继续排查/写入。";
    if (strstr(msg, "precheck-root-not-usb") || strstr(msg, "root-not-usb"))
        return "当前根文件系统不是 USB/TF 设备；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "data-layout-mismatch"))
        return "eMMC 分区布局既不是原厂 p16(super 3G)+p17(userdata 24.5G)，也不是已合并的 p17 27.5G；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "mmcblk0p16-mounted"))
        return "eMMC p16 super 正在被挂载；已拒绝写入，eMMC 未被修改。请先卸载后再试。";
    if (strstr(msg, "unexpected-p17") || strstr(msg, "unexpected-p7") || strstr(msg, "missing-/dev/mmcblk"))
        return "eMMC 分区不存在或编号不符（需要 p7 boot / p17 userdata）；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "mounted"))
        return "目标 eMMC 分区正在被挂载；已拒绝写入。请先卸载后再试。";
    if (strstr(msg, "bad-bootimg") || strstr(msg, "missing-bootimg"))
        return "卡内 boot 镜像缺失或大小不是 160MiB；已拒绝写入。请重新执行第2步准备卡。";
    if (strstr(msg, "p17-smaller-than-rootfs"))
        return "eMMC 的 p17 分区小于 U 盘 rootfs；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "not-enough-free-space-for-backup"))
        return "U 盘/TF 根分区剩余空间不足 400MB，无法备份原 GPT/p7/p8；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "no-agent-flag"))
        return "卡内一次性代理标记不存在；已拒绝写入。请重新执行第2步准备卡。";
    if (strstr(msg, "blockdev-failed") || strstr(msg, "missing-tool-"))
        return "卡内系统缺少工具或无法读取块设备大小；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "fsfreeze-failed"))
        return "冻结 U 盘根文件系统失败；未复制 rootfs，eMMC 未被修改。";
    if (strstr(msg, "rootfs-copy-failed"))
        return "复制 rootfs 到 eMMC p17 失败；boot 尚未写入（原厂启动分区未被改）。请勿断电，先看日志。";
    if (strstr(msg, "e2fsck") || strstr(msg, "resize2fs"))
        return "eMMC p17 文件系统检查/扩容失败；boot 尚未写入（原厂启动分区未被改）。请勿断电，先看日志。";
    if (strstr(msg, "boot-a-write-failed") || strstr(msg, "boot-a-checksum-mismatch"))
        return "写入或校验 eMMC p7 boot 失败；rootfs 已复制到 p17，但 boot 可能未更新。请勿断电，把日志发给维护者。";
    if (strstr(msg, "boot-a-backup-failed"))
        return "备份原 p7 boot 失败；尚未写入任何 eMMC 数据。";
    return "检查 /tmp/sunniwell-z93c-flasher.log 获取代理详细日志。";
}

static int emmc_flash(AppState *st, const char *serial_path)
{
    char err[512] = "";
    Serial ser;
    if (serial_open(serial_path, st, &ser, err, sizeof(err)) != 0) {
        fail_worker(st, "%s", err); return -1;
    }
    set_step(st, "写入一体机 eMMC");
    set_status(st, "正在通过 TTL 检查 U 盘串口代理...");
    set_progress(st, 50);
    serial_clear(&ser);
    serial_send_line(&ser, "Z93C_AGENT_PING");
    int got_pong = 0;
    long long ping_start = now_ms();
    while (now_ms() - ping_start < 8000) {
        serial_poll(&ser, 100);
        if (ser.saw_agent_pong) { got_pong = 1; break; }
    }
    if (!got_pong) {
        close(ser.fd);
        fail_worker(st, "未检测到 U 盘串口代理：请先点“一键网络引导到 U 盘启动”，等待系统启动后再试（不接受未准备的卡）");
        return -1;
    }
    wlogf(st, "TTL 串口握手成功（内部标记 PONG；非网络 ping，不需要联网）");
    set_progress(st, 80);
    set_status(st, "预检中：检查卡内 boot_a、eMMC 分区/挂载/容量/剩余空间...");
    serial_clear(&ser);
    serial_send_line(&ser, "Z93C_AGENT_CHECK");
    int check_ok = 0, check_fail = 0;
    long long check_start = now_ms();
    while (now_ms() - check_start < 3000) {
        serial_poll(&ser, 100);
        if (ser.saw_check_ok) { check_ok = 1; break; }
        if (ser.saw_check_fail) { check_fail = 1; break; }
    }
    if (check_fail) {
        close(ser.fd);
        fail_worker(st, "预检未通过，未向 eMMC 写入任何数据：%s\n%s",
                    ser.check_fail, emmc_fail_hint(ser.check_fail));
        return -1;
    }
    if (!check_ok) {
        close(ser.fd);
        fail_worker(st, "预检未通过：卡内串口代理不响应预检指令（旧版本），未向 eMMC 写入任何数据。\n请关机，把卡插回电脑，重新点第 2 步“仅准备已刷好的卡（不重写）”升级代理，再重新引导。");
        return -1;
    }
    wlogf(st, "TTL: 预检通过: %.240s", ser.check_info);
    int is_merge_btn = 0;
    state_lock(st);
    is_merge_btn = (st->op == OP_EMMC_MERGE);
    state_unlock(st);
    set_agent(st, 1, "预检通过（写入时如 p7+p8 或 p16+p17 未合并会自动合并：p7 160MiB、p17 27.5G）");
    set_progress(st, 100);
    set_status(st, "预检通过（卡/分区/空间正常），发送写入 eMMC 指令（若 p7+p8 或 p16+p17 未合并，先备份 GPT 并自动合并，再写 rootfs 到 p17 + boot 到 p7）...");
    char token[128];
    snprintf(token, sizeof(token), "%s %ld",
             is_merge_btn ? "Z93C_MERGE_EMMC_NOW" : "Z93C_FLASH_EMMC_NOW",
             (long)time(NULL));
    ser.saw_kernel_panic = 0;
    ser.saw_fail = 0;
    ser.fail_msg[0] = 0;
    serial_send_line(&ser, token);
    int got_ack = 0;
    long long ack_start = now_ms();
    while (now_ms() - ack_start < 10000) {
        serial_poll(&ser, 100);
        if (ser.saw_agent_ack) { got_ack = 1; break; }
        if (ser.saw_fail) {
            close(ser.fd);
            fail_worker(st, "串口代理拒绝/失败: %s\n%s", ser.fail_msg, emmc_fail_hint(ser.fail_msg));
            return -1;
        }
    }
    if (!got_ack) {
        close(ser.fd);
        fail_worker(st, "串口代理未确认写入指令（若卡片是旧版刷机工具准备的，请关机后重新执行第2步准备卡以升级卡内代理）");
        return -1;
    }
    wlogf(st, "代理已确认，开始备份和复制（约数分钟，请勿断电/拔卡）");
    set_progress(st, 150);

    int ok_seen = 0;
    long long install_start = now_ms();
    long long ok_time = 0;
    long long next_install_log = install_start + 5000;
    /* A full TF/USB2 rootfs copy (~14GB) can take 10-25 minutes; allow 60 minutes
     * before treating the install as stalled. */
    while (now_ms() - install_start < 3600000) {
        serial_poll(&ser, 200);
        if (!ok_seen && ser.saw_kernel_panic) {
            close(ser.fd);
            fail_worker(st, "eMMC 安装期间内核 panic（TTL 出现 Kernel panic / hung_task），安装已中断。\n"
                        "原因：fsfreeze / 后 journald 写根文件系统阻塞，而测试系统 bootargs 的 hung_task_panic=1 在 30 秒后触发 panic。\n"
                        "新版工具已在 fsfreeze 前关闭 hung_task/softlockup/hardlockup panic。请长按电源关机、拔出 TF 卡插回电脑，用新版工具重新执行第2步“仅准备已刷好的卡”注入新代理，再引导重试。");
            return -1;
        }
        if (ser.saw_fail && !ok_seen) {
            close(ser.fd);
            fail_worker(st, "eMMC 安装失败: %s\n%s",
                        ser.fail_msg[0] ? ser.fail_msg : "device agent error",
                        emmc_fail_hint(ser.fail_msg));
            return -1;
        }
        if (ser.step_flag) {
            ser.step_flag = 0;
            wlogf(st, "自动安装阶段: %.100s", ser.step);
            if (strcmp(ser.step, "backup_gpt") == 0) {
                set_progress(st, 200);
                set_status(st, "备份 eMMC 原 GPT 到卡内 /root/recovery/emmc_gpt_before_merge.bin...");
            } else if (strcmp(ser.step, "backup_old_boot") == 0) {
                set_progress(st, 210);
                set_status(st, "备份原 p7 boot（40MiB）到卡内 /root/recovery/bk_boot_prev.img...");
            } else if (strcmp(ser.step, "backup_old_recovery") == 0) {
                set_progress(st, 220);
                set_status(st, "备份原 p8 recovery（120MiB）到卡内 /root/recovery/bk_recovery_prev.img...");
            } else if (strcmp(ser.step, "merge_gpt") == 0) {
                set_progress(st, 230);
                set_status(st, "合并 p7+p8（boot 160MiB）与 p16+p17（userdata 27.5G），不改 uboot/trust/misc/vbmeta...");
            } else if (strcmp(ser.step, "merge_data_gpt") == 0) {
                set_progress(st, 240);
                set_status(st, "合并 p16(super 3G)+p17 为新的 27.5G p17(userdata)...");
            } else if (strcmp(ser.step, "merge_gpt_already") == 0) {
                set_progress(st, 230);
                set_status(st, "检测到 p7 已合并为 160MiB（p8 不存在），跳过 GPT 修改，继续复制 rootfs...");
            } else if (strcmp(ser.step, "backup_boot_a") == 0) {
                set_progress(st, 250);
                set_status(st, "备份当前 p7 boot 到卡内 /root/recovery/bk_boot_prev.img...");
            } else if (strcmp(ser.step, "copy_rootfs") == 0) {
                set_progress(st, 300);
                set_status(st, "复制 rootfs 到 eMMC p17（约 8GB；TF/慢速卡可能需要 10~20 分钟，请勿断电/拔卡）...");
            } else if (strcmp(ser.step, "resize") == 0) {
                set_progress(st, 550);
                set_status(st, "e2fsck + resize2fs p17...");
            } else if (strcmp(ser.step, "write_boot_a") == 0) {
                set_progress(st, 800);
                set_status(st, "写入并校验 eMMC p7 boot（160MiB）...");
            }
        }
        if (ser.saw_ok && !ok_seen) {
            ok_seen = 1;
            ok_time = now_ms();
            set_progress(st, 900);
            set_status(st, "eMMC 安装完成，等待自动重启到 eMMC...");
            wlogf(st, "TTL: 收到 Z93C_EMMC_INSTALL_OK，等待重启到 eMMC");
        }
        if (ok_seen && ser.saw_emmc_cmdline) {
            close(ser.fd);
            done_worker(st, "检测到 eMMC 启动命令行 root=/dev/mmcblk0p17（p7 已合并为 160MiB boot，p16+p17 已合并并扩展到约 27G），系统已从 eMMC 启动。");
            return 0;
        }
        if (ok_seen && now_ms() - ok_time > 180000) {
            close(ser.fd);
            warn_worker(st, "完成（需确认）：eMMC 已安装并重启",
                        "已收到 Z93C_EMMC_INSTALL_OK 并检测到重启，但未捕获到 eMMC 的启动命令行。请查看一体机屏幕确认已进入 eMMC 系统。");
            return 0;
        }
        if (!ok_seen && now_ms() - install_start > 3600000) {
            close(ser.fd);
            fail_worker(st, "等待 eMMC 自动安装超时（60 分钟未收到完成标记）");
            return -1;
        }
        if (!ok_seen && now_ms() >= next_install_log) {
            wlogf(st, "等待 eMMC 安装（%lld 秒）...",
                  (now_ms() - install_start) / 1000);
            next_install_log += 5000;
        }
    }
    close(ser.fd);
    fail_worker(st, "等待 eMMC 安装/启动超时");
    return -1;
}

static const char *logo_fail_hint(const char *msg)
{
    if (!msg) return "检查 TTL 串口和卡内代理状态";
    if (strstr(msg, "no-custom-logo"))
        return "卡内没有自定义 Logo 文件：请先关掉一体机并拔出卡，在电脑上点第2步“仅准备已刷好的卡”并选中自定义 BMP（支持 1920×1080 等任意分辨率，自动缩放），再插卡/第3步引导后重试。";
    if (strstr(msg, "missing-logo-helper"))
        return "卡内代理是旧版本（缺少 logo 修补脚本）：请重新执行第2步“仅准备已刷好的卡”，再重新第3步引导后重试。";
    if (strstr(msg, "logo-backup-failed"))
        return "备份原 boot 分区 p7 失败；尚未写入新 Logo，旧 Logo 仍可用。请检查卡剩余空间后重试。";
    if (strstr(msg, "logo-write-failed") || strstr(msg, "logo-checksum-mismatch") || strstr(msg, "bad-logo-size") || strstr(msg, "logo-length-mismatch"))
        return "写入或校验 boot p7 的 RSCE Logo 失败；原 boot 分区备份在卡内 /root/recovery/bk_boot_prev.img，可重新执行第2步准备卡后重试。";
    if (strstr(msg, "precheck-"))
        return "预检未通过（卡内代理、boot 分区或 Logo 文件异常）；未写入任何数据。请重新执行第2步准备卡并重新引导。";
    return "检查 TTL 串口与卡内代理状态，必要时重新执行第2步准备卡与第3步引导。";
}

static int op_logo_only(AppState *st, const char *serial_path)
{
    char err[256] = "";
    Serial ser;
    if (serial_open(serial_path, st, &ser, err, sizeof(err)) != 0) {
        fail_worker(st, "%s", err);
        return -1;
    }
    set_step(st, "仅更新开机 Logo");
    set_progress(st, 100);
    set_status(st, "TTL 串口握手：检测卡内代理与自定义 Logo 文件...");
    serial_clear(&ser);
    serial_send_line(&ser, "Z93C_AGENT_CHECK");
    int check_ok = 0;
    long long dl = now_ms() + 8000;
    while (now_ms() < dl) {
        serial_poll(&ser, 100);
        if (ser.saw_check_ok) { check_ok = 1; break; }
        if (ser.saw_check_fail) break;
    }
    if (!check_ok) {
        char reas[220];
        snprintf(reas, sizeof(reas), "%s", ser.saw_check_fail ? ser.check_fail : "卡内代理无响应");
        close(ser.fd);
        fail_worker(st, "预检失败，未写入任何数据：%s\n%s", reas, logo_fail_hint(reas));
        return -1;
    }
    wlogf(st, "TTL: 预检通过: %.240s", ser.check_info);
    set_agent(st, 1, "预检通过（可仅更新 Logo）");
    set_progress(st, 200);
    set_status(st, "预检通过，发送“仅更新开机 Logo”指令...");
    serial_clear(&ser);
    serial_send_line(&ser, "Z93C_LOGO_ONLY_NOW");
    int ack = 0;
    dl = now_ms() + 10000;
    while (now_ms() < dl) {
        serial_poll(&ser, 100);
        if (ser.saw_agent_ack) { ack = 1; break; }
        if (ser.logo_fail[0]) break;
    }
    if (!ack) {
        char fm[300];
        snprintf(fm, sizeof(fm), "%s", ser.logo_fail[0] ? ser.logo_fail : "串口代理未确认 Logo 更新指令");
        close(ser.fd);
        fail_worker(st, "更新开机 Logo 失败：%s\n%s", fm, logo_fail_hint(fm));
        return -1;
    }
    wlogf(st, "代理已确认，开始备份并写入 eMMC boot 分区 p7 的 RSCE Logo...");
    set_progress(st, 350);
    long long start = now_ms();
    int ok = 0;
    while (now_ms() - start < 300000) {
        serial_poll(&ser, 150);
        if (ser.step_flag) {
            ser.step_flag = 0;
            wlogf(st, "自动安装阶段: %.100s", ser.step);
            if (strcmp(ser.step, "backup_logo") == 0) {
                set_progress(st, 450);
                set_status(st, "备份原 eMMC boot p7（160MiB）到卡内 /root/recovery/bk_boot_prev.img...");
            } else if (strcmp(ser.step, "write_logo") == 0) {
                set_progress(st, 700);
                set_status(st, "写入并校验 eMMC boot p7 的 RSCE Logo（logo.bmp + logo_kernel.bmp）...");
            }
        }
        if (ser.logo_fail[0]) {
            close(ser.fd);
            fail_worker(st, "更新开机 Logo 失败：%s\n%s", ser.logo_fail, logo_fail_hint(ser.logo_fail));
            return -1;
        }
        if (ser.saw_logo_ok) { ok = 1; break; }
    }
    close(ser.fd);
    if (!ok) {
        fail_worker(st, "等待更新开机 Logo 超时（5 分钟），未确认写入结果；请检查 TTL 日志");
        return -1;
    }
    set_progress(st, 1000);
    done_worker(st, "已将自定义开机 Logo 写入 eMMC boot 分区 /dev/mmcblk0p7 的 RSCE（logo.bmp + logo_kernel.bmp）并校验；原 boot 分区备份在卡内 /root/recovery/bk_boot_prev.img。断电重启即可看到新 Logo。");
    return 0;
}

static void *worker_run(void *vp)
{
    WorkerCtx *ctx = vp;
    AppState *st = ctx->st;
    WorkerArgs *wa = &ctx->args;
    state_lock(st);
    st->busy = 1;
    st->op = wa->op;
    st->progress = 0;
    st->step[0] = 0;
    st->status[0] = 0;
    st->dirty = 1;
    state_unlock(st);

    switch (wa->op) {
    case OP_WRITE:
        set_agent(st, 0, "未就绪（卡已重新准备）");
        set_status(st, "正在写入 U 盘/TF 卡并准备...");
        op_write_card(st, wa->image, wa->dev, wa->logo);
        break;
    case OP_PREPARE:
        set_agent(st, 0, "未就绪（卡已准备）");
        op_prepare_card(st, wa->dev, wa->logo);
        break;
    case OP_TTL_BOOT:
        ttl_boot_usb(st, wa->serial, wa->image);
        break;
    case OP_EMMC:
        emmc_flash(st, wa->serial);
        break;
    case OP_EMMC_MERGE:
        emmc_flash(st, wa->serial);
        break;
    case OP_LOGO:
        op_logo_only(st, wa->serial);
        break;
    default:
        fail_worker(st, "未知操作");
        break;
    }
    state_lock(st);
    if (st->busy) {
        st->busy = 0;
        if (!st->status[0]) snprintf(st->status, sizeof(st->status), "操作结束");
    }
    st->dirty = 1;
    state_unlock(st);
    free(ctx);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* GUI                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    int W, H, m;
    int compact;
    int hdr_h;
    int exit_x, exit_y, exit_w, exit_h;
    int img_y, img_h;
    int img_field_x, img_field_y, img_field_w, img_field_h;
    int img_btn_x, img_btn_y, img_btn_w, img_btn_h;
    int logo_btn_x, logo_btn_y, logo_btn_w, logo_btn_h;
    int logo_reset_x, logo_reset_y, logo_reset_w, logo_reset_h;
    int img_hint_y;
    int dev_y, dev_h;
    int dev_rows_y, dev_row_h, dev_rows_show;
    int dev_refresh_x, dev_refresh_y, dev_refresh_w, dev_refresh_h;
    int dev_btn_y, dev_btn_h, dev_btn_w, dev_btn_gap;
    int dev_write_x, dev_prep_x;
    int ser_y, ser_h;
    int ser_line_y;
    int ser_hint_y;
    int ip_y, ip_h, ip_host_x, ip_host_w, ip_dev_x, ip_dev_w;
    int ser_btn_x, ser_btn_y, ser_btn_w, ser_btn_h;
    int emmc_y, emmc_h;
    int emmc_btn_x, emmc_btn_y, emmc_btn_w, emmc_btn_h;
    int logo_only_x, logo_only_y, logo_only_w, logo_only_h;
    int merge_x, merge_y, merge_w, merge_h;
    int prog_y;
    int status_y, step_y;
    int log_y, log_h;
    int modal_x, modal_y, modal_w, modal_h;
    int modal_yes_x, modal_yes_y, modal_yes_w, modal_yes_h;
    int modal_no_x, modal_no_y, modal_no_w, modal_no_h;
    /* file picker modal */
    int pk_x, pk_y, pk_w, pk_h;
    int pk_list_x, pk_list_y, pk_list_w, pk_list_h;
    int pk_row_h, pk_rows;
    int pk_loc_x, pk_loc_y, pk_loc_w, pk_loc_h;
    int pk_home_x, pk_home_y, pk_home_w, pk_home_h;
    int pk_root_x, pk_root_y, pk_root_w, pk_root_h;
    int pk_side_x, pk_side_y, pk_side_w, pk_side_h;
    int pk_up_x, pk_up_y, pk_up_w, pk_up_h;
    int pk_prev_x, pk_prev_y, pk_prev_w, pk_prev_h;
    int pk_next_x, pk_next_y, pk_next_w, pk_next_h;
    int pk_cancel_x, pk_cancel_y, pk_cancel_w, pk_cancel_h;
} Layout;

typedef struct {
    Display *dpy;
    int screen;
    Window win;
    Visual *vis;
    Colormap cmap;
    GC gc;
    XftDraw *draw;
    XftFont *f_title;
    XftFont *f_h2;
    XftFont *f_body;
    XftFont *f_bold;
    XftFont *f_small;
    XftFont *f_mono;
    Atom wm_delete;
    int width, height;
    AppState st;
    pthread_t worker;
    int worker_running;
    int quit;
} Gui;

static unsigned long color_pixel(Gui *g, unsigned long rgb)
{
    XColor xc;
    xc.red = ((rgb >> 16) & 0xff) * 257;
    xc.green = ((rgb >> 8) & 0xff) * 257;
    xc.blue = (rgb & 0xff) * 257;
    xc.flags = DoRed | DoGreen | DoBlue;
    XAllocColor(g->dpy, g->cmap, &xc);
    return xc.pixel;
}

static void xft_color(Gui *g, unsigned long rgb, XftColor *out)
{
    XRenderColor rc;
    rc.red = ((rgb >> 16) & 0xff) * 257;
    rc.green = ((rgb >> 8) & 0xff) * 257;
    rc.blue = (rgb & 0xff) * 257;
    rc.alpha = 0xffff;
    XftColorAllocValue(g->dpy, g->vis, g->cmap, &rc, out);
}

static void fill_rect(Gui *g, int x, int y, int w, int h, unsigned long color)
{
    if (w <= 0 || h <= 0) return;
    XSetForeground(g->dpy, g->gc, color_pixel(g, color));
    XFillRectangle(g->dpy, g->win, g->gc, x, y, (unsigned)w, (unsigned)h);
}

static void stroke_rect(Gui *g, int x, int y, int w, int h, unsigned long color)
{
    if (w <= 0 || h <= 0) return;
    XSetForeground(g->dpy, g->gc, color_pixel(g, color));
    XDrawRectangle(g->dpy, g->win, g->gc, x, y, (unsigned)w, (unsigned)h);
}

static void draw_text(Gui *g, XftFont *font, XftColor *col, int x, int y, const char *s)
{
    if (!s || !*s) return;
    XftDrawStringUtf8(g->draw, col, font, x, y, (const FcChar8 *)s, (int)strlen(s));
}

static int text_width(Gui *g, XftFont *font, const char *s);

static FcChar32 utf8_next_cp(const unsigned char **pp)
{
    const unsigned char *p = *pp;
    FcChar32 cp;
    int n;
    if (*p < 0x80) {
        cp = *p; n = 1;
    } else if ((*p & 0xE0) == 0xC0 && p[1]) {
        cp = ((FcChar32)(p[0] & 0x1F) << 6) | (FcChar32)(p[1] & 0x3F); n = 2;
    } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
        cp = ((FcChar32)(p[0] & 0x0F) << 12) |
             ((FcChar32)(p[1] & 0x3F) << 6) | (FcChar32)(p[2] & 0x3F); n = 3;
    } else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
        cp = ((FcChar32)(p[0] & 0x07) << 18) |
             ((FcChar32)(p[1] & 0x3F) << 12) |
             ((FcChar32)(p[2] & 0x3F) << 6) | (FcChar32)(p[3] & 0x3F); n = 4;
    } else {
        cp = 0xFFFD; n = 1;
    }
    *pp = p + n;
    return cp;
}

/* Draw UTF-8 text with per-glyph fallback (e.g. monospace log font lacking CJK). */
static void draw_text_fallback(Gui *g, XftFont *primary, XftFont *fallback,
                               XftColor *col, int x, int y, const char *s)
{
    if (!s || !*s || !primary) return;
    const unsigned char *p = (const unsigned char *)s;
    char run[256];
    size_t runlen = 0;
    XftFont *runfont = NULL;
    int cx = x;
    while (*p) {
        const unsigned char *start = p;
        FcChar32 cp = utf8_next_cp(&p);
        size_t n = (size_t)(p - start);
        XftFont *f = primary;
        /* Prefer the sans CJK fallback for all non-ASCII text in logs: a
           monospace font chosen by bundled/static fontconfig may lack CJK or
           map it poorly, which shows up as garbled Chinese in the log box. */
        if (cp >= 0x80 && fallback && XftCharExists(g->dpy, fallback, cp))
            f = fallback;
        else if (!XftCharExists(g->dpy, primary, cp) &&
                 fallback && XftCharExists(g->dpy, fallback, cp))
            f = fallback;
        if (f != runfont || runlen + n >= sizeof(run)) {
            if (runlen > 0) {
                run[runlen] = 0;
                draw_text(g, runfont, col, cx, y, run);
                cx += text_width(g, runfont, run);
                runlen = 0;
            }
            runfont = f;
        }
        memcpy(run + runlen, start, n);
        runlen += n;
    }
    if (runlen > 0) {
        run[runlen] = 0;
        draw_text(g, runfont, col, cx, y, run);
    }
}

static void draw_text_fallback_clipped(Gui *g, XftFont *primary, XftFont *fallback,
                                       XftColor *col, int x, int y, const char *s,
                                       int cx, int cy, int cw, int ch)
{
    if (cw <= 0 || ch <= 0) return;
    XRectangle r;
    r.x = (short)cx; r.y = (short)cy;
    r.width = (unsigned short)cw; r.height = (unsigned short)ch;
    XftDrawSetClipRectangles(g->draw, 0, 0, &r, 1);
    draw_text_fallback(g, primary, fallback, col, x, y, s);
    XftDrawSetClip(g->draw, None);
}

static int text_width(Gui *g, XftFont *font, const char *s)
{
    XGlyphInfo ext;
    XftTextExtentsUtf8(g->dpy, font, (const FcChar8 *)s, (int)strlen(s), &ext);
    return ext.xOff;
}

static void draw_text_clipped(Gui *g, XftFont *font, XftColor *col,
                              int x, int y, const char *s, int cx, int cy,
                              int cw, int ch)
{
    if (cw <= 0 || ch <= 0) return;
    XRectangle r;
    r.x = (short)cx; r.y = (short)cy;
    r.width = (unsigned short)cw; r.height = (unsigned short)ch;
    XftDrawSetClipRectangles(g->draw, 0, 0, &r, 1);
    draw_text(g, font, col, x, y, s);
    XftDrawSetClip(g->draw, None);
}

static void draw_button(Gui *g, int x, int y, int w, int h,
                        const char *label, int style, int disabled)
{
    unsigned long bg = COL_PANEL2, border = COL_BORDER, fg = COL_TEXT;
    if (style == 1) { bg = disabled ? 0x334155 : COL_ACCENT2; border = disabled ? 0x475569 : COL_ACCENT; }
    else if (style == 2) { bg = disabled ? 0x3a2a2a : 0x7f1d1d; border = disabled ? 0x475569 : COL_BAD; }
    if (disabled) fg = 0x64748b;
    fill_rect(g, x, y, w, h, bg);
    stroke_rect(g, x, y, w - 1, h - 1, border);
    XftColor c;
    xft_color(g, fg, &c);
    int tw = text_width(g, g->f_bold, label);
    int tx = x + (w - tw) / 2;
    if (tx < x + 4) tx = x + 4;
    int ty = y + (h + g->f_bold->ascent - g->f_bold->descent) / 2;
    draw_text_clipped(g, g->f_bold, &c, tx, ty, label, x + 2, y + 1, w - 4, h - 2);
    XftColorFree(g->dpy, g->vis, g->cmap, &c);
}

static void draw_wrapped(Gui *g, XftFont *font, XftColor *col, int x, int y,
                         int maxw, int lineh, const char *text, int maxlines)
{
    char line[1024];
    int n = 0, lines = 0;
    const char *p = text;
    while (*p && lines < maxlines) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, p, len); line[len] = 0;
        char tmp[1024];
        snprintf(tmp, sizeof(tmp), "%s", line);
        while (text_width(g, font, tmp) > maxw && tmp[0]) {
            size_t l = strlen(tmp);
            l--;
            while (l > 0 && ((unsigned char)tmp[l] & 0xC0) == 0x80) l--;
            tmp[l] = 0;
        }
        draw_text(g, font, col, x, y + n * lineh, tmp);
        n++; lines++;
        if (!nl) break;
        p = nl + 1;
    }
}

static void compute_layout(Gui *g, Layout *L)
{
    int W = g->width, H = g->height;
    if (W < 780) W = 780;
    if (H < 560) H = 560;
    memset(L, 0, sizeof(*L));
    L->W = W; L->H = H;
    L->m = W >= 940 ? 24 : 14;
    L->compact = (H < 700);
    L->hdr_h = L->compact ? 52 : 72;

    int m = L->m;
    int inner_x = m + 16;
    int inner_w = W - 2 * m - 32;
    L->exit_w = 76; L->exit_h = L->compact ? 26 : 30;
    L->exit_x = W - m - L->exit_w;
    L->exit_y = L->compact ? 13 : 24;

    int y = L->hdr_h + (L->compact ? 6 : 10);
    int gap = L->compact ? 6 : 10;

    L->img_y = y;
    L->img_h = L->compact ? 76 : 88;
    L->img_field_x = inner_x;
    L->img_field_y = y + (L->compact ? 26 : 32);
    L->img_btn_w = L->compact ? 130 : 156;
    L->img_btn_h = L->compact ? 28 : 32;
    L->img_btn_x = W - m - 16 - L->img_btn_w;
    L->img_btn_y = L->img_field_y;
    L->img_field_w = L->img_btn_x - 10 - L->img_field_x;
    L->img_field_h = L->img_btn_h;
    /* Boot logo controls sit in the step-1 title row, above the image path
     * field, so the window keeps its small-screen layout. */
    L->logo_btn_h = L->compact ? 22 : 26;
    L->logo_btn_y = y + (L->compact ? 2 : 4);
    L->logo_reset_w = L->compact ? 86 : 94;
    L->logo_reset_h = L->logo_btn_h;
    L->logo_reset_x = W - m - 16 - L->logo_reset_w;
    L->logo_reset_y = L->logo_btn_y;
    L->logo_btn_w = L->compact ? 172 : 206;
    L->logo_btn_x = L->logo_reset_x - 8 - L->logo_btn_w;
    L->img_hint_y = y + L->img_h - (L->compact ? 10 : 12);
    y += L->img_h + gap;

    L->dev_y = y;
    L->dev_h = L->compact ? 120 : 142;
    L->dev_row_h = L->compact ? 24 : 27;
    L->dev_rows_y = y + (L->compact ? 26 : 32);
    L->dev_rows_show = 2;
    L->dev_refresh_w = L->compact ? 100 : 120;
    L->dev_refresh_h = L->compact ? 26 : 30;
    L->dev_refresh_x = W - m - 16 - L->dev_refresh_w;
    L->dev_refresh_y = y + (L->compact ? 5 : 8);
    L->dev_btn_h = L->compact ? 34 : 40;
    L->dev_btn_y = y + L->dev_h - L->dev_btn_h - (L->compact ? 8 : 10);
    L->dev_btn_w = (inner_w - gap) / 2;
    L->dev_write_x = inner_x;
    L->dev_prep_x = inner_x + L->dev_btn_w + gap;
    y += L->dev_h + gap;

    L->ser_y = y;
    L->ser_h = L->compact ? 124 : 144;
    L->ser_line_y = y + (L->compact ? 38 : 44);
    L->ip_y = L->ser_line_y + 8;
    L->ip_h = 22;
    L->ip_host_x = m + 66;
    L->ip_host_w = L->compact ? 132 : 156;
    L->ip_dev_x = L->ip_host_x + L->ip_host_w + 76;
    L->ip_dev_w = L->compact ? 132 : 156;
    L->ser_hint_y = L->ip_y + 28;
    L->ser_btn_w = L->compact ? 250 : 300;
    L->ser_btn_h = L->compact ? 34 : 38;
    L->ser_btn_x = W - m - 16 - L->ser_btn_w;
    L->ser_btn_y = L->ser_line_y - (L->ser_btn_h / 2) - 2;
    y += L->ser_h + gap;

    L->emmc_y = y;
    L->emmc_h = L->compact ? 72 : 82;
    L->emmc_btn_w = L->compact ? 150 : 190;
    L->emmc_btn_h = L->compact ? 38 : 42;
    L->emmc_btn_x = W - m - 16 - L->emmc_btn_w;
    L->emmc_btn_y = y + (L->compact ? 17 : 20);
    L->logo_only_h = 0;
    L->logo_only_w = 0;
    L->logo_only_x = -1000;
    L->logo_only_y = -1000;
    L->merge_h = L->emmc_btn_h;
    L->merge_w = L->compact ? 128 : 152;
    L->merge_x = L->emmc_btn_x - 8 - L->merge_w;
    L->merge_y = L->emmc_btn_y;

    int py = y + L->emmc_h + (L->compact ? 8 : 10);
    L->prog_y = py;
    L->status_y = py + (L->compact ? 32 : 36);
    L->step_y = L->status_y + (L->compact ? 17 : 19);
    int log_y = L->step_y + (L->compact ? 8 : 10);
    int log_h = H - log_y - 12;
    if (log_h < 40) { log_y = H - 52; log_h = 40; }
    L->log_y = log_y;
    L->log_h = log_h;

    int mw = W - 120;
    if (mw > 780) mw = 780;
    if (mw < 560) mw = W - 40;
    int mh = L->compact ? 320 : 360;
    if (mh > H - 60) mh = H - 60;
    L->modal_w = mw;
    L->modal_h = mh;
    L->modal_x = (W - mw) / 2;
    L->modal_y = (H - mh) / 2 - 10;
    if (L->modal_y < 20) L->modal_y = 20;
    L->modal_yes_w = 170; L->modal_yes_h = 42;
    L->modal_yes_x = L->modal_x + mw - L->modal_yes_w - 24;
    L->modal_yes_y = L->modal_y + mh - L->modal_yes_h - 22;
    L->modal_no_w = 88; L->modal_no_h = 42;
    L->modal_no_x = L->modal_yes_x - L->modal_no_w - 12;
    L->modal_no_y = L->modal_yes_y;

    /* file picker geometry */
    int pw = W - 80;
    if (pw > 820) pw = 820;
    if (pw < 560) pw = W - 40;
    int ph = H - 80;
    if (ph > 520) ph = 520;
    if (ph < 380) ph = H - 40;
    L->pk_w = pw; L->pk_h = ph;
    L->pk_x = (W - pw) / 2;
    L->pk_y = (H - ph) / 2;
    L->pk_loc_y = L->pk_y + 40;
    L->pk_loc_h = 30;
    L->pk_loc_x = L->pk_x + 24;
    L->pk_root_w = 46; L->pk_root_h = 30;
    L->pk_root_x = L->pk_x + pw - 24 - L->pk_root_w;
    L->pk_root_y = L->pk_loc_y;
    L->pk_home_w = 94; L->pk_home_h = 30;
    L->pk_home_x = L->pk_root_x - 8 - L->pk_home_w;
    L->pk_home_y = L->pk_loc_y;
    L->pk_loc_w = L->pk_home_x - 10 - L->pk_loc_x;
    L->pk_list_y = L->pk_y + 84;
    L->pk_side_x = L->pk_x + 24;
    L->pk_side_y = L->pk_list_y;
    L->pk_side_w = 104;
    L->pk_side_h = 32;
    L->pk_list_x = L->pk_side_x + L->pk_side_w + 10;
    L->pk_list_w = L->pk_x + pw - 24 - L->pk_list_x;
    L->pk_list_h = ph - 158;
    L->pk_row_h = 26;
    L->pk_rows = L->pk_list_h > 26 ? L->pk_list_h / L->pk_row_h : 1;
    int by = L->pk_y + ph - 50;
    L->pk_up_x = L->pk_x + 24; L->pk_up_y = by; L->pk_up_w = 104; L->pk_up_h = 36;
    L->pk_cancel_x = L->pk_x + pw - 24 - 96; L->pk_cancel_y = by;
    L->pk_cancel_w = 96; L->pk_cancel_h = 36;
    L->pk_next_x = L->pk_cancel_x - 14 - 92; L->pk_next_y = by;
    L->pk_next_w = 92; L->pk_next_h = 36;
    L->pk_prev_x = L->pk_next_x - 10 - 92; L->pk_prev_y = by;
    L->pk_prev_w = 92; L->pk_prev_h = 36;
}

static const char *op_name(Op op)
{
    switch (op) {
    case OP_WRITE: return "写入并准备 U 盘/TF 卡";
    case OP_PREPARE: return "准备已刷好的 U 盘/TF 卡";
    case OP_TTL_BOOT: return "一键网络引导到 U 盘启动";
    case OP_EMMC: return "写入一体机 eMMC";
    case OP_LOGO: return "仅更新开机 Logo";
    case OP_EMMC_MERGE: return "合并 p7+p8、p16+p17 并写入 eMMC";
    default: return "";
    }
}

static void draw_gui(Gui *g)
{
    AppState *st = &g->st;
    Layout L;
    compute_layout(g, &L);
    int W = L.W, H = L.H;

    state_lock(st);
    int busy = st->busy;
    Op op = st->op;
    int dialog = st->dialog;
    Op pending = st->pending_op;
    int progress = st->progress;
    char step[128], status[512], image[1024], logo[1024], serial[64], agent_msg[256];
    DevInfo devs[16];
    int ndev = st->ndev, seldev = st->seldev;
    memcpy(devs, st->devs, sizeof(DevInfo) * (size_t)ndev);
    snprintf(step, sizeof(step), "%s", st->step);
    snprintf(status, sizeof(status), "%s", st->status);
    snprintf(image, sizeof(image), "%s", st->image);
    snprintf(logo, sizeof(logo), "%s", st->logo);
    snprintf(serial, sizeof(serial), "%s", st->serial);
    snprintf(agent_msg, sizeof(agent_msg), "%s", st->agent_msg);
    int nserial = st->nserial;
    int image_active = st->image_active;
    char host_ip[64], dev_ip[64];
    snprintf(host_ip, sizeof(host_ip), "%s", st->host_ip);
    snprintf(dev_ip, sizeof(dev_ip), "%s", st->dev_ip);
    int ip_active = st->ip_active;
    int picker = st->picker;
    int picker_kind = st->picker_kind;
    int picker_count = st->picker_count;
    int picker_scroll = st->picker_scroll;
    char picker_dir[PATH_MAX];
    snprintf(picker_dir, sizeof(picker_dir), "%s", st->picker_dir);
    char picker_items[32][256];
    int picker_isdir[32];
    int pk_rows_show = L.pk_rows;
    if (pk_rows_show > 32) pk_rows_show = 32;
    int pk_n = 0;
    for (int i = 0; i < pk_rows_show && picker_scroll + i < picker_count; i++) {
        snprintf(picker_items[pk_n], sizeof(picker_items[pk_n]), "%s",
                 st->picker_items[picker_scroll + i]);
        picker_isdir[pk_n] = st->picker_isdir[picker_scroll + i];
        pk_n++;
    }
    int picker_path_active = st->picker_path_active;
    int picker_sel = st->picker_sel;
    char picker_path_buf[PATH_MAX];
    snprintf(picker_path_buf, sizeof(picker_path_buf), "%s", st->picker_path_buf);
    int status_kind = st->status_kind;
    int result_dialog = st->result_dialog;
    int result_kind = st->result_kind;
    char result_title[160], result_body[2048];
    snprintf(result_title, sizeof(result_title), "%s", st->result_title);
    snprintf(result_body, sizeof(result_body), "%s", st->result_body);
    int agent_ready = st->agent_ready;
    char logs[16][LOG_LINE];
    int max_logs = 16;
    int nlogs = st->log_count < max_logs ? st->log_count : max_logs;
    for (int i = 0; i < nlogs; i++) {
        int idx = (st->log_start + st->log_count - nlogs + i) % LOG_RING;
        snprintf(logs[i], LOG_LINE, "%s", st->logs[idx]);
    }
    st->dirty = 0;
    state_unlock(st);

    fill_rect(g, 0, 0, W, H, COL_BG);

    XftColor c_text, c_dim, c_good, c_bad, c_warn, c_accent;
    xft_color(g, COL_TEXT, &c_text);
    xft_color(g, COL_DIM, &c_dim);
    xft_color(g, COL_GOOD, &c_good);
    xft_color(g, COL_BAD, &c_bad);
    xft_color(g, COL_WARN, &c_warn);
    xft_color(g, COL_ACCENT, &c_accent);

    fill_rect(g, 0, 0, W, L.hdr_h, 0x111a26);
    fill_rect(g, 0, L.hdr_h - 1, W, 1, COL_BORDER);
    int m = L.m;
    draw_text(g, g->f_title, &c_text, m, L.compact ? 25 : 34, "Sunniwell Z93C 一键刷机");
    if (L.compact) {
        int tw = text_width(g, g->f_title, "Sunniwell Z93C 一键刷机");
        draw_text_clipped(g, g->f_small, &c_dim, m + tw + 10, 24,
                          "纯 C / X11 · 写卡准备 → TTL 引导 → 写入 eMMC",
                          m + tw + 8, 10, W - (m + tw + 8) - 340, 22);
    } else {
        draw_text(g, g->f_small, &c_dim, m, 54,
                  "纯 C / X11 · 写卡准备 → TTL 引导 → 写入 eMMC（自动合并 p7+p8、p16+p17）");
    }
    if (geteuid() == 0)
        draw_text(g, g->f_small, &c_good, W - 300, L.compact ? 20 : 30, "root 权限：已具备");
    else
        draw_text(g, g->f_small, &c_bad, W - 330, L.compact ? 20 : 30, "未以 root 运行：写卡/准备不可用");
    draw_button(g, L.exit_x, L.exit_y, L.exit_w, L.exit_h, "退出", 0, busy);

    fill_rect(g, m, L.img_y, W - 2*m, L.img_h, COL_PANEL);
    stroke_rect(g, m, L.img_y, W - 2*m - 1, L.img_h - 1, COL_BORDER);
    draw_text(g, g->f_h2, &c_text, m + 16, L.img_y + (L.compact ? 18 : 22), "1. 固件镜像与开机 Logo");
    draw_button(g, L.logo_btn_x, L.logo_btn_y, L.logo_btn_w, L.logo_btn_h,
                logo[0] ? "开机 Logo：自定义" : "开机 Logo：原厂默认",
                logo[0] ? 1 : 0, busy || dialog || picker);
    draw_button(g, L.logo_reset_x, L.logo_reset_y, L.logo_reset_w, L.logo_reset_h,
                "恢复默认", 0, busy || dialog || picker || !logo[0]);
    fill_rect(g, L.img_field_x, L.img_field_y, L.img_field_w, L.img_field_h, COL_FIELD);
    stroke_rect(g, L.img_field_x, L.img_field_y, L.img_field_w - 1, L.img_field_h - 1,
                image_active ? COL_ACCENT : COL_BORDER);
    draw_text_clipped(g, g->f_body, &c_text, L.img_field_x + 10,
                      L.img_field_y + L.img_field_h - (L.compact ? 8 : 9),
                      image[0] ? image : "(未选择镜像)",
                      L.img_field_x + 2, L.img_field_y + 1, L.img_field_w - 4, L.img_field_h - 2);
    draw_button(g, L.img_btn_x, L.img_btn_y, L.img_btn_w, L.img_btn_h,
                "选择镜像...", 0, busy || dialog || picker);
    if (!L.compact)
        draw_text(g, g->f_small, &c_dim, m + 16, L.img_hint_y,
                          "路径可编辑（BackSpace/Ctrl+U）；点“选择镜像...”浏览 .img/.raw；右上“开机 Logo”可换自定义 BMP（自动缩放 1280×720）");
    else
        draw_text(g, g->f_small, &c_dim, m + 16, L.img_hint_y,
                          "路径可编辑；右上“开机 Logo”可换自定义 24/32 位 BMP（自动缩放）");

    fill_rect(g, m, L.dev_y, W - 2*m, L.dev_h, COL_PANEL);
    stroke_rect(g, m, L.dev_y, W - 2*m - 1, L.dev_h - 1, COL_BORDER);
    draw_text(g, g->f_h2, &c_text, m + 16, L.dev_y + (L.compact ? 18 : 22),
              "2. 目标 U 盘/TF 卡（只写这里，不显示 eMMC）");
    draw_button(g, L.dev_refresh_x, L.dev_refresh_y, L.dev_refresh_w, L.dev_refresh_h,
                "刷新设备", 0, busy || dialog);
    if (ndev == 0) {
        draw_text(g, g->f_body, &c_warn, m + 16, L.dev_rows_y + (L.compact ? 18 : 20),
                  "未检测到 USB/TF 设备，请插好读卡器后点“刷新设备”");
    } else {
        for (int i = 0; i < ndev && i < L.dev_rows_show; i++) {
            int ry = L.dev_rows_y + i * L.dev_row_h;
            int sel = (i == seldev);
            fill_rect(g, m + 16, ry, W - 2*m - 32, L.dev_row_h - 2, sel ? 0x1e3a5f : COL_PANEL2);
            stroke_rect(g, m + 16, ry, W - 2*m - 33, L.dev_row_h - 3, sel ? COL_ACCENT : COL_BORDER);
            char line[512];
            snprintf(line, sizeof(line), "%s  %s  %s", devs[i].dev, devs[i].size, devs[i].model);
            draw_text_clipped(g, g->f_body, sel ? &c_text : &c_dim,
                              m + 26, ry + L.dev_row_h - (L.compact ? 8 : 9), line,
                              m + 18, ry + 1, W - 2*m - 36, L.dev_row_h - 4);
            if (sel) draw_text(g, g->f_small, &c_accent, W - m - 72, ry + L.dev_row_h - 8, "已选择");
        }
        if (ndev > L.dev_rows_show)
            draw_text(g, g->f_small, &c_dim, W - m - 140, L.dev_rows_y + 12,
                      "还有其他设备（未显示）");
    }
    draw_button(g, L.dev_write_x, L.dev_btn_y, L.dev_btn_w, L.dev_btn_h,
                "写入并准备 U 盘/TF 卡", 1, busy || dialog || geteuid() != 0);
    draw_button(g, L.dev_prep_x, L.dev_btn_y, L.dev_btn_w, L.dev_btn_h,
                "仅准备已刷好的卡（不重写）", 0, busy || dialog || geteuid() != 0);

    fill_rect(g, m, L.ser_y, W - 2*m, L.ser_h, COL_PANEL);
    stroke_rect(g, m, L.ser_y, W - 2*m - 1, L.ser_h - 1, COL_BORDER);
    draw_text(g, g->f_h2, &c_text, m + 16, L.ser_y + (L.compact ? 18 : 22), "3. TTL 串口与引导 U 盘启动");
    char sline[256];
    snprintf(sline, sizeof(sline), "%s  (1500000 8N1)", serial[0] ? serial : "/dev/ttyUSB0");
    draw_text(g, g->f_body, &c_text, m + 16, L.ser_line_y, sline);
    if (nserial > 1) {
        draw_text(g, g->f_small, &c_dim, m + 280, L.ser_line_y, "点击此处切换串口");
    }
    /* Optional custom TFTP IPs: click a field and type; empty = auto-detect. */
    draw_text(g, g->f_small, &c_dim, m + 16, L.ip_y + 15, "电脑IP");
    fill_rect(g, L.ip_host_x, L.ip_y, L.ip_host_w, L.ip_h, COL_FIELD);
    stroke_rect(g, L.ip_host_x, L.ip_y, L.ip_host_w - 1, L.ip_h - 1,
                ip_active == 1 ? COL_ACCENT : COL_BORDER);
    draw_text_clipped(g, g->f_small, host_ip[0] ? &c_text : &c_dim,
                      L.ip_host_x + 6, L.ip_y + 15,
                      host_ip[0] ? host_ip : "自动",
                      L.ip_host_x + 2, L.ip_y + 1, L.ip_host_w - 4, L.ip_h - 2);
    draw_text(g, g->f_small, &c_dim, L.ip_host_x + L.ip_host_w + 12, L.ip_y + 15, "一体机IP");
    fill_rect(g, L.ip_dev_x, L.ip_y, L.ip_dev_w, L.ip_h, COL_FIELD);
    stroke_rect(g, L.ip_dev_x, L.ip_y, L.ip_dev_w - 1, L.ip_h - 1,
                ip_active == 2 ? COL_ACCENT : COL_BORDER);
    draw_text_clipped(g, g->f_small, dev_ip[0] ? &c_text : &c_dim,
                      L.ip_dev_x + 6, L.ip_y + 15,
                      dev_ip[0] ? dev_ip : "自动",
                      L.ip_dev_x + 2, L.ip_y + 1, L.ip_dev_w - 4, L.ip_h - 2);
    draw_text_clipped(g, g->f_small, &c_dim, m + 16, L.ser_hint_y + (L.compact ? 0 : 4),
                      "将刷好的 U 盘/TF 卡插入一体机，接好 TTL 和网线，关机后点右侧按钮再按开机键（只引导，不写 eMMC）。",
                      m + 16, L.ser_hint_y - 10, W - 2*m - 32, 16);
    draw_text_clipped(g, g->f_small, &c_dim, m + 16, L.ser_hint_y + 15 + (L.compact ? 0 : 4),
                      "板载网口已在 U-Boot 强制 100M + PHY 延迟（需 p7 新 DTB）；U-Boot 不支持 USB 网卡。IP 留空自动检测，点字段可自定义后按 Enter。",
                      m + 16, L.ser_hint_y + 5, W - 2*m - 32, 16);
    draw_button(g, L.ser_btn_x, L.ser_btn_y, L.ser_btn_w, L.ser_btn_h,
                "一键网络 TFTP 引导到 U 盘启动", 1, busy || dialog);

    fill_rect(g, m, L.emmc_y, W - 2*m, L.emmc_h, COL_PANEL);
    stroke_rect(g, m, L.emmc_y, W - 2*m - 1, L.emmc_h - 1, COL_BORDER);
    draw_text(g, g->f_h2, &c_text, m + 16, L.emmc_y + (L.compact ? 18 : 22),
              "4. 写入一体机 eMMC（单独确认）");
    char amsg[320];
    snprintf(amsg, sizeof(amsg), "串口代理：%s%s%s", agent_ready ? "就绪" : "未就绪",
             agent_msg[0] ? " - " : "", agent_msg);
    draw_text_clipped(g, g->f_small, agent_ready ? &c_good : &c_dim, m + 16,
                      L.emmc_y + (L.compact ? 38 : 46), amsg,
                      m + 16, L.emmc_y + 26, L.merge_x - (m + 16) - 8, 20);
    draw_text_clipped(g, g->f_small, &c_dim, m + 16,
                      L.emmc_y + (L.compact ? 56 : 66),
                      "“写入”会自动合并 p7+p8 为 160MiB boot，并把 p16+p17 合并为 27.5G rootfs；已合并则直接重装",
                      m + 16, L.emmc_y + (L.compact ? 44 : 52), L.merge_x - (m + 16) - 8, 18);
    draw_button(g, L.merge_x, L.merge_y, L.merge_w, L.merge_h,
                "合并 p7+p8+p16", 1, busy || dialog);
    draw_button(g, L.emmc_btn_x, L.emmc_btn_y, L.emmc_btn_w, L.emmc_btn_h,
                "写入一体机 eMMC", 2, busy || dialog);

    int py = L.prog_y;
    fill_rect(g, m, py, W - 2*m, 16, COL_FIELD);
    stroke_rect(g, m, py, W - 2*m - 1, 15, COL_BORDER);
    if (progress >= 0) {
        int pw = (int)((long long)(W - 2*m - 4) * progress / 1000);
        if (pw > 0) fill_rect(g, m + 2, py + 2, pw, 12, progress >= 1000 ? COL_GOOD : COL_ACCENT);
    } else if (busy) {
        int pw = 150;
        int off = (int)((time(NULL) * 160) % (W - 2*m - 160 > 0 ? W - 2*m - 160 : 1));
        fill_rect(g, m + 2 + off, py + 2, pw, 12, COL_ACCENT);
    }
    char pct[64];
    if (progress >= 0) snprintf(pct, sizeof(pct), "%d%%", progress / 10);
    else snprintf(pct, sizeof(pct), busy ? "..." : "");
    if (pct[0]) draw_text(g, g->f_small, &c_text, W - m - 50, py + 13, pct);

    if (busy && op != OP_NONE)
        draw_text_clipped(g, g->f_small, &c_accent, m, L.step_y - 2,
                          op_name(op), m, L.status_y - 12, W - 2*m, 16);
    XftColor *status_col = status_kind == 1 ? &c_good : (status_kind == 2 ? &c_bad : &c_text);
    draw_text_clipped(g, g->f_body, status_col, m, L.status_y,
                      status[0] ? status : "就绪：请按 1 → 2 → 3 → 4 的顺序操作",
                      m, L.status_y - 16, W - 2*m, 22);
    if (step[0] && !busy)
        draw_text_clipped(g, g->f_small, &c_dim, m, L.step_y, step,
                          m, L.step_y - 13, W - 2*m, 16);

    fill_rect(g, m, L.log_y, W - 2*m, L.log_h, 0x0a0f16);
    stroke_rect(g, m, L.log_y, W - 2*m - 1, L.log_h - 1, COL_BORDER);
    int lineh = 15;
    int maxlines = (L.log_h - 24) / lineh;
    if (maxlines < 1) maxlines = 1;
    if (maxlines > 16) maxlines = 16;
    int start = nlogs > maxlines ? nlogs - maxlines : 0;
    XftColor c_log;
    xft_color(g, 0xcbd5e1, &c_log);
    int n = 0;
    for (int i = start; i < nlogs; i++, n++) {
        draw_text_fallback_clipped(g, g->f_mono, g->f_small, &c_log,
                                   m + 10, L.log_y + 20 + n * lineh,
                                   logs[i], m + 4, L.log_y + 3,
                                   W - 2*m - 8, L.log_h - 6);
    }
    if (nlogs == 0) {
        draw_text_clipped(g, g->f_small, &c_dim, m + 10, L.log_y + 22,
                          "日志：TTL/U-Boot/串口代理/安装进度显示在这里",
                          m + 4, L.log_y + 3, W - 2*m - 8, L.log_h - 6);
    }

    if (dialog) {
        int mx = L.modal_x, my = L.modal_y, mw = L.modal_w, mh = L.modal_h;
        fill_rect(g, mx, my, mw, mh, 0x131c29);
        stroke_rect(g, mx, my, mw - 1, mh - 1, COL_ACCENT);
        stroke_rect(g, mx + 3, my + 3, mw - 7, mh - 7, COL_BORDER);
        const char *title = "确认操作？";
        char msg[2048] = "";
        const char *yes = "确认";
        if (pending == OP_WRITE) {
            title = "确认写入并准备 U 盘/TF 卡？";
            yes = "写入并准备";
            if (ndev > 0)
                snprintf(msg, sizeof(msg),
                         "将向 %s 写入镜像（卡数据会被擦除），生成 160MiB Z93C boot 镜像（%s）并注入串口代理。\n"
                         "不写一体机 eMMC、不改原厂 boot chain。",
                         devs[seldev].dev, logo[0] ? "含自定义开机 Logo" : "原厂默认 Logo");
            else snprintf(msg, sizeof(msg), "没有选择目标 U 盘/TF 卡。");
        } else if (pending == OP_PREPARE) {
            title = "确认准备已刷好的 U 盘/TF 卡？";
            yes = "注入准备";
            if (ndev > 0)
                snprintf(msg, sizeof(msg),
                         "将向 %s 生成 Z93C boot 镜像（%s）并注入串口代理（不重写镜像、不写一体机 eMMC）。\n"
                         "请先关掉一体机并拔出这张卡！不要在一体机正运行此卡时准备，会损坏文件系统。",
                         devs[seldev].dev, logo[0] ? "含自定义开机 Logo" : "原厂默认 Logo");
            else snprintf(msg, sizeof(msg), "没有选择目标 U 盘/TF 卡。");
        } else if (pending == OP_LOGO) {
            title = "确认仅更新开机 Logo？";
            yes = "更新 Logo";
            snprintf(msg, sizeof(msg),
                     "将通过 TTL 串口握手检测卡内代理，只把卡内自定义 Logo 写入一体机 eMMC 的 boot 分区 RSCE：\n"
                     "  /dev/mmcblk0p7（logo.bmp + logo_kernel.bmp，各 1280×720 24位 BMP）\n"
                     "  先把原 160MiB boot p7 备份到卡内 /root/recovery/bk_boot_prev.img\n"
                     "  不修改内核/initrd/DTB，不重写 rootfs，不重启。\n"
                     "请确认一体机仍在运行 U 盘系统，且卡内已用第2步“仅准备已刷好的卡”放入自定义 Logo；不要断电或拔卡！");
        } else if (pending == OP_EMMC) {
            title = "确认写入一体机 eMMC（自动合并 p7+p8、p16+p17）？";
            yes = "写入 eMMC";
            snprintf(msg, sizeof(msg),
                     "先通过 TTL 串口握手检测卡内代理（不是网络 ping，无需 WiFi），再写 eMMC：\n"
                     "  /dev/mmcblk0p7 (boot) + p17 (userdata rootfs)\n"
                     "  · p7+p8 为原厂布局：备份 GPT 和原 p7/p8，把 p7+p8 合并为 160MiB p7 (boot)\n"
                     "  · p16+p17 为原厂布局：删除 p16 super(3G)，把 p16+p17 合并为新的 27.5G p17\n"
                     "  · 已合并过：跳过对应 GPT 修改，直接重装 rootfs\n"
                     "  · 布局异常：拒绝写入，不动 GPT/rootfs/boot\n"
                     "  复制 rootfs 到 p17，e2fsck + resize2fs 扩展到约 27G，再写并校验 p7 boot。\n"
                     "  不改 uboot、trust、security、misc、vbmeta。\n"
                     "请确认 U 盘/TF 卡系统已启动；不要断电或拔卡！");
        } else if (pending == OP_EMMC_MERGE) {
            title = "确认合并 p7+p8、p16+p17 并重装 eMMC？";
            yes = "合并并写入";
            snprintf(msg, sizeof(msg),
                     "严重操作：会清空原厂 recovery p8、p16 super，并合并为新的 p7/p17，再重装 TF 卡 rootfs：\n"
                     "  1) 备份原 GPT 到卡内 /root/recovery/emmc_gpt_before_merge.bin\n"
                     "  2) 备份原 p7 boot 和 p8 recovery 到卡内 /root/recovery/\n"
                     "  3) 删除 p7/p8，新建 p7（51200..378879，boot，160MiB）\n"
                     "  4) 删除 p16/p17，新建 p17（3366912..61079488，userdata，27.5GiB）\n"
                     "  5) 复制 TF rootfs 到 p17，e2fsck + resize2fs 扩展到约 27G\n"
                     "  6) 写入并校验 p7 boot 镜像\n"
                     "不改 uboot、trust、security、misc、vbmeta。写 GPT/rootfs 时严禁断电或拔卡！\n"
                     "请确认一体机运行的是准备好的 TF 卡系统并已显示“串口代理：就绪”。");
        }
        draw_text(g, g->f_title, &c_text, mx + 26, my + 36, title);
        draw_wrapped(g, g->f_body, &c_text, mx + 26, my + 72, mw - 52,
                     L.compact ? 21 : 24, msg, 9);
        draw_button(g, L.modal_yes_x, L.modal_yes_y, L.modal_yes_w, L.modal_yes_h,
                    yes, (pending == OP_EMMC || pending == OP_EMMC_MERGE) ? 2 : 1, 0);
        draw_button(g, L.modal_no_x, L.modal_no_y, L.modal_no_w, L.modal_no_h,
                    "取消", 0, 0);
    }

    /* file chooser modal */
    if (picker) {
        int px = L.pk_x, py = L.pk_y, pw = L.pk_w, ph = L.pk_h;
        fill_rect(g, px, py, pw, ph, 0x131c29);
        stroke_rect(g, px, py, pw - 1, ph - 1, COL_ACCENT);
        stroke_rect(g, px + 3, py + 3, pw - 7, ph - 7, COL_BORDER);
        draw_text(g, g->f_bold, &c_text, px + 24, py + 28,
                  picker_kind == PICKER_LOGO ? "选择开机 Logo（24/32 位 BMP，自动缩放）" : "选择固件镜像");
        fill_rect(g, L.pk_loc_x, L.pk_loc_y, L.pk_loc_w, L.pk_loc_h, COL_FIELD);
        stroke_rect(g, L.pk_loc_x, L.pk_loc_y, L.pk_loc_w - 1, L.pk_loc_h - 1,
                    picker_path_active ? COL_ACCENT : COL_BORDER);
        draw_text_clipped(g, g->f_body, &c_text, L.pk_loc_x + 8,
                          L.pk_loc_y + L.pk_loc_h - 9,
                          picker_path_buf[0] ? picker_path_buf :
                          (picker_kind == PICKER_LOGO ? "/ (可输入目录或完整 .bmp 路径)" : "/ (可输入目录或完整镜像路径)"),
                          L.pk_loc_x + 2, L.pk_loc_y + 1, L.pk_loc_w - 4, L.pk_loc_h - 2);
        draw_button(g, L.pk_home_x, L.pk_home_y, L.pk_home_w, L.pk_home_h, "主目录", 0, 0);
        draw_button(g, L.pk_root_x, L.pk_root_y, L.pk_root_w, L.pk_root_h, "/", 0, 0);
        /* sidebar quick places */
        for (int i = 0; i < 6; i++) {
            int sy = L.pk_side_y + i * (L.pk_side_h + 4);
            char qp[PATH_MAX];
            int valid = picker_quick_path(i, qp, sizeof(qp));
            int active = valid && (strcmp(picker_dir, qp) == 0);
            draw_button(g, L.pk_side_x, sy, L.pk_side_w, L.pk_side_h,
                        picker_quick_name(i), active ? 1 : 0, valid ? 0 : 1);
        }
        fill_rect(g, L.pk_list_x, L.pk_list_y, L.pk_list_w, L.pk_list_h, COL_FIELD);
        stroke_rect(g, L.pk_list_x, L.pk_list_y, L.pk_list_w - 1, L.pk_list_h - 1, COL_BORDER);
        for (int i = 0; i < pk_n; i++) {
            int ry = L.pk_list_y + i * L.pk_row_h;
            if (ry + L.pk_row_h > L.pk_list_y + L.pk_list_h + 4) break;
            int idx = picker_scroll + i;
            int selected = (idx == picker_sel);
            int isdir = picker_isdir[i];
            int isimg = !isdir && (picker_kind == PICKER_LOGO ?
                                   is_logo_name(picker_items[i]) : is_image_name(picker_items[i]));
            unsigned long rowbg = selected ? 0x1e3a5f : ((i % 2) ? 0x111a25 : COL_FIELD);
            if (selected) {
                fill_rect(g, L.pk_list_x + 2, ry + 1, L.pk_list_w - 4, L.pk_row_h - 2, rowbg);
                stroke_rect(g, L.pk_list_x + 2, ry + 1, L.pk_list_w - 5, L.pk_row_h - 3, COL_ACCENT);
            } else {
                fill_rect(g, L.pk_list_x + 2, ry + 1, L.pk_list_w - 4, L.pk_row_h - 2, rowbg);
            }
            char label[320];
            snprintf(label, sizeof(label), "%s %s",
                     isdir ? "[目录]" : (isimg ? (picker_kind == PICKER_LOGO ? "[Logo]" : "[镜像]") : "[文件]"),
                     picker_items[i]);
            XftColor *col = selected ? &c_text : (isimg ? &c_accent : (isdir ? &c_text : &c_dim));
            draw_text_clipped(g, g->f_body, col,
                              L.pk_list_x + 12, ry + 18, label,
                              L.pk_list_x + 4, ry + 1, L.pk_list_w - 24, L.pk_row_h - 2);
        }
        /* simple scrollbar */
        if (picker_count > L.pk_rows && L.pk_rows > 0) {
            int track_x = L.pk_list_x + L.pk_list_w - 12;
            int track_y = L.pk_list_y + 5;
            int track_h = L.pk_list_h - 10;
            fill_rect(g, track_x, track_y, 6, track_h, 0x1a2635);
            int thumb_h = (int)((long long)track_h * L.pk_rows / picker_count);
            if (thumb_h < 24) thumb_h = 24;
            int max_scroll = picker_count - L.pk_rows;
            int thumb_y = track_y;
            if (max_scroll > 0)
                thumb_y += (int)((long long)(track_h - thumb_h) * picker_scroll / max_scroll);
            fill_rect(g, track_x, thumb_y, 6, thumb_h, COL_ACCENT);
        }
        if (picker_count == 0) {
            draw_text(g, g->f_small, &c_dim, L.pk_list_x + 12, L.pk_list_y + 24,
                      picker_kind == PICKER_LOGO ?
                      "此目录为空；可在上方路径框直接输入目录/完整 .bmp 路径" :
                      "此目录为空；可在上方路径框直接输入目录/镜像路径");
        }
        int last_row = picker_scroll + pk_n;
        draw_text_clipped(g, g->f_small, &c_dim, px + 24, py + ph - 62,
                          picker_kind == PICKER_LOGO ?
                          "路径框输入目录/完整 .bmp 路径后回车；↑↓ 选择，回车进入/选中，Esc 返回；.bmp 高亮（自动缩放为 1280×720）" :
                          "路径框输入目录/完整镜像路径后回车；↑↓ 选择，回车进入/选中，Esc 返回，滚轮翻页；图片 (.img/.raw) 高亮",
                          px + 24, py + ph - 74, pw - 48 - (picker_count > L.pk_rows ? 150 : 0), 18);
        if (picker_count > L.pk_rows) {
            char pagebuf[96];
            snprintf(pagebuf, sizeof(pagebuf), "显示 %d-%d / %d",
                     picker_scroll + 1, last_row, picker_count);
            draw_text(g, g->f_small, &c_dim, px + pw - 150, py + ph - 62, pagebuf);
        }
        draw_button(g, L.pk_up_x, L.pk_up_y, L.pk_up_w, L.pk_up_h, "上一级", 0, 0);
        draw_button(g, L.pk_prev_x, L.pk_prev_y, L.pk_prev_w, L.pk_prev_h,
                    "上一页", 0, picker_scroll <= 0);
        draw_button(g, L.pk_next_x, L.pk_next_y, L.pk_next_w, L.pk_next_h,
                    "下一页", 0, picker_scroll + L.pk_rows >= picker_count);
        draw_button(g, L.pk_cancel_x, L.pk_cancel_y, L.pk_cancel_w, L.pk_cancel_h, "取消", 0, 0);
    }

    /* result / error message dialog (topmost) */
    if (result_dialog) {
        int mx = L.modal_x, my = L.modal_y, mw = L.modal_w, mh = L.modal_h;
        unsigned long edge = result_kind == 1 ? COL_GOOD : (result_kind == 2 ? COL_WARN : COL_BAD);
        fill_rect(g, mx, my, mw, mh, 0x131c29);
        stroke_rect(g, mx, my, mw - 1, mh - 1, edge);
        stroke_rect(g, mx + 3, my + 3, mw - 7, mh - 7, COL_BORDER);
        XftColor tcol;
        xft_color(g, result_kind == 1 ? COL_GOOD : (result_kind == 2 ? COL_WARN : COL_BAD), &tcol);
        draw_text_clipped(g, g->f_title, &tcol, mx + 26, my + 42,
                          result_title, mx + 24, my + 14, mw - 48, 42);
        XftColorFree(g->dpy, g->vis, g->cmap, &tcol);
        int lh = L.compact ? 21 : 24;
        int maxlines = (L.modal_yes_y - 18 - (my + 82)) / lh;
        if (maxlines < 3) maxlines = 3;
        draw_wrapped(g, g->f_body, &c_text, mx + 26, my + 82, mw - 52,
                     lh, result_body, maxlines);
        draw_button(g, L.modal_yes_x, L.modal_yes_y, L.modal_yes_w, L.modal_yes_h,
                    "确定", result_kind == 0 ? 2 : 1, 0);
    }

    XFlush(g->dpy);
    XftColorFree(g->dpy, g->vis, g->cmap, &c_text);
    XftColorFree(g->dpy, g->vis, g->cmap, &c_dim);
    XftColorFree(g->dpy, g->vis, g->cmap, &c_good);
    XftColorFree(g->dpy, g->vis, g->cmap, &c_bad);
    XftColorFree(g->dpy, g->vis, g->cmap, &c_warn);
    XftColorFree(g->dpy, g->vis, g->cmap, &c_accent);
    XftColorFree(g->dpy, g->vis, g->cmap, &c_log);
}

/* Lightweight PING probe so a restarted GUI discovers an already-running card
 * agent without requiring step 3 to be run again. */
static void probe_agent(AppState *st)
{
    char serial[64];
    int busy, ready, dialog, picker, result;
    state_lock(st);
    busy = st->busy; ready = st->agent_ready; dialog = st->dialog;
    picker = st->picker; result = st->result_dialog;
    snprintf(serial, sizeof(serial), "%s", st->serial);
    state_unlock(st);
    if (busy || ready || dialog || picker || result || !serial[0]) return;
    if (access(serial, R_OK | W_OK) != 0) return;
    Serial s;
    char err[128] = "";
    if (serial_open(serial, st, &s, err, sizeof(err)) != 0) return;
    serial_clear(&s);
    serial_send_line(&s, "Z93C_AGENT_PING");
    long long deadline = now_ms() + 250;
    while (now_ms() < deadline) {
        serial_poll(&s, 50);
        if (s.saw_agent_pong) break;
    }
    close(s.fd);
    if (s.saw_agent_pong) {
        set_agent(st, 1, "已连接（TTL 串口握手, 无需联网，可直接写入 eMMC）");
        wlogf(st, "TTL 串口检测到卡内代理（握手成功，不是网络 ping）：可直接点“4. 写入一体机 eMMC”");
    }
}

static void gui_start_op(Gui *g, Op op)
{
    AppState *st = &g->st;
    char image[1024], dev[64], serial[64], logo[1024], c_host[64], c_dev[64];
    int have_dev = 0, have_serial = 0;
    state_lock(st);
    if (st->busy || st->dialog) { state_unlock(st); return; }
    snprintf(image, sizeof(image), "%s", st->image);
    snprintf(serial, sizeof(serial), "%s", st->serial);
    snprintf(logo, sizeof(logo), "%s", st->logo);
    snprintf(c_host, sizeof(c_host), "%s", st->host_ip);
    snprintf(c_dev, sizeof(c_dev), "%s", st->dev_ip);
    if (st->ndev > 0 && st->seldev < st->ndev) {
        snprintf(dev, sizeof(dev), "%s", st->devs[st->seldev].dev);
        have_dev = 1;
    }
    have_serial = (st->serial[0] != 0);
    state_unlock(st);

    if ((op == OP_WRITE || op == OP_PREPARE || op == OP_TTL_BOOT) && geteuid() != 0) {
        fail_worker(st, "需要 root 权限：请退出后用 sudo 启动本程序（TFTP 网络引导需要绑定 UDP 69 端口）");
        return;
    }
    if (op == OP_WRITE || op == OP_PREPARE) {
        if (!have_dev) { fail_worker(st, "没有选择目标 U 盘/TF 卡，请插入并刷新设备"); return; }
        if (!valid_usb_dev_path(dev)) { fail_worker(st, "目标设备不安全/不是 USB/TF 卡: %s", dev); return; }
    }
    if (op == OP_WRITE) {
        struct stat sb;
        if (!image[0] || stat(image, &sb) != 0 || !S_ISREG(sb.st_mode)) {
            fail_worker(st, "镜像文件不存在或不可读: %s", image[0] ? image : "(未选择)");
            return;
        }
    }
    if ((op == OP_WRITE || op == OP_PREPARE) && logo[0]) {
        char le[256] = "";
        unsigned char *lb = NULL;
        size_t llen = 0;
        if (load_custom_logo(logo, &lb, &llen, le, sizeof(le)) != 0) {
            fail_worker(st, "自定义开机 Logo 无效 (%s): %s", logo, le);
            return;
        }
        free(lb);
    }
    if (op == OP_TTL_BOOT || op == OP_EMMC || op == OP_LOGO || op == OP_EMMC_MERGE) {
        if (!have_serial || access(serial, R_OK | W_OK) != 0) {
            fail_worker(st, "TTL 串口不可访问: %s", have_serial ? serial : "(未找到 /dev/ttyUSB*)");
            return;
        }
    }
    WorkerCtx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) { fail_worker(st, "内存不足"); return; }
    if (op == OP_TTL_BOOT) {
        if (c_host[0]) setenv("Z93C_TFTP_SERVER_IP", c_host, 1); else unsetenv("Z93C_TFTP_SERVER_IP");
        if (c_dev[0]) setenv("Z93C_TFTP_DEVICE_IP", c_dev, 1); else unsetenv("Z93C_TFTP_DEVICE_IP");
    }
    ctx->st = st;
    ctx->args.op = op;
    snprintf(ctx->args.image, sizeof(ctx->args.image), "%s", image);
    snprintf(ctx->args.dev, sizeof(ctx->args.dev), "%s", have_dev ? dev : "");
    snprintf(ctx->args.serial, sizeof(ctx->args.serial), "%s", serial);
    snprintf(ctx->args.logo, sizeof(ctx->args.logo), "%s", logo);
    state_lock(st);
    st->busy = 1;
    st->op = op;
    st->progress = 0;
    st->status[0] = 0;
    st->step[0] = 0;
    st->status_kind = 0;
    st->result_dialog = 0;
    st->dialog = 0;
    st->pending_op = OP_NONE;
    st->image_active = 0;
    st->dirty = 1;
    state_unlock(st);
    if (pthread_create(&g->worker, NULL, worker_run, ctx) == 0) {
        pthread_detach(g->worker);
        g->worker_running = 1;
    } else {
        free(ctx);
        fail_worker(st, "无法创建刷机线程");
    }
}

static void on_button_press(Gui *g, int x, int y)
{
    AppState *st = &g->st;
    Layout L;
    compute_layout(g, &L);
    int busy, dialog, picker, result_dialog;
    Op pending;
    state_lock(st);
    busy = st->busy; dialog = st->dialog; pending = st->pending_op; picker = st->picker;
    result_dialog = st->result_dialog;
    state_unlock(st);

    if (result_dialog) {
        if ((x >= L.modal_yes_x && x <= L.modal_yes_x + L.modal_yes_w &&
             y >= L.modal_yes_y && y <= L.modal_yes_y + L.modal_yes_h) ||
            (x < L.modal_x || x > L.modal_x + L.modal_w ||
             y < L.modal_y || y > L.modal_y + L.modal_h)) {
            state_lock(st);
            st->result_dialog = 0;
            st->dirty = 1;
            state_unlock(st);
        }
        return;
    }

    if (picker) {
        if (x >= L.pk_cancel_x && x <= L.pk_cancel_x + L.pk_cancel_w &&
            y >= L.pk_cancel_y && y <= L.pk_cancel_y + L.pk_cancel_h) {
            picker_close(st);
            return;
        }
        if (x >= L.pk_loc_x && x <= L.pk_loc_x + L.pk_loc_w &&
            y >= L.pk_loc_y && y <= L.pk_loc_y + L.pk_loc_h) {
            state_lock(st); st->picker_path_active = 1; st->dirty = 1; state_unlock(st);
            return;
        }
        if (x >= L.pk_home_x && x <= L.pk_home_x + L.pk_home_w &&
            y >= L.pk_home_y && y <= L.pk_home_y + L.pk_home_h) {
            picker_load(st, picker_home_dir());
            return;
        }
        if (x >= L.pk_root_x && x <= L.pk_root_x + L.pk_root_w &&
            y >= L.pk_root_y && y <= L.pk_root_y + L.pk_root_h) {
            picker_load(st, "/");
            return;
        }
        if (x >= L.pk_side_x && x <= L.pk_side_x + L.pk_side_w &&
            y >= L.pk_side_y) {
            int rel = y - L.pk_side_y;
            int step = L.pk_side_h + 4;
            int idx = rel / step;
            int off = rel % step;
            if (idx >= 0 && idx < 6 && off < L.pk_side_h) {
                char qp[PATH_MAX];
                if (picker_quick_path(idx, qp, sizeof(qp)) && path_is_dir(qp)) {
                    picker_load(st, qp);
                } else {
                    wlogf(st, "目录不存在: %s", picker_quick_name(idx));
                }
                return;
            }
        }
        if (x >= L.pk_up_x && x <= L.pk_up_x + L.pk_up_w &&
            y >= L.pk_up_y && y <= L.pk_up_y + L.pk_up_h) {
            char dir[PATH_MAX] = "";
            state_lock(st);
            snprintf(dir, sizeof(dir), "%s", st->picker_dir);
            state_unlock(st);
            char parent[PATH_MAX], rp[PATH_MAX];
            snprintf(parent, sizeof(parent), "%s/..", dir);
            if (realpath(parent, rp)) picker_load(st, rp);
            return;
        }
        int count, scroll;
        state_lock(st); count = st->picker_count; scroll = st->picker_scroll; state_unlock(st);
        if (x >= L.pk_prev_x && x <= L.pk_prev_x + L.pk_prev_w &&
            y >= L.pk_prev_y && y <= L.pk_prev_y + L.pk_prev_h) {
            scroll -= L.pk_rows;
            if (scroll < 0) scroll = 0;
            state_lock(st); st->picker_scroll = scroll; st->dirty = 1; state_unlock(st);
            return;
        }
        if (x >= L.pk_next_x && x <= L.pk_next_x + L.pk_next_w &&
            y >= L.pk_next_y && y <= L.pk_next_y + L.pk_next_h) {
            scroll += L.pk_rows;
            if (scroll + L.pk_rows >= count) {
                scroll = count - L.pk_rows;
                if (scroll < 0) scroll = 0;
            }
            state_lock(st); st->picker_scroll = scroll; st->dirty = 1; state_unlock(st);
            return;
        }
        if (x >= L.pk_list_x && x <= L.pk_list_x + L.pk_list_w &&
            y >= L.pk_list_y && y <= L.pk_list_y + L.pk_list_h) {
            int row = (y - L.pk_list_y) / L.pk_row_h;
            int idx = scroll + row;
            if (row < 0 || row >= L.pk_rows || idx < 0 || idx >= count) return;
            char dir[PATH_MAX] = "", name[256] = "";
            int isdir = 0;
            state_lock(st);
            snprintf(dir, sizeof(dir), "%s", st->picker_dir);
            snprintf(name, sizeof(name), "%s", st->picker_items[idx]);
            isdir = st->picker_isdir[idx];
            st->picker_sel = idx;
            st->picker_path_active = 0;
            st->dirty = 1;
            state_unlock(st);
            char full[PATH_MAX];
            snprintf(full, sizeof(full), "%s/%s", dir, name);
            if (isdir) {
                picker_load(st, full);
            } else {
                picker_select_file(st, full);
            }
            return;
        }
        return;
    }

    if (dialog) {
        if (x >= L.modal_yes_x && x <= L.modal_yes_x + L.modal_yes_w &&
            y >= L.modal_yes_y && y <= L.modal_yes_y + L.modal_yes_h) {
            Op dop = pending;
            state_lock(st);
            st->dialog = 0;
            st->pending_op = OP_NONE;
            st->dirty = 1;
            state_unlock(st);
            if (dop != OP_NONE) gui_start_op(g, dop);
        } else if (x >= L.modal_no_x && x <= L.modal_no_x + L.modal_no_w &&
                   y >= L.modal_no_y && y <= L.modal_no_y + L.modal_no_h) {
            state_lock(st);
            st->dialog = 0;
            st->pending_op = OP_NONE;
            st->dirty = 1;
            state_unlock(st);
        }
        return;
    }

    if (x >= L.exit_x && x <= L.exit_x + L.exit_w && y >= L.exit_y && y <= L.exit_y + L.exit_h) {
        if (!busy) g->quit = 1;
        return;
    }
    if (busy) return;

    if (x >= L.img_field_x && x <= L.img_field_x + L.img_field_w &&
        y >= L.img_field_y && y <= L.img_field_y + L.img_field_h) {
        state_lock(st); st->image_active = 1; st->dirty = 1; state_unlock(st);
        return;
    }
    if (x >= L.img_btn_x && x <= L.img_btn_x + L.img_btn_w &&
        y >= L.img_btn_y && y <= L.img_btn_y + L.img_btn_h) {
        picker_open(st, PICKER_IMAGE);
        return;
    }
    if (x >= L.logo_btn_x && x <= L.logo_btn_x + L.logo_btn_w &&
        y >= L.logo_btn_y && y <= L.logo_btn_y + L.logo_btn_h) {
        picker_open(st, PICKER_LOGO);
        return;
    }
    if (x >= L.logo_reset_x && x <= L.logo_reset_x + L.logo_reset_w &&
        y >= L.logo_reset_y && y <= L.logo_reset_y + L.logo_reset_h) {
        int had = 0;
        state_lock(st);
        had = (st->logo[0] != 0);
        st->logo[0] = 0;
        st->image_active = 0;
        st->dirty = 1;
        state_unlock(st);
        if (had) wlogf(st, "已恢复原厂默认开机 Logo（中国移动云电脑），下一次准备卡/刷机生效");
        return;
    }
    if (x >= L.dev_refresh_x && x <= L.dev_refresh_x + L.dev_refresh_w &&
        y >= L.dev_refresh_y && y <= L.dev_refresh_y + L.dev_refresh_h) {
        scan_devices(st);
        scan_serials(st);
        state_lock(st); st->image_active = 0; st->dirty = 1; state_unlock(st);
        return;
    }
    int ndev;
    state_lock(st); ndev = st->ndev; state_unlock(st);
    for (int i = 0; i < ndev && i < L.dev_rows_show; i++) {
        int ry = L.dev_rows_y + i * L.dev_row_h;
        if (y >= ry && y <= ry + L.dev_row_h) {
            state_lock(st); st->seldev = i; st->image_active = 0; st->dirty = 1; state_unlock(st);
            return;
        }
    }
    if (x >= L.dev_write_x && x <= L.dev_write_x + L.dev_btn_w &&
        y >= L.dev_btn_y && y <= L.dev_btn_y + L.dev_btn_h) {
        state_lock(st); st->dialog = 1; st->pending_op = OP_WRITE; st->dirty = 1; state_unlock(st);
        return;
    }
    if (x >= L.dev_prep_x && x <= L.dev_prep_x + L.dev_btn_w &&
        y >= L.dev_btn_y && y <= L.dev_btn_y + L.dev_btn_h) {
        state_lock(st); st->dialog = 1; st->pending_op = OP_PREPARE; st->dirty = 1; state_unlock(st);
        return;
    }
    if (y >= L.ip_y && y <= L.ip_y + L.ip_h) {
        if (x >= L.ip_host_x && x <= L.ip_host_x + L.ip_host_w) {
            state_lock(st); st->ip_active = 1; st->image_active = 0; st->dirty = 1; state_unlock(st);
            return;
        }
        if (x >= L.ip_dev_x && x <= L.ip_dev_x + L.ip_dev_w) {
            state_lock(st); st->ip_active = 2; st->image_active = 0; st->dirty = 1; state_unlock(st);
            return;
        }
    }
    if (x >= L.m + 16 && x <= L.m + 380 &&
        y >= L.ser_line_y - 20 && y <= L.ser_line_y + 8) {
        state_lock(st);
        if (st->nserial > 0) {
            st->serial_sel = (st->serial_sel + 1) % st->nserial;
            snprintf(st->serial, sizeof(st->serial), "%s", st->serials[st->serial_sel]);
            st->dirty = 1;
        }
        st->image_active = 0;
        st->ip_active = 0;
        state_unlock(st);
        return;
    }
    if (x >= L.ser_btn_x && x <= L.ser_btn_x + L.ser_btn_w &&
        y >= L.ser_btn_y && y <= L.ser_btn_y + L.ser_btn_h) {
        gui_start_op(g, OP_TTL_BOOT);
        return;
    }
    if (x >= L.merge_x && x <= L.merge_x + L.merge_w &&
        y >= L.merge_y && y <= L.merge_y + L.merge_h) {
        state_lock(st); st->dialog = 1; st->pending_op = OP_EMMC_MERGE; st->dirty = 1; state_unlock(st);
        return;
    }
    if (x >= L.emmc_btn_x && x <= L.emmc_btn_x + L.emmc_btn_w &&
        y >= L.emmc_btn_y && y <= L.emmc_btn_y + L.emmc_btn_h) {
        state_lock(st); st->dialog = 1; st->pending_op = OP_EMMC; st->dirty = 1; state_unlock(st);
        return;
    }
    state_lock(st); st->image_active = 0; st->ip_active = 0; st->dirty = 1; state_unlock(st);
}

static void on_key(Gui *g, XKeyEvent *ev)
{
    AppState *st = &g->st;
    char buf[32];
    KeySym ks;
    int len = XLookupString(ev, buf, sizeof(buf), &ks, NULL);
    int busy, dialog, active, picker, result_dialog, ip_active;
    state_lock(st);
    busy = st->busy; dialog = st->dialog; active = st->image_active; picker = st->picker;
    ip_active = st->ip_active;
    result_dialog = st->result_dialog;
    state_unlock(st);
    if (result_dialog) {
        if (ks == XK_Return || ks == XK_KP_Enter || ks == XK_Escape || ks == XK_space) {
            state_lock(st); st->result_dialog = 0; st->dirty = 1; state_unlock(st);
        }
        return;
    }
    if (picker) {
        int path_active, count, scroll, sel;
        state_lock(st);
        path_active = st->picker_path_active;
        count = st->picker_count;
        scroll = st->picker_scroll;
        sel = st->picker_sel;
        state_unlock(st);
        if (path_active) {
            if (ks == XK_Escape) {
                state_lock(st); st->picker_path_active = 0; st->dirty = 1; state_unlock(st);
            } else if (ks == XK_Return || ks == XK_KP_Enter) {
                char buf[PATH_MAX];
                state_lock(st);
                snprintf(buf, sizeof(buf), "%s", st->picker_path_buf);
                state_unlock(st);
                picker_enter_path(st, buf);
            } else if (ks == XK_BackSpace) {
                state_lock(st);
                size_t l = strlen(st->picker_path_buf);
                if (l) st->picker_path_buf[l-1] = 0;
                st->dirty = 1;
                state_unlock(st);
            } else if (ks == XK_u && (ev->state & ControlMask)) {
                state_lock(st); st->picker_path_buf[0] = 0; st->dirty = 1; state_unlock(st);
            } else if (len > 0) {
                state_lock(st);
                for (int i = 0; i < len; i++) {
                    unsigned char c = (unsigned char)buf[i];
                    if (c >= 32 && c < 127) {
                        size_t l = strlen(st->picker_path_buf);
                        if (l + 1 < sizeof(st->picker_path_buf)) {
                            st->picker_path_buf[l] = (char)c;
                            st->picker_path_buf[l+1] = 0;
                        }
                    }
                }
                st->dirty = 1;
                state_unlock(st);
            }
            return;
        }
        if (ks == XK_Escape) {
            picker_close(st);
            return;
        }
        if (ks == XK_Up || ks == XK_Down) {
            if (count > 0) {
                if (sel < 0) sel = 0;
                else sel += (ks == XK_Up) ? -1 : 1;
                if (sel < 0) sel = 0;
                if (sel >= count) sel = count - 1;
                if (sel < scroll) scroll = sel;
                if (sel >= scroll + 10) scroll = sel - 9;
                if (scroll < 0) scroll = 0;
                state_lock(st);
                st->picker_sel = sel;
                st->picker_scroll = scroll;
                st->dirty = 1;
                state_unlock(st);
            }
            return;
        }
        if (ks == XK_Prior || ks == XK_Page_Up) {
            scroll -= 8; if (scroll < 0) scroll = 0;
            state_lock(st); st->picker_scroll = scroll; st->dirty = 1; state_unlock(st);
            return;
        }
        if (ks == XK_Next || ks == XK_Page_Down) {
            scroll += 8;
            if (scroll >= count) scroll = count > 0 ? count - 1 : 0;
            state_lock(st); st->picker_scroll = scroll; st->dirty = 1; state_unlock(st);
            return;
        }
        if (ks == XK_Return || ks == XK_KP_Enter) {
            if (sel >= 0 && sel < count) {
                char dir[PATH_MAX], name[256];
                state_lock(st);
                snprintf(dir, sizeof(dir), "%s", st->picker_dir);
                snprintf(name, sizeof(name), "%s", st->picker_items[sel]);
                state_unlock(st);
                char full[PATH_MAX];
                snprintf(full, sizeof(full), "%.3500s/%.200s", dir, name);
                picker_enter_path(st, full);
            }
            return;
        }
        if ((ks == XK_l && (ev->state & ControlMask)) || ks == XK_slash) {
            state_lock(st);
            st->picker_path_active = 1;
            if (ks == XK_l && (ev->state & ControlMask)) st->picker_path_buf[0] = 0;
            else {
                size_t l = strlen(st->picker_path_buf);
                if (l + 1 < sizeof(st->picker_path_buf)) {
                    st->picker_path_buf[l] = '/';
                    st->picker_path_buf[l+1] = 0;
                }
            }
            st->dirty = 1;
            state_unlock(st);
            return;
        }
        return;
    }
    if (!busy && !dialog && ip_active) {
        state_lock(st);
        char *dst = (st->ip_active == 1) ? st->host_ip : st->dev_ip;
        size_t cap = (st->ip_active == 1) ? sizeof(st->host_ip) : sizeof(st->dev_ip);
        if (ks == XK_Escape || ks == XK_Return || ks == XK_KP_Enter) {
            st->ip_active = 0;
        } else if (ks == XK_BackSpace) {
            size_t l = strlen(dst);
            if (l) dst[l - 1] = 0;
        } else if (ks == XK_u && (ev->state & ControlMask)) {
            dst[0] = 0;
        } else if (len > 0) {
            for (int i = 0; i < len; i++) {
                unsigned char c = (unsigned char)buf[i];
                if ((c >= '0' && c <= '9') || c == '.') {
                    size_t l = strlen(dst);
                    if (l + 1 < cap) { dst[l] = (char)c; dst[l + 1] = 0; }
                }
            }
        }
        st->dirty = 1;
        state_unlock(st);
        return;
    }
    if (!active || busy || dialog) return;
    state_lock(st);
    if (ks == XK_BackSpace) {
        size_t l = strlen(st->image);
        if (l) st->image[l - 1] = 0;
    } else if (ks == XK_Escape || ks == XK_Return || ks == XK_KP_Enter) {
        st->image_active = 0;
    } else if (ks == XK_u && (ev->state & ControlMask)) {
        st->image[0] = 0;
    } else if (len > 0) {
        for (int i = 0; i < len; i++) {
            unsigned char c = (unsigned char)buf[i];
            if (c >= 32 && c < 127) {
                size_t l = strlen(st->image);
                if (l + 1 < sizeof(st->image)) {
                    st->image[l] = (char)c;
                    st->image[l + 1] = 0;
                }
            }
        }
    }
    st->dirty = 1;
    state_unlock(st);
}

static XftFont *open_font(Gui *g, const char *spec)
{
    XftFont *f = XftFontOpenName(g->dpy, g->screen, spec);
    if (!f) f = XftFontOpenName(g->dpy, g->screen, "sans:size=10");
    return f;
}

static int run_gui(const char *initial_image, const char *initial_logo)
{
    Gui g;
    memset(&g, 0, sizeof(g));
    pthread_mutex_init(&g.st.mu, NULL);
    g.st.busy = 0;
    g.st.progress = -1;
    if (initial_image && *initial_image)
        snprintf(g.st.image, sizeof(g.st.image), "%s", initial_image);
    if (initial_logo && *initial_logo)
        snprintf(g.st.logo, sizeof(g.st.logo), "%s", initial_logo);

    g.dpy = XOpenDisplay(NULL);
    if (!g.dpy) {
        fprintf(stderr, "无法打开 X 显示（DISPLAY=%s）\n", getenv("DISPLAY") ? getenv("DISPLAY") : "");
        return 1;
    }
    g.screen = DefaultScreen(g.dpy);
    g.vis = DefaultVisual(g.dpy, g.screen);
    g.cmap = DefaultColormap(g.dpy, g.screen);

    int sw = DisplayWidth(g.dpy, g.screen);
    int sh = DisplayHeight(g.dpy, g.screen);
    g.width = sw - 80;
    if (g.width > 1080) g.width = 1080;
    if (g.width < 780) g.width = 780;
    g.height = sh - 100;
    if (g.height > 900) g.height = 900;
    if (g.height < 560) g.height = 560;

    g.win = XCreateSimpleWindow(g.dpy, RootWindow(g.dpy, g.screen),
                                10, 10, (unsigned)g.width, (unsigned)g.height, 0,
                                BlackPixel(g.dpy, g.screen), BlackPixel(g.dpy, g.screen));
    g.gc = XCreateGC(g.dpy, g.win, 0, NULL);
    g.wm_delete = XInternAtom(g.dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(g.dpy, g.win, &g.wm_delete, 1);
    XSelectInput(g.dpy, g.win, ExposureMask | ButtonPressMask | KeyPressMask |
                 StructureNotifyMask);
    XStoreName(g.dpy, g.win, "Sunniwell Z93C Flasher (pure C/X11)");
    Atom net_wm_name = XInternAtom(g.dpy, "_NET_WM_NAME", False);
    Atom utf8 = XInternAtom(g.dpy, "UTF8_STRING", False);
    const char *title_utf8 = "Sunniwell Z93C 一键刷机";
    XChangeProperty(g.dpy, g.win, net_wm_name, utf8, 8, PropModeReplace,
                    (const unsigned char *)title_utf8, (int)strlen(title_utf8));
    XSizeHints *shints = XAllocSizeHints();
    if (shints) {
        shints->flags = PMinSize;
        shints->min_width = 780;
        shints->min_height = 560;
        XSetWMNormalHints(g.dpy, g.win, shints);
        XFree(shints);
    }
    XMapWindow(g.dpy, g.win);

    g.draw = XftDrawCreate(g.dpy, g.win, g.vis, g.cmap);
    g.f_title = open_font(&g, "sans:lang=zh-cn:size=15:style=Bold");
    g.f_h2    = open_font(&g, "sans:lang=zh-cn:size=10:style=Bold");
    g.f_body  = open_font(&g, "sans:lang=zh-cn:size=9.5");
    g.f_bold  = open_font(&g, "sans:lang=zh-cn:size=9.5:style=Bold");
    g.f_small = open_font(&g, "sans:lang=zh-cn:size=8");
    g.f_mono  = open_font(&g, "monospace:lang=zh-cn:size=8");
    if (!g.f_title || !g.f_h2 || !g.f_body || !g.f_bold || !g.f_small || !g.f_mono) {
        fprintf(stderr, "无法加载字体\n");
        return 1;
    }

    scan_devices(&g.st);
    scan_serials(&g.st);
    if (initial_image && *initial_image)
        snprintf(g.st.image, sizeof(g.st.image), "%s", initial_image);
    if (initial_logo && *initial_logo)
        wlogf(&g.st, "已选择自定义开机 Logo: %s（下一次准备卡/刷机写入 boot_a）", initial_logo);
    wlogf(&g.st, "就绪：请先点“选择镜像...”手动选择固件镜像，再按 1→2→3→4 顺序操作");

    int xfd = ConnectionNumber(g.dpy);
    time_t last_anim = 0;
    time_t last_probe = 0;
    while (!g.quit) {
        if (time(NULL) - last_probe >= 2) {
            last_probe = time(NULL);
            probe_agent(&g.st);
        }
        while (XPending(g.dpy)) {
            XEvent ev;
            XNextEvent(g.dpy, &ev);
            switch (ev.type) {
            case Expose:
                if (ev.xexpose.count == 0) {
                    state_lock(&g.st); g.st.dirty = 1; state_unlock(&g.st);
                }
                break;
            case ConfigureNotify:
                if (ev.xconfigure.width > 0 && ev.xconfigure.height > 0) {
                    g.width = ev.xconfigure.width;
                    g.height = ev.xconfigure.height;
                    state_lock(&g.st); g.st.dirty = 1; state_unlock(&g.st);
                }
                break;
            case ButtonPress:
                if (ev.xbutton.button == Button4 || ev.xbutton.button == Button5) {
                    picker_wheel(&g.st, ev.xbutton.button == Button4 ? -3 : 3);
                } else {
                    on_button_press(&g, ev.xbutton.x, ev.xbutton.y);
                }
                break;
            case KeyPress:
                on_key(&g, &ev.xkey);
                break;
            case ClientMessage:
                if ((Atom)ev.xclient.data.l[0] == g.wm_delete) {
                    int busy, dialog;
                    state_lock(&g.st); busy = g.st.busy; dialog = g.st.dialog; state_unlock(&g.st);
                    if (!busy && !dialog) g.quit = 1;
                }
                break;
            }
        }
        int dirty, busy;
        state_lock(&g.st);
        dirty = g.st.dirty;
        busy = g.st.busy;
        state_unlock(&g.st);
        time_t now = time(NULL);
        if (dirty || (busy && now != last_anim)) {
            draw_gui(&g);
            last_anim = now;
        }
        struct pollfd pfd;
        pfd.fd = xfd;
        pfd.events = POLLIN;
        poll(&pfd, 1, 50);
    }
    XftDrawDestroy(g.draw);
    XCloseDisplay(g.dpy);
    return 0;
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

static void usage(const char *argv0)
{
    printf("Sunniwell Z93C split-step flasher GUI (pure C/X11)\n"
           "Usage: %s [--image PATH] [--logo CUSTOM_LOGO.bmp]\n"
           "       %s --build-bootimg BOOTFS_DIR OUT_IMG [CUSTOM_LOGO.bmp]\n"
           "       %s --dump-agent-script | --dump-agent-unit | --dump-logo-helper\n"
           "Custom logo: any uncompressed 24/32-bit BMP (BI_RGB), auto-scaled to 1280x720, <= 3 MiB.\n"
           "Run with sudo for card writing/preparation; TTL steps need serial access.\n",
           argv0, argv0, argv0);
}

int main(int argc, char **argv)
{
    const char *image = NULL;
    const char *logo = NULL;
    if (argc >= 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        usage(argv[0]);
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--dump-agent-script") == 0) {
        fputs(AGENT_SCRIPT, stdout);
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--dump-agent-unit") == 0) {
        fputs(AGENT_UNIT, stdout);
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--dump-logo-helper") == 0) {
        fputs(LOGO_HELPER_PY, stdout);
        return 0;
    }
    if (argc >= 4 && strcmp(argv[1], "--build-bootimg") == 0) {
        if (argc > 5) { usage(argv[0]); return 2; }
        const char *blogo = (argc >= 5) ? argv[4] : NULL;
        char err[512] = "";
        if (build_boot_a(argv[2], blogo, argv[3], err, sizeof(err)) != 0) {
            fprintf(stderr, "FAIL: %s\n", err);
            return 1;
        }
        if (blogo)
            printf("OK: built Z93C boot image %s (custom logo: %s)\n", argv[3], blogo);
        else
            printf("OK: built Z93C boot image %s (default logo)\n", argv[3]);
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) {
            image = argv[++i];
        } else if (strcmp(argv[i], "--logo") == 0 && i + 1 < argc) {
            logo = argv[++i];
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (logo && *logo) {
        char le[256] = "";
        unsigned char *lb = NULL;
        size_t llen = 0;
        if (load_custom_logo(logo, &lb, &llen, le, sizeof(le)) != 0) {
            fprintf(stderr, "FAIL: 自定义开机 Logo 无效 (%s): %s\n", logo, le);
            return 2;
        }
        free(lb);
    }
    return run_gui(image, logo);
}
