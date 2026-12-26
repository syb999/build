/*
 * ZTE W600E5G (RK3568 laptop) host-side split-step flasher GUI.
 *
 * Pure C + Xlib/Xft (no GTK/Qt/Python), dynamically linked and built on the
 * target Linux host (Mint 20/21/22, Deepin 20.x, Ubuntu/Debian etc.).
 *
 * Workflow (separate, explicit actions):
 *   A. "写入并准备 U 盘/TF 卡"  or  "仅准备已刷好的卡"
 *        - write image (optional) and inject a tiny card-only serial agent,
 *          the eMMC boot_a (Android boot v2, raw gzip initrd + DTB) and a
 *          one-shot agent flag.  Never touches the laptop eMMC.
 *   B. "一键引导到 U 盘启动"
 *        - TTL serial Ctrl+C -> U-Boot => -> usb reset/storage/fatload/booti.
 *          Only boots the card; does not write card or eMMC.
 *   C. "写入笔记本 eMMC"
 *        - sends a magic token over TTL to the already-booted card agent;
 *          the agent backs up eMMC boot_a, copies rootfs to p20, resizes,
 *          writes boot_a, verifies SHA-256 and reboots to eMMC.
 *
 * Safety: only the selected USB/TF device (sdX, never root disk) and, from
 * the card agent, eMMC boot_a + p20 are written.  If the user explicitly
 * selected a custom boot logo, the agent also backs up and writes the eMMC
 * logo partition p17 (the partition vendor U-Boot actually displays the
 * splash from).  Vendor GPT, U-Boot, trust, vbmeta, boot_b, p19 are never
 * touched during card preparation or TTL boot.  The eMMC agent only runs
 * when explicitly triggered by the GUI.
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
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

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
    FILE *lf = fopen("/tmp/zte-w600e5g-flasher.log", "ae");
    if (lf) {
        fprintf(lf, "%s\n", stamped);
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
    case OP_TTL_BOOT: return "一键引导到 U 盘启动";
    case OP_EMMC: return "写入笔记本 eMMC";
    case OP_LOGO: return "仅更新开机 Logo";
    case OP_EMMC_MERGE: return "合并 p19+p20 并写入 eMMC";
    default: return "操作";
    }
}

static const char *op_fail_hint(Op op)
{
    switch (op) {
    case OP_WRITE:
        return "排查：目标读卡器是否插好、未被文件管理器占用；镜像路径是否正确；是否用 sudo 启动；日志见 /tmp/zte-w600e5g-flasher.log";
    case OP_PREPARE:
        return "排查：这张卡是否已经写入本固件镜像（bootfs 有 Image/uInitrd，rootfs 有 /etc/armbian-release）；是否用 sudo 启动；日志见 /tmp/zte-w600e5g-flasher.log";
    case OP_TTL_BOOT:
        return "排查：U盘/TF 是否插紧到可用的 USB-A 口；TTL 是否接在 /dev/ttyUSB0 且未被其他串口工具占用；笔记本先长按电源 12 秒关机，点按钮后再按开机键；引导后最长等待约 3 分钟。";
    case OP_EMMC:
        return "排查：笔记本是否仍运行从 U盘/TF 启动的系统并显示“串口代理：就绪”；TTL 是否仍连接；本步骤只用 TTL 串口通信，不需要网络/WiFi；写入期间不要断电或拔卡；日志见 /tmp/zte-w600e5g-flasher.log";
    case OP_LOGO:
        return "排查：笔记本是否已运行从 U盘/TF 启动的系统并显示“串口代理：就绪”；卡是否已用新版第2步准备并放入了自定义 Logo（卡内 /root/recovery/logo_custom.bmp）；TTL 是否连接；日志见 /tmp/zte-w600e5g-flasher.log";
    case OP_EMMC_MERGE:
        return "排查：笔记本是否仍运行从 U盘/TF 启动的系统并显示“串口代理：就绪”；卡内系统是否有 sgdisk；TTL 是否连接；合并 GPT 前卡内有原 GPT 备份 /root/recovery/emmc_gpt_before_merge.bin；写入期间不要断电或拔卡；日志见 /tmp/zte-w600e5g-flasher.log";
    default:
        return "详细日志见 /tmp/zte-w600e5g-flasher.log";
    }
}

static const char *op_ok_next(Op op)
{
    switch (op) {
    case OP_WRITE:
    case OP_PREPARE:
        return "下一步：拔出 U盘/TF 卡，插入笔记本并接好 TTL；点击“3. 一键引导到 U 盘启动”，然后按笔记本开机键。";
    case OP_TTL_BOOT:
        return "U盘系统已启动，卡内串口代理就绪。建议先在 U盘系统里验证硬件/设置；准备好后再点“4. 写入笔记本 eMMC”。\n\n若屏幕显示“w600e5g login:”：这是 Armbian 首次启动登录，用户名 root，默认密码 1234（不是本程序设置的）。登录后会进入 Armbian 首次配置，按提示修改 root 密码并创建普通用户；完成后会启动图形桌面。";
    case OP_EMMC:
        return "写入了 /dev/mmcblk0p11 (boot_a) 和 /dev/mmcblk0p20 (userdata)。如果写入前 p19 仍存在，代理已自动把原 GPT 备份到卡内 /root/recovery/emmc_gpt_before_merge.bin，并将 p19 (5GiB) + p20 (21.6GiB) 合并为一个 26.6GiB 的 p20 后再复制 rootfs、resize2fs 扩展；如果 p19 原本已合并则直接重装。原 boot_a 备份在 /root/recovery/bk_boot_a_prev.img；如选了自定义开机 Logo 还写入了 p17（原分区备份 /root/recovery/bk_logo_prev.img）。uboot_a/b、trust、vbmeta、misc 未修改。请断电，拔出 U盘/TF 卡和 TTL，再正常开机；进入后可用 df -h / 确认根分区约 26G。";
    case OP_EMMC_MERGE:
        return "已把原 p19 (super/5GiB) 与 p20 (21.6GiB) 合并为一个 26.6GiB 的 p20 (userdata)，并把 rootfs 复制、resize2fs 扩展到整个新 p20；同时写入 p11 boot_a（如选了自定义 Logo 还写 p17）。原 GPT 备份在卡内 /root/recovery/emmc_gpt_before_merge.bin，原 boot_a 备份在 /root/recovery/bk_boot_a_prev.img。uboot_a/b、trust、vbmeta、misc 未修改。请断电，拔出 U盘/TF 卡和 TTL，再正常开机进入 eMMC 系统；进入后可用 df -h / 确认根分区约 26G。";
    case OP_LOGO:
        return "只更新了 eMMC 的 logo 分区 (/dev/mmcblk0p17)，没有修改 boot_a 或 rootfs 分区；原 logo 分区已备份到卡内 /root/recovery/bk_logo_prev.img。请重启笔记本（或断电后再开机）查看新的开机 Logo。";
    default:
        return "详细日志见 /tmp/zte-w600e5g-flasher.log";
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
    if (op == OP_EMMC) snprintf(title, sizeof(title), "成功：写入笔记本 eMMC 完成");
    else if (op == OP_EMMC_MERGE) snprintf(title, sizeof(title), "成功：合并 p19+p20 并写入 eMMC 完成");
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
{
    p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8);
    p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24);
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
 * The ZTE vendor U-Boot displays the 天翼云 boot logo by reading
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
#define ZTE_LOGO_MAX (8u * 1024u * 1024u)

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
 * original 天翼云 splash: 1920x1080, 24 bpp, BI_RGB (uncompressed), bottom-up.
 * Validate before putting a custom file into the RSCE second stage so a bad
 * BMP can never produce an unbootable boot_a. */
static int validate_logo_bmp(const unsigned char *b, size_t len,
                             char *err, size_t errsz)
{
    if (len < 54 || b[0] != 'B' || b[1] != 'M') {
        snprintf(err, errsz, "不是有效的 BMP 文件");
        return -1;
    }
    if (len > ZTE_LOGO_MAX) {
        snprintf(err, errsz, "文件过大（%zu 字节，最大 %u 字节）", len, ZTE_LOGO_MAX);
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
    if (w != 1920 || ah != 1080) {
        snprintf(err, errsz, "分辨率必须是 1920×1080（当前 %d×%d）", (int)w, (int)ah);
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
    /* Vendor U-Boot/p17 stores the BMP with a positive height but pixel rows
     * top-to-bottom (the original 天翼云 logo in p17 is like this; bootfs gz
     * is the same pixel data with a negative height).  Standard tools emit
     * positive height + bottom-up rows, which U-Boot shows upside-down.
     * Normalize every custom BMP to the p17 layout: height +1080 and rows
     * stored top-to-bottom. */
    int32_t h = (int32_t)rd_le32(b + 22);
    if (h < 0) {
        uint32_t ah = (uint32_t)(-h);
        b[22] = (unsigned char)(ah & 0xff);
        b[23] = (unsigned char)((ah >> 8) & 0xff);
        b[24] = (unsigned char)((ah >> 16) & 0xff);
        b[25] = (unsigned char)((ah >> 24) & 0xff);
        return;
    }
    if (h <= 0) return;
    uint32_t off = rd_le32(b + 10);
    int32_t w = (int32_t)rd_le32(b + 18);
    size_t stride = ((size_t)w * 3u + 3u) & ~(size_t)3u;
    if ((size_t)off + stride * (size_t)h > len) return;
    unsigned char *data = b + off;
    for (int32_t y = 0; y < h / 2; y++) {
        unsigned char *r1 = data + (size_t)y * stride;
        unsigned char *r2 = data + (size_t)(h - 1 - y) * stride;
        for (size_t i = 0; i < stride; i++) {
            unsigned char t = r1[i]; r1[i] = r2[i]; r2[i] = t;
        }
    }
}

static int load_custom_logo(const char *path, unsigned char **out, size_t *outlen,
                            char *err, size_t errsz)
{
    *out = NULL;
    *outlen = 0;
    if (read_whole_file(path, out, outlen, err, errsz) != 0) return -1;
    if (validate_logo_bmp(*out, *outlen, err, errsz) != 0) {
        free(*out);
        *out = NULL;
        *outlen = 0;
        return -1;
    }
    normalize_logo_bmp(*out, *outlen);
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
    /* U-Boot's vendor resource_read_hwid_dtb() always reads the kernel DTB
     * from the RSCE resource when a second stage is present.  With only
     * logo entries it fails with "Failed to load DTB, ret=-19" and refuses
     * to boot; include our DTB under both the generic and the board HW-ADC
     * name used by the vendor U-Boot. */
    struct { const char *name; const unsigned char *data; size_t len; uint32_t off; } ents[4] = {
        { "rk-kernel.dtb", dtb, dtb_len, 0 },
        { "rk3568-w600e5g#_saradc_ch1=853#_saradc_ch4=955.dtb", dtb, dtb_len, 0 },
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
 * (validated 1920x1080 24-bit); otherwise load bootfs/zte-logo.bmp.gz.
 * Returns 0 with *logo=NULL when the built-in file is absent and no custom
 * logo was given (old images keep working without the splash). */
static int load_boot_logo(const char *bootfs, const char *logo_override,
                          unsigned char **logo, size_t *logo_len,
                          char *err, size_t errsz)
{
    if (logo_override && logo_override[0]) {
        char e[320] = "";
        if (load_custom_logo(logo_override, logo, logo_len, e, sizeof(e)) != 0) {
            snprintf(err, errsz, "自定义开机 Logo 无效 (%.400s): %s", logo_override, e);
            return -1;
        }
        return 0;
    }
    char path[1024];
    snprintf(path, sizeof(path), "%s/zte-logo.bmp.gz", bootfs);
    *logo = NULL;
    *logo_len = 0;
    if (access(path, R_OK) != 0) return 0;
    gzFile gz = gzopen(path, "rb");
    if (!gz) {
        snprintf(err, errsz, "无法打开 %s: %s", path, strerror(errno));
        return -1;
    }
    size_t cap = 1u << 20;
    size_t len = 0;
    unsigned char *buf = malloc(cap);
    if (!buf) {
        gzclose(gz);
        snprintf(err, errsz, "内存不足，无法读取启动 logo");
        return -1;
    }
    for (;;) {
        if (len == cap) {
            if (cap >= ZTE_LOGO_MAX) {
                snprintf(err, errsz, "启动 logo 解压后过大 (> %u bytes)", ZTE_LOGO_MAX);
                free(buf); gzclose(gz);
                return -1;
            }
            size_t ncap = cap * 2;
            if (ncap > ZTE_LOGO_MAX) ncap = ZTE_LOGO_MAX;
            unsigned char *nb = realloc(buf, ncap);
            if (!nb) {
                snprintf(err, errsz, "内存不足，无法读取启动 logo");
                free(buf); gzclose(gz);
                return -1;
            }
            buf = nb;
            cap = ncap;
        }
        int n = gzread(gz, buf + len, (unsigned)(cap - len));
        if (n < 0) {
            snprintf(err, errsz, "解压 %s 失败", path);
            free(buf); gzclose(gz);
            return -1;
        }
        if (n == 0) break;
        len += (size_t)n;
    }
    gzclose(gz);
    if (len == 0) {
        snprintf(err, errsz, "%s 为空", path);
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

static int build_boot_a(const char *bootfs, const char *logo_override,
                        const char *outpath, char *err, size_t errsz)
{
    char p_image[1024], p_dtb[1024];
    snprintf(p_image, sizeof(p_image), "%s/Image", bootfs);
    snprintf(p_dtb, sizeof(p_dtb), "%s/dtb/rockchip/rk3568-zte-w600e5g.dtb", bootfs);
    unsigned char *kernel = NULL, *ramdisk = NULL, *dtb = NULL;
    unsigned char *logo = NULL, *second = NULL;
    size_t klen = 0, rlen = 0, dlen = 0, llen = 0, slen = 0;
    if (read_whole_file(p_image, &kernel, &klen, err, errsz) != 0) return -1;
    if (load_raw_initrd(bootfs, &ramdisk, &rlen, err, errsz) != 0) { free(kernel); return -1; }
    if (read_whole_file(p_dtb, &dtb, &dlen, err, errsz) != 0) {
        free(kernel); free(ramdisk); return -1;
    }
    if (load_boot_logo(bootfs, logo_override, &logo, &llen, err, errsz) != 0) {
        free(kernel); free(ramdisk); free(dtb); return -1;
    }
    if (logo) {
        if (build_logo_resource(logo, llen, dtb, dlen, &second, &slen, err, errsz) != 0) {
            free(kernel); free(ramdisk); free(dtb); free(logo); return -1;
        }
    }
    const uint32_t page = 2048;
    const uint32_t base = 0x10000000u;
    const uint32_t kernel_addr = base + 0x00008000u;
    const uint32_t ramdisk_addr = base + 0x01000000u;
    const uint32_t tags_addr = base + 0x00000100u;
    const uint64_t dtb_addr = (uint64_t)base + 0x01f00000ull;
    const char *cmdline =
        "root=/dev/mmcblk0p20 rootwait rootfstype=ext4 console=ttyS2,115200 "
        "earlycon consoleblank=0 loglevel=7 cma=256M "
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
    "# Injected by zte-w600e5g-flasher; runs ONLY on the prepared USB/TF card.\n"
    "FLAG=/root/recovery/zte_agent_active\n"
    "BOOTIMG=/root/recovery/boot_a_armbian.img\n"
    "LOG=/run/zte_agent.log\n"
    "DST=/dev/mmcblk0p20\n"
    "BOOT=/dev/mmcblk0p11\n"
    "LOGO=/root/recovery/logo_custom.bmp\n"
    "LOGODEV=/dev/mmcblk0p17\n"
    "BKLOGO=/root/recovery/bk_logo_prev.img\n"
    "say() { printf '%s\\n' \"$*\"; printf '%s\\n' \"$*\" >> \"$LOG\" 2>/dev/null; }\n"
    "SRC=$(findmnt -no SOURCE / 2>/dev/null)\n"
    "if [ \"$SRC\" != \"/dev/sda2\" ]; then\n"
    "    say \"ZTE_AGENT_SKIP root=$SRC\"\n"
    "    rm -f \"$FLAG\"\n"
    "    exit 0\n"
    "fi\n"
    "[ -f \"$FLAG\" ] || { say \"ZTE_AGENT_SKIP no-flag\"; exit 0; }\n"
    "[ -f \"$BOOTIMG\" ] || { say \"ZTE_AGENT_ERROR missing-bootimg\"; exit 1; }\n"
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
    "    [ -b \"$BOOT\" ] || { echo \"missing-$BOOT\"; return 1; }\n"
    "    [ \"$(cat /sys/class/block/mmcblk0p20/partition 2>/dev/null)\" = \"20\" ] || { echo \"unexpected-p20\"; return 1; }\n"
    "    [ \"$(cat /sys/class/block/mmcblk0p11/partition 2>/dev/null)\" = \"11\" ] || { echo \"unexpected-p11\"; return 1; }\n"
    "    findmnt -rn \"$DST\" >/dev/null 2>&1 && { echo \"$DST-mounted\"; return 1; }\n"
    "    findmnt -rn \"$BOOT\" >/dev/null 2>&1 && { echo \"$BOOT-mounted\"; return 1; }\n"
    "    SRC_SZ=$(blockdev --getsize64 \"$SRC\" 2>/dev/null)\n"
    "    DST_SZ=$(blockdev --getsize64 \"$DST\" 2>/dev/null)\n"
    "    P11_SZ=$(blockdev --getsize64 \"$BOOT\" 2>/dev/null)\n"
    "    [ -n \"$SRC_SZ\" ] && [ -n \"$DST_SZ\" ] && [ -n \"$P11_SZ\" ] || { echo \"blockdev-failed\"; return 1; }\n"
    "    [ \"$P11_SZ\" -ge 167772160 ] || { echo \"boot-a-partition-too-small\"; return 1; }\n"
    "    if [ \"$MERGE\" != 1 ]; then [ \"$DST_SZ\" -ge \"$SRC_SZ\" ] || { echo \"p20-smaller-than-rootfs\"; return 1; }; fi\n"
    "    FREE_KB=$(df -Pk / 2>/dev/null | awk 'NR==2{print $4}')\n"
    "    [ -n \"$FREE_KB\" ] || { echo \"not-enough-free-space-for-backup\"; return 1; }\n"
    "    [ \"$FREE_KB\" -ge 307200 ] || { echo \"not-enough-free-space-for-backup\"; return 1; }\n"
    "    if [ -f \"$LOGO\" ]; then\n"
    "        [ -b \"$LOGODEV\" ] || { echo \"missing-$LOGODEV\"; return 1; }\n"
    "        [ \"$(cat /sys/class/block/mmcblk0p17/partition 2>/dev/null)\" = \"17\" ] || { echo \"unexpected-p17\"; return 1; }\n"
    "        findmnt -rn \"$LOGODEV\" >/dev/null 2>&1 && { echo \"$LOGODEV-mounted\"; return 1; }\n"
    "        LOGO_SZ=$(stat -c%s \"$LOGO\" 2>/dev/null)\n"
    "        [ -n \"$LOGO_SZ\" ] && [ \"$LOGO_SZ\" -gt 54 ] && [ \"$LOGO_SZ\" -le 8388608 ] || { echo \"bad-logo-size\"; return 1; }\n"
    "        LOGO_SECS=$(( (LOGO_SZ + 511) / 512 ))\n"
    "        P17_SZ=$(blockdev --getsize64 \"$LOGODEV\" 2>/dev/null)\n"
    "        [ -n \"$P17_SZ\" ] && [ \"$P17_SZ\" -ge $((LOGO_SECS * 1024)) ] || { echo \"logo-partition-too-small\"; return 1; }\n"
    "        [ \"$FREE_KB\" -ge 339968 ] || { echo \"not-enough-free-space-for-logo-backup\"; return 1; }\n"
    "    fi\n"
    "    for c in dd sha256sum e2fsck resize2fs fsfreeze findmnt blockdev stat df head; do command -v \"$c\" >/dev/null 2>&1 || { echo \"missing-tool-$c\"; return 1; }; done\n"
    "    echo \"OK root=$SRC bootimg=167772160 p11=$P11_SZ p20=$DST_SZ rootfs=$SRC_SZ free_kb=$FREE_KB logo=$([ -f \"$LOGO\" ] && echo yes || echo no)\"\n"
    "    return 0\n"
    "}\n"
    "say \"ZTE_AGENT_READY root=$SRC size=$(stat -c%s \"$BOOTIMG\" 2>/dev/null) ver=2\"\n"
    "while IFS= read -r line; do\n"
    "    case \"$line\" in\n"
    "      *ZTE_AGENT_PING*) say \"ZTE_AGENT_PONG\"; ;;\n"
    "      *ZTE_AGENT_CHECK*)\n"
    "        R=$(precheck 2>/dev/null)\n"
    "        if [ \"${R%% *}\" = \"OK\" ]; then say \"ZTE_AGENT_CHECK_OK $R\"; else say \"ZTE_AGENT_CHECK_FAIL reason=${R:-unknown}\"; fi\n"
    "        ;;\n"
    "      *ZTE_LOGO_ONLY_NOW*)\n"
    "        R=$(precheck 2>/dev/null)\n"
    "        if [ \"${R%% *}\" != \"OK\" ]; then say \"ZTE_LOGO_ONLY_FAIL precheck-${R:-unknown}\"; exit 1; fi\n"
    "        if [ ! -f \"$LOGO\" ]; then say \"ZTE_LOGO_ONLY_FAIL no-custom-logo\"; exit 1; fi\n"
    "        say \"ZTE_AGENT_ACK mode=logo\"\n"
    "        say \"ZTE_EMMC_INSTALL_STEP backup_logo\"\n"
    "        dd if=\"$LOGODEV\" of=\"$BKLOGO\" bs=4M conv=fsync status=progress >>\"$LOG\" 2>&1 || { say \"ZTE_LOGO_ONLY_FAIL logo-backup-failed\"; exit 1; }\n"
    "        say \"ZTE_EMMC_INSTALL_STEP write_logo\"\n"
    "        LOGO_SZ=$(stat -c%s \"$LOGO\")\n"
    "        LOGO_SECS=$(( (LOGO_SZ + 511) / 512 ))\n"
    "        dd if=\"$LOGO\" of=\"$LOGODEV\" bs=512 seek=0 conv=notrunc,fsync >>\"$LOG\" 2>&1 || { say \"ZTE_LOGO_ONLY_FAIL logo-write-failed\"; exit 1; }\n"
    "        dd if=\"$LOGO\" of=\"$LOGODEV\" bs=512 seek=$LOGO_SECS conv=notrunc,fsync >>\"$LOG\" 2>&1 || { say \"ZTE_LOGO_ONLY_FAIL logo-write-failed\"; exit 1; }\n"
    "        sync\n"
    "        WANT_LOGO=$(sha256sum \"$LOGO\" | awk '{print $1}')\n"
    "        GOT1=$(dd if=\"$LOGODEV\" bs=512 count=$LOGO_SECS 2>/dev/null | head -c \"$LOGO_SZ\" | sha256sum | awk '{print $1}')\n"
    "        GOT2=$(dd if=\"$LOGODEV\" bs=512 skip=$LOGO_SECS count=$LOGO_SECS 2>/dev/null | head -c \"$LOGO_SZ\" | sha256sum | awk '{print $1}')\n"
    "        [ \"$GOT1\" = \"$WANT_LOGO\" ] && [ \"$GOT2\" = \"$WANT_LOGO\" ] || { say \"ZTE_LOGO_ONLY_FAIL logo-checksum-mismatch\"; exit 1; }\n"
    "        say \"ZTE_LOGO_ONLY_OK logo=$WANT_LOGO\"\n"
    "        sync\n"
    "        ;;\n"
    "      *ZTE_FLASH_EMMC_NOW*|*ZTE_MERGE_EMMC_NOW*)\n"
    "        MERGE=1\n"
    "        R=$(precheck 2>/dev/null)\n"
    "        if [ \"${R%% *}\" != \"OK\" ]; then say \"ZTE_EMMC_INSTALL_FAIL precheck-${R:-unknown}\"; exit 1; fi\n"
    "        say \"ZTE_AGENT_ACK bootimg=$BOOTIMG precheck=$R\"\n"
    "        if [ \"$MERGE\" = 1 ]; then\n"
    "            DST_NOW=$(blockdev --getsize64 \"$DST\" 2>/dev/null)\n"
    "            if [ \"$DST_NOW\" = 28564226048 ]; then\n"
    "                say \"ZTE_EMMC_INSTALL_STEP merge_gpt_already\"\n"
    "            elif [ -b /dev/mmcblk0p19 ]; then\n"
    "                P19_START=$(cat /sys/class/block/mmcblk0p19/start 2>/dev/null)\n"
    "                P19_SECT=$(cat /sys/class/block/mmcblk0p19/size 2>/dev/null)\n"
    "                P20_START=$(cat /sys/class/block/mmcblk0p20/start 2>/dev/null)\n"
    "                P20_SECT=$(cat /sys/class/block/mmcblk0p20/size 2>/dev/null)\n"
    "                if [ \"$P19_START\" != 4831232 ] || [ \"$P19_SECT\" != 10493952 ] || [ \"$P20_START\" != 15325184 ] || [ \"$P20_SECT\" != 45295552 ]; then say \"ZTE_EMMC_INSTALL_FAIL merge-layout-mismatch\"; exit 1; fi\n"
    "                if findmnt -rn /dev/mmcblk0p19 >/dev/null 2>&1 || findmnt -rn /dev/mmcblk0p20 >/dev/null 2>&1; then say \"ZTE_EMMC_INSTALL_FAIL merge-partition-mounted\"; exit 1; fi\n"
    "                command -v sgdisk >/dev/null 2>&1 || { say \"ZTE_EMMC_INSTALL_FAIL merge-missing-sgdisk\"; exit 1; }\n"
    "                say \"ZTE_EMMC_INSTALL_STEP backup_gpt\"\n"
    "                sgdisk --backup=/root/recovery/emmc_gpt_before_merge.bin /dev/mmcblk0 >>\"$LOG\" 2>&1 || { say \"ZTE_EMMC_INSTALL_FAIL merge-backup-failed\"; exit 1; }\n"
    "                [ -s /root/recovery/emmc_gpt_before_merge.bin ] || { say \"ZTE_EMMC_INSTALL_FAIL merge-backup-failed\"; exit 1; }\n"
    "                sgdisk --print /dev/mmcblk0 > /root/recovery/emmc_gpt_before_merge.txt 2>>\"$LOG\" || true\n"
    "                say \"ZTE_EMMC_INSTALL_STEP merge_gpt\"\n"
    "                sgdisk --delete=19 --delete=20 --new=20:4831232:60620735 --typecode=20:8300 --change-name=20:userdata --partition-guid=20:365f0000-0000-424e-8000-347f00002ef2 /dev/mmcblk0 >>\"$LOG\" 2>&1 || { say \"ZTE_EMMC_INSTALL_FAIL merge-sgdisk-failed\"; exit 1; }\n"
    "                sync\n"
    "                blockdev --rereadpt /dev/mmcblk0 >>\"$LOG\" 2>&1 || true\n"
    "                command -v partprobe >/dev/null 2>&1 && partprobe /dev/mmcblk0 >>\"$LOG\" 2>&1 || true\n"
    "                i=0\n"
    "                while [ \"$i\" -lt 10 ]; do\n"
    "                    DST_NOW=$(blockdev --getsize64 \"$DST\" 2>/dev/null)\n"
    "                    [ \"$DST_NOW\" = 28564226048 ] && break\n"
    "                    sleep 1; i=$((i+1))\n"
    "                done\n"
    "                [ \"$DST_NOW\" = 28564226048 ] || { say \"ZTE_EMMC_INSTALL_FAIL merge-reread-failed\"; exit 1; }\n"
    "            else\n"
    "                say \"ZTE_EMMC_INSTALL_FAIL merge-layout-mismatch\"; exit 1\n"
    "            fi\n"
    "            R=$(precheck 2>/dev/null)\n"
    "            [ \"${R%% *}\" = \"OK\" ] || { say \"ZTE_EMMC_INSTALL_FAIL post-merge-${R:-unknown}\"; exit 1; }\n"
    "        fi\n"
    "        say \"ZTE_AUTO_INSTALL: start root=$SRC\"\n"
    "        rm -f /etc/systemd/system/serial-getty@ttyS2.service\n"
    "        rm -f /etc/systemd/system/multi-user.target.wants/zte-serial-agent.service\n"
    "        rm -f /etc/systemd/system/zte-serial-agent.service\n"
    "        rm -f \"$FLAG\"\n"
    "        sed -i '/[[:space:]]\\/boot[[:space:]]/d' /etc/fstab 2>/dev/null || true\n"
    "        mkdir -p /root/recovery\n"
    "        say \"ZTE_EMMC_INSTALL_STEP backup_boot_a\"\n"
    "        dd if=\"$BOOT\" of=/root/recovery/bk_boot_a_prev.img bs=4M conv=fsync status=progress >>\"$LOG\" 2>&1 || { say \"ZTE_EMMC_INSTALL_FAIL boot-a-backup-failed\"; exit 1; }\n"
    "        if [ -f \"$LOGO\" ]; then\n"
    "            say \"ZTE_EMMC_INSTALL_STEP backup_logo\"\n"
    "            dd if=\"$LOGODEV\" of=\"$BKLOGO\" bs=4M conv=fsync status=progress >>\"$LOG\" 2>&1 || { say \"ZTE_EMMC_INSTALL_FAIL logo-backup-failed\"; exit 1; }\n"
    "        fi\n"
    "        say \"ZTE_EMMC_INSTALL_STEP copy_rootfs\"\n"
    "        sync\n"
    "        # fsfreeze blocks journald/rootfs writers for the whole copy; the TF\n"
    "        # boot has hung_task_panic=1 (30 s), which would panic mid-install.\n"
    "        echo 0 > /proc/sys/kernel/hung_task_panic 2>/dev/null || true\n"
    "        echo 0 > /proc/sys/kernel/hung_task_timeout_secs 2>/dev/null || true\n"
    "        echo 0 > /proc/sys/kernel/softlockup_panic 2>/dev/null || true\n"
    "        echo 0 > /proc/sys/kernel/hardlockup_panic 2>/dev/null || true\n"
    "        fsfreeze -f / || { say \"ZTE_EMMC_INSTALL_FAIL fsfreeze-failed\"; exit 1; }\n"
    "        dd if=\"$SRC\" of=\"$DST\" bs=4M conv=fsync status=progress >>\"$LOG\" 2>&1\n"
    "        rc=$?\n"
    "        fsfreeze -u / >/dev/null 2>&1 || true\n"
    "        [ \"$rc\" -eq 0 ] || { say \"ZTE_EMMC_INSTALL_FAIL rootfs-copy-failed-rc=$rc\"; exit 1; }\n"
    "        sync\n"
    "        say \"ZTE_EMMC_INSTALL_STEP resize\"\n"
    "        rc=0\n"
    "        e2fsck -f -y \"$DST\" >>\"$LOG\" 2>&1 || rc=$?\n"
    "        [ \"$rc\" -le 1 ] || { say \"ZTE_EMMC_INSTALL_FAIL e2fsck-rc=$rc\"; exit 1; }\n"
    "        resize2fs \"$DST\" >>\"$LOG\" 2>&1 || { say \"ZTE_EMMC_INSTALL_FAIL resize2fs-failed\"; exit 1; }\n"
    "        rc=0\n"
    "        e2fsck -f -y \"$DST\" >>\"$LOG\" 2>&1 || rc=$?\n"
    "        [ \"$rc\" -le 1 ] || { say \"ZTE_EMMC_INSTALL_FAIL post-resize-e2fsck-rc=$rc\"; exit 1; }\n"
    "        say \"ZTE_EMMC_INSTALL_STEP write_boot_a\"\n"
    "        dd if=\"$BOOTIMG\" of=\"$BOOT\" bs=4M conv=fsync status=progress >>\"$LOG\" 2>&1 || { say \"ZTE_EMMC_INSTALL_FAIL boot-a-write-failed\"; exit 1; }\n"
    "        sync\n"
    "        WANT=$(sha256sum \"$BOOTIMG\" | awk '{print $1}')\n"
    "        ACTUAL=$(sha256sum \"$BOOT\" | awk '{print $1}')\n"
    "        [ \"$ACTUAL\" = \"$WANT\" ] || { say \"ZTE_EMMC_INSTALL_FAIL boot-a-checksum-mismatch\"; exit 1; }\n"
    "        say \"ZTE_EMMC_INSTALL_STEP write_logo\"\n"
    "        if [ -f \"$LOGO\" ]; then\n"
    "            LOGO_SZ=$(stat -c%s \"$LOGO\")\n"
    "            LOGO_SECS=$(( (LOGO_SZ + 511) / 512 ))\n"
    "            dd if=\"$LOGO\" of=\"$LOGODEV\" bs=512 seek=0 conv=notrunc,fsync >>\"$LOG\" 2>&1 || { say \"ZTE_EMMC_INSTALL_FAIL logo-write-failed\"; exit 1; }\n"
    "            dd if=\"$LOGO\" of=\"$LOGODEV\" bs=512 seek=$LOGO_SECS conv=notrunc,fsync >>\"$LOG\" 2>&1 || { say \"ZTE_EMMC_INSTALL_FAIL logo-write-failed\"; exit 1; }\n"
    "            sync\n"
    "            WANT_LOGO=$(sha256sum \"$LOGO\" | awk '{print $1}')\n"
    "            GOT1=$(dd if=\"$LOGODEV\" bs=512 count=$LOGO_SECS 2>/dev/null | head -c \"$LOGO_SZ\" | sha256sum | awk '{print $1}')\n"
    "            GOT2=$(dd if=\"$LOGODEV\" bs=512 skip=$LOGO_SECS count=$LOGO_SECS 2>/dev/null | head -c \"$LOGO_SZ\" | sha256sum | awk '{print $1}')\n"
    "            [ \"$GOT1\" = \"$WANT_LOGO\" ] && [ \"$GOT2\" = \"$WANT_LOGO\" ] || { say \"ZTE_EMMC_INSTALL_FAIL logo-checksum-mismatch\"; exit 1; }\n"
    "        fi\n"
    "        say \"ZTE_EMMC_INSTALL_OK boot_a=$ACTUAL logo=$([ -f \"$LOGO\" ] && echo updated || echo untouched)\"\n"
    "        sync\n"
    "        sleep 1\n"
    "        echo b > /proc/sysrq-trigger 2>/dev/null || /usr/sbin/reboot -f 2>/dev/null || /sbin/reboot -f 2>/dev/null || reboot\n"
    "        exit 0\n"
    "        ;;\n"
    "    esac\n"
    "done\n";

static const char *AGENT_UNIT =
"[Unit]\n"
"Description=ZTE W600E5G USB/TF serial flash agent (card only)\n"
"After=local-fs.target systemd-udevd.service\n"
"Before=display-manager.service\n"
"Conflicts=serial-getty@ttyS2.service\n"
"ConditionPathExists=/root/recovery/zte_agent_active\n"
"\n"
"[Service]\n"
"Type=simple\n"
"ExecStart=/usr/local/bin/zte-serial-agent.sh\n"
"StandardInput=tty\n"
"StandardOutput=tty\n"
"StandardError=tty\n"
"TTYPath=/dev/ttyS2\n"
"TTYReset=no\n"
"TTYVHangup=no\n"
"TTYVTDisallocate=no\n"
"TimeoutStartSec=0\n"
"\n"
"[Install]\n"
"WantedBy=multi-user.target\n";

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
                     "开机 Logo 必须是 1920×1080、24 位未压缩 BMP（BI_RGB）。\n"
                     "可用 GIMP 导出，或命令转换：\n"
                     "  convert 原图.png -resize 1920x1080! -type TrueColor BMP3:logo.bmp\n\n"
                     "请重新选择；本次没有修改任何 boot_a / eMMC。",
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
        wlogf(st, "已选择自定义开机 Logo: %s（1920×1080 24位 BMP，下一次准备卡/刷机写入 boot_a）", full);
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
    snprintf(tmpdir, 64, "/tmp/zte-w600e5g-flasher-XXXXXX");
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
    snprintf(p, sizeof(p), "%s/dtb/rockchip/rk3568-zte-w600e5g.dtb", bootfs);
    if (access(p, R_OK) != 0) { snprintf(err, errsz, "卡 bootfs 缺少 rk3568-zte-w600e5g.dtb"); return -1; }
    snprintf(p, sizeof(p), "%s/etc/armbian-release", rootfs);
    if (access(p, R_OK) != 0) { snprintf(err, errsz, "卡 rootfs 缺少 /etc/armbian-release，可能不是有效 Armbian 镜像"); return -1; }
    unsigned char *buf = NULL; size_t len = 0;
    if (read_whole_file(p, &buf, &len, err, errsz) != 0) return -1;
    int ok = memmem(buf, len, "BOARD=zte-w600e5g", 17) != NULL;
    free(buf);
    if (!ok) { snprintf(err, errsz, "卡内 Armbian 不是 zte-w600e5g 板级镜像"); return -1; }
    return 0;
}

static int write_agent_files(const char *rootdir, char *err, size_t errsz)
{
    char p[1200];
    snprintf(p, sizeof(p), "%s/usr/local/bin", rootdir);
    if (mkdir_p(p, 0755) != 0) { snprintf(err, errsz, "mkdir %.200s: %.200s", p, strerror(errno)); return -1; }
    snprintf(p, sizeof(p), "%s/usr/local/bin/zte-serial-agent.sh", rootdir);
    if (write_file_mode(p, AGENT_SCRIPT, strlen(AGENT_SCRIPT), 0755) != 0) {
        snprintf(err, errsz, "写入串口代理脚本失败: %.200s", strerror(errno)); return -1;
    }
    const char *old_files[] = {
        "/root/recovery/auto_emmc_install",
        "/etc/systemd/system/zte-auto-emmc-install.service",
        "/etc/systemd/system/multi-user.target.wants/zte-auto-emmc-install.service",
        "/usr/local/bin/zte-auto-emmc-install.sh",
        NULL
    };
    for (int i = 0; old_files[i]; i++) {
        char op[1200];
        snprintf(op, sizeof(op), "%s%s", rootdir, old_files[i]);
        unlink(op);
    }
    snprintf(p, sizeof(p), "%s/etc/systemd/system", rootdir);
    if (mkdir_p(p, 0755) != 0) { snprintf(err, errsz, "mkdir %.200s: %.200s", p, strerror(errno)); return -1; }
    snprintf(p, sizeof(p), "%s/etc/systemd/system/zte-serial-agent.service", rootdir);
    if (write_file_mode(p, AGENT_UNIT, strlen(AGENT_UNIT), 0644) != 0) {
        snprintf(err, errsz, "写入串口代理 unit 失败: %.200s", strerror(errno)); return -1;
    }
    snprintf(p, sizeof(p), "%s/etc/systemd/system/multi-user.target.wants", rootdir);
    if (mkdir_p(p, 0755) != 0) { snprintf(err, errsz, "mkdir %.200s: %.200s", p, strerror(errno)); return -1; }
    snprintf(p, sizeof(p), "%s/etc/systemd/system/multi-user.target.wants/zte-serial-agent.service", rootdir);
    unlink(p);
    if (symlink("/etc/systemd/system/zte-serial-agent.service", p) != 0) {
        snprintf(err, errsz, "创建串口代理 symlink 失败: %.200s", strerror(errno)); return -1;
    }
    snprintf(p, sizeof(p), "%s/etc/systemd/system/serial-getty@ttyS2.service", rootdir);
    unlink(p);
    if (symlink("/dev/null", p) != 0) {
        snprintf(err, errsz, "mask serial-getty@ttyS2 失败: %.200s", strerror(errno)); return -1;
    }
    /* Also mask the template: systemd may instantiate a getty for the
     * console via serial-getty@ttyS2.service generated from the template. */
    snprintf(p, sizeof(p), "%s/etc/systemd/system/serial-getty@.service", rootdir);
    unlink(p);
    if (symlink("/dev/null", p) != 0) {
        snprintf(err, errsz, "mask serial-getty@ 模板失败: %.200s", strerror(errno)); return -1;
    }
    /* Fix vendor 6.1 input_leds Oops on cards prepared with older images. */
    snprintf(p, sizeof(p), "%s/etc/modprobe.d", rootdir);
    mkdir_p(p, 0755);
    snprintf(p, sizeof(p), "%s/etc/modprobe.d/99-zte-disable-input-leds.conf", rootdir);
    static const char *no_input_leds =
        "# ZTE W600E5G: input_leds races with VT kbd LED triggers on vendor 6.1\n"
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
    snprintf(p, sizeof(p), "%s/root/recovery/zte_agent_active", rootdir);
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
    int saw_getty_ttyS2;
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
    if (strstr(line, "ZTE_AGENT_READY")) s->saw_agent_ready = 1;
    if (strstr(line, "Serial Getty on ttyS2") || strstr(line, "ttyS2 login:")) {
        if (!s->saw_getty_ttyS2) s->getty_ms = now_ms();
        s->saw_getty_ttyS2 = 1;
    }
    if (strstr(line, "ZTE_AGENT_CHECK_OK")) {
        s->saw_check_ok = 1;
        snprintf(s->check_info, sizeof(s->check_info), "%.280s", line);
    }
    if (strstr(line, "ZTE_AGENT_CHECK_FAIL")) {
        s->saw_check_fail = 1;
        snprintf(s->check_fail, sizeof(s->check_fail), "%.180s", line);
    }
    if (strstr(line, "Kernel panic") || strstr(line, "hung_task: blocked tasks"))
        s->saw_kernel_panic = 1;
    if (strstr(line, "ZTE_AGENT_PONG")) s->saw_agent_pong = 1;
    if (strstr(line, "ZTE_AGENT_ACK")) s->saw_agent_ack = 1;
    if (strstr(line, "ZTE_EMMC_INSTALL_STEP ")) {
        const char *p = strstr(line, "ZTE_EMMC_INSTALL_STEP ") + 22;
        snprintf(s->step, sizeof(s->step), "%s", p);
        char *sp = s->step;
        while (*sp && !isspace((unsigned char)*sp)) sp++;
        *sp = 0;
        s->step_flag = 1;
    }
    if (strstr(line, "ZTE_EMMC_INSTALL_OK")) s->saw_ok = 1;
    if (strstr(line, "ZTE_EMMC_INSTALL_FAIL")) {
        s->saw_fail = 1;
        snprintf(s->fail_msg, sizeof(s->fail_msg), "%s", line);
    }
    if (strstr(line, "ZTE_LOGO_ONLY_OK")) s->saw_logo_ok = 1;
    if (strstr(line, "ZTE_LOGO_ONLY_FAIL")) {
        snprintf(s->logo_fail, sizeof(s->logo_fail), "%s", line);
    }
    if (strstr(line, "Kernel command line:") && strstr(line, "root=/dev/mmcblk0p20"))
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
    cfsetispeed(&tio, B115200);
    cfsetospeed(&tio, B115200);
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

static int prepare_card_mounts(AppState *st, const char *dev, int inject,
                               const char *logo_override,
                               char *err, size_t errsz)
{
    char tmpdir[64] = "", bootdir[128] = "", rootdir[128] = "";
    if (mount_card(dev, tmpdir, bootdir, rootdir, err, errsz) != 0) return -1;
    int rc = 0;
    if (verify_card_image(bootdir, rootdir, err, errsz) != 0) { rc = -1; goto out; }
    char bootimg[1200];
    snprintf(bootimg, sizeof(bootimg), "%s/root/recovery/boot_a_armbian.img", rootdir);
    char rrec[1200];
    snprintf(rrec, sizeof(rrec), "%s/root/recovery", rootdir);
    if (mkdir_p(rrec, 0700) != 0) {
        snprintf(err, errsz, "无法创建卡内 /root/recovery: %.200s", strerror(errno));
        rc = -1; goto out;
    }
    /* The vendor U-Boot actually displays the logo from eMMC partition p17
     * ("logo"), which stores two back-to-back BMPs (logo.bmp + logo_kernel.bmp
     * aligned to 512 bytes).  Store the validated custom BMP in the card
     * rootfs; the agent copies it into p17 during step 4 (with a backup). */
    char logofile[1200];
    snprintf(logofile, sizeof(logofile), "%s/root/recovery/logo_custom.bmp", rootdir);
    unlink(logofile);
    if (logo_override && logo_override[0]) {
        unsigned char *lb = NULL; size_t llen = 0; char le[320] = "";
        if (load_custom_logo(logo_override, &lb, &llen, le, sizeof(le)) != 0) {
            snprintf(err, errsz, "自定义开机 Logo 无效 (%s): %s", logo_override, le);
            rc = -1; goto out;
        }
        if (write_file_mode(logofile, (const char *)lb, llen, 0600) != 0) {
            snprintf(err, errsz, "写入卡内自定义开机 Logo 失败: %.200s", strerror(errno));
            free(lb); rc = -1; goto out;
        }
        free(lb);
        wlogf(st, "已把自定义开机 Logo 放入卡内 /root/recovery/logo_custom.bmp（第4步写入 eMMC logo 分区 p17）");
    } else {
        wlogf(st, "使用默认天翼云开机 Logo（不修改 eMMC logo 分区 p17）");
    }
    if (logo_override && logo_override[0])
        set_status(st, "正在构建 eMMC boot_a（含自定义开机 Logo）...");
    else
        set_status(st, "正在构建 eMMC boot_a（Android boot v2，C 实现）...");
    if (build_boot_a(bootdir, logo_override, bootimg, err, errsz) != 0) { rc = -1; goto out; }
    if (logo_override && logo_override[0])
        wlogf(st, "已生成 boot_a（160 MiB，raw gzip initrd + DTB + 自定义开机 Logo: %s）", logo_override);
    else
        wlogf(st, "已生成 boot_a（160 MiB，raw gzip initrd + DTB + 默认天翼云开机 Logo）");
    if (inject) {
        if (write_agent_files(rootdir, err, errsz) != 0) { rc = -1; goto out; }
        wlogf(st, "已注入一次性串口代理（等“写入笔记本 eMMC”按钮触发，不会自动刷 eMMC）");
    }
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
    wlogf(st, "写入并准备完成；现在可将卡插入笔记本，用“一键引导到 U 盘启动”");
    done_worker(st, "U 盘/TF 卡写入并准备完成（未写笔记本 eMMC）");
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
    done_worker(st, "已刷好的卡准备完成（注入串口代理，未写笔记本 eMMC）");
    return 0;
}

static int ttl_boot_usb(AppState *st, const char *serial_path)
{
    char err[512] = "";
    Serial ser;
    if (serial_open(serial_path, st, &ser, err, sizeof(err)) != 0) {
        fail_worker(st, "%s", err); return -1;
    }
    set_agent(st, 0, "未就绪");
    set_step(st, "TTL 引导到 U 盘");
    set_status(st, "请先将刷好的 U 盘/TF 卡插入笔记本并接好 TTL；现在按笔记本电源键，程序正在发送 Ctrl+C...");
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
        fail_worker(st, "TTL 超时：未检测到 U-Boot => 提示符。检查 U 盘/TF、TTL 接线/端口和电源键操作");
        return -1;
    }
    char tail[240];
    wlogf(st, "TTL: 已进入 U-Boot => 提示符，等待 Ctrl+C 缓冲清空...");
    /* Drain the queued Ctrl+C interrupts and get a clean prompt before any
     * command is sent. */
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

    int ok_storage = 0;
    for (int attempt = 1; attempt <= 3 && !ok_storage; attempt++) {
        serial_clear(&ser);
        serial_send_cmd(&ser, "usb reset");
        if (serial_wait_prompt(&ser, st, 30000) != 0) {
            serial_tail(&ser, tail, sizeof(tail));
            close(ser.fd);
            fail_worker(st, "U-Boot usb reset 后未返回 =>（最后输出: %.160s）", tail);
            return -1;
        }
        usleep(120 * 1000);
        serial_clear(&ser);
        serial_send_cmd(&ser, "usb storage");
        if (serial_wait_prompt(&ser, st, 15000) != 0) {
            serial_tail(&ser, tail, sizeof(tail));
            close(ser.fd);
            fail_worker(st, "U-Boot usb storage 超时未返回 =>（最后输出: %.160s）", tail);
            return -1;
        }
        if (serial_contains(&ser, "0 Storage Device(s) found")) {
            wlogf(st, "TTL: usb storage 第 %d 次未发现 U 盘/TF（0 Storage Device(s) found）", attempt);
            set_status(st, "未发现 U 盘/TF，重试 USB 枚举（检查读卡器是否插紧）...");
            usleep(800 * 1000);
            continue;
        }
        /* `usb reset` prints "N Storage Device(s) found"; `usb storage` itself
         * only lists "Device 0: ..." when the device is present. Accept either. */
        if (serial_contains(&ser, "Device 0:") ||
            serial_contains(&ser, "Storage Device(s) found")) {
            ok_storage = 1;
            break;
        }
        serial_tail(&ser, tail, sizeof(tail));
        wlogf(st, "TTL: usb storage 第 %d 次无存储设备输出（最后: %.140s）", attempt, tail);
        set_status(st, "未发现 U 盘/TF，重试 USB 枚举...");
        usleep(500 * 1000);
    }
    if (!ok_storage) {
        close(ser.fd);
        fail_worker(st, "U-Boot 未发现 U 盘/TF 存储设备。请断电，把读卡器插紧到可用的 USB-A 口后重试");
        return -1;
    }
    wlogf(st, "TTL: usb storage 已发现 U 盘/TF");
    set_progress(st, 300);

    const char *cmds[] = {
        "fatload usb 0:1 0x280000 Image",
        "fatload usb 0:1 0xa200000 uInitrd",
        "fatload usb 0:1 0xa100000 dtb/rockchip/rk3568-zte-w600e5g.dtb"
    };
    for (int i = 0; i < 3; i++) {
        set_status(st, "TTL: %s", cmds[i]);
        usleep(120 * 1000);
        serial_clear(&ser);
        serial_send_cmd(&ser, cmds[i]);
        int good = 0;
        long long fat_start = now_ms();
        long long next_fat_log = fat_start + 5000;
        while (now_ms() - fat_start < 120000) {
            serial_poll(&ser, 80);
            if (serial_contains(&ser, "bytes read")) { good = 1; break; }
            if (serial_contains(&ser, "File not found") ||
                serial_contains(&ser, "Unable to read file") ||
                serial_contains(&ser, "** Unable") ||
                serial_contains(&ser, "** Bad") ||
                serial_contains(&ser, "Bad device") ||
                serial_contains(&ser, "Invalid partition") ||
                serial_contains(&ser, "Wrong partition") ||
                serial_contains(&ser, "Unrecognized filesystem") ||
                serial_contains(&ser, "Failed to load") ||
                serial_contains(&ser, "Unknown command")) {
                serial_tail(&ser, tail, sizeof(tail));
                close(ser.fd);
                fail_worker(st, "U-Boot fatload 失败: %.200s（最后输出: %.160s）", cmds[i], tail);
                return -1;
            }
            if (serial_contains(&ser, "=>")) {
                serial_tail(&ser, tail, sizeof(tail));
                close(ser.fd);
                fail_worker(st, "U-Boot fatload 失败（已返回提示符，无 bytes read）: %.200s（最后输出: %.160s）",
                            cmds[i], tail);
                return -1;
            }
            if (now_ms() >= next_fat_log) {
                wlogf(st, "TTL: 等待 %.120s 完成（%lld 秒）...", cmds[i],
                      (now_ms() - fat_start) / 1000);
                next_fat_log += 5000;
            }
        }
        if (!good) {
            serial_tail(&ser, tail, sizeof(tail));
            close(ser.fd);
            fail_worker(st, "U-Boot fatload 超时(120 秒): %.200s（最后输出: %.160s）", cmds[i], tail);
            return -1;
        }
        if (serial_wait_prompt(&ser, st, 8000) != 0) {
            serial_tail(&ser, tail, sizeof(tail));
            close(ser.fd);
            fail_worker(st, "U-Boot fatload 完成但未返回提示符: %.200s（最后输出: %.160s）", cmds[i], tail);
            return -1;
        }
        wlogf(st, "TTL: %.200s -> OK", cmds[i]);
        usleep(120 * 1000);
    }

    set_status(st, "TTL: 启动 U 盘/TF 系统...");
    serial_clear(&ser);
    serial_send_cmd(&ser,
        "setenv bootargs \"root=/dev/sda2 rootwait rootfstype=ext4 "
        "console=ttyS2,115200 earlycon consoleblank=0 loglevel=7 cma=256M "
        "panic=20 softlockup_panic=1 softlockup_all_cpu_backtrace=1 "
        "hardlockup_all_cpu_backtrace=1 hung_task_panic=1 "
        "rcupdate.rcu_cpu_stall_timeout=30 sysrq_always_enabled\"");
    if (serial_wait_prompt(&ser, st, 5000) != 0) {
        serial_tail(&ser, tail, sizeof(tail));
        close(ser.fd);
        fail_worker(st, "U-Boot setenv 后未返回 =>（最后输出: %.160s）", tail);
        return -1;
    }
    usleep(100 * 1000);
    serial_clear(&ser);
    serial_send_cmd(&ser, "booti 0x280000 0xa200000 0xa100000");
    set_progress(st, 400);
    wlogf(st, "TTL: booti 已发送，等待 U 盘系统启动和串口代理就绪...");
    set_status(st, "等待 U 盘系统启动（首次启动可能需要几十秒）...");

    int ready = 0;
    long long boot_start = now_ms();
    long long next_boot_log = boot_start + 10000;
    while (now_ms() - boot_start < 180000) {
        serial_poll(&ser, 200);
        if (ser.saw_agent_ready) { ready = 1; break; }
        if (ser.saw_getty_ttyS2 && !ser.saw_agent_ready &&
            now_ms() - ser.getty_ms > 3000) {
            close(ser.fd);
            fail_worker(st, "U盘系统已经启动，但串口代理没有运行：ttyS2 被 Serial Getty 占用。说明这张卡没有经过本程序准备（或用了旧版本准备）。请关机，在电脑上先点第 2 步“仅准备已刷好的卡（不重写）”（会注入串口代理并屏蔽 ttyS2 登录），再重新引导。");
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
        fail_worker(st, "U 盘已发送引导，但 180 秒内未检测到串口代理。请查看屏幕确认系统已启动；若已启动可再点“写入笔记本 eMMC”尝试");
        return -1;
    }
    close(ser.fd);
    set_agent(st, 1, "就绪（U 盘系统已启动）");
    wlogf(st, "TTL: 检测到 ZTE_AGENT_READY，U 盘系统已启动，串口代理就绪");
    done_worker(st, "已引导到 U 盘系统，串口代理就绪。请先验证系统；准备好后再点“写入笔记本 eMMC”");
    return 0;
}

static const char *emmc_fail_hint(const char *msg)
{
    if (!msg) return "检查 /tmp/zte-w600e5g-flasher.log";
    if (strstr(msg, "precheck-root-on-emmc"))
        return "笔记本当前系统运行在 eMMC 上，不是从 U 盘/TF 启动；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "merge-layout-mismatch"))
        return "eMMC 的 p19/p20 布局与本工具预期不一致（不是标准 5G super + 21.6G p20，也不是已合并的 26.6G p20）；没有修改 GPT，也没有写 rootfs/boot_a。请核对 GPT，必要时用原 GPT 备份恢复后再试。";
    if (strstr(msg, "merge-partition-mounted"))
        return "eMMC 的 p19 或 p20 正在被挂载，无法安全合并；已拒绝写入，未修改 GPT/rootfs。请先卸载后再试。";
    if (strstr(msg, "merge-missing-sgdisk"))
        return "卡内系统缺少 sgdisk 工具，无法合并 GPT；未修改 GPT/rootfs/boot_a。请重新准备一张带 gdisk 的卡（Armbian 镜像一般已包含）再试。";
    if (strstr(msg, "merge-backup-failed"))
        return "备份 eMMC 原 GPT 失败；未修改 GPT/rootfs/boot_a。请检查卡内 /root/recovery 写权限和剩余空间后重试。";
    if (strstr(msg, "merge-sgdisk-failed"))
        return "写入合并 GPT 失败；原 GPT 备份在卡内 /root/recovery/emmc_gpt_before_merge.bin，未写 rootfs/boot_a。请在卡系统里执行 sgdisk --load-backup=/root/recovery/emmc_gpt_before_merge.bin /dev/mmcblk0 恢复原分区表后重试。";
    if (strstr(msg, "merge-reread-failed"))
        return "GPT 已合并，但内核尚未刷新新的 p20 大小；未写 rootfs/boot_a。请断电重启进入 TF 卡系统后，改点“写入笔记本 eMMC”继续（代理会自动跳过 GPT 合并）。";
    if (strstr(msg, "post-merge-"))
        return "GPT 已合并，但合并后的预检未通过；未写 rootfs/boot_a。请断电重启进入 TF 卡系统，改点“写入笔记本 eMMC”继续排查/写入。";
    if (strstr(msg, "precheck-root-not-usb"))
        return "当前根文件系统不是 USB/TF 设备；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "bad-logo-size") || strstr(msg, "logo-partition-too-small") ||
        strstr(msg, "unexpected-p17") || strstr(msg, "mmcblk0p17") ||
        strstr(msg, "not-enough-free-space-for-logo-backup"))
        return "自定义开机 Logo 或 eMMC logo 分区 (p17) 预检失败；未写入任何 eMMC 数据。请重新执行第2步“仅准备已刷好的卡”（确认选了有效的 1920×1080 BMP），再引导卡系统后重试第4步。";
    if (strstr(msg, "precheck-missing-") || strstr(msg, "missing-/dev/mmcblk"))
        return "eMMC 目标分区不存在或编号不符；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "unexpected-p20") || strstr(msg, "unexpected-p11"))
        return "eMMC 分区编号与预期不符；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "mounted"))
        return "目标 eMMC 分区正在被挂载；已拒绝写入。请先卸载后再试。";
    if (strstr(msg, "bad-bootimg"))
        return "卡内 boot_a 文件缺失或大小不是 160MiB；已拒绝写入。请重新执行第2步准备卡。";
    if (strstr(msg, "boot-a-partition-too-small"))
        return "eMMC 的 boot_a 分区小于 160MiB，无法安全写入；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "p20-smaller-than-rootfs"))
        return "eMMC 的 p20 分区小于 U 盘 rootfs；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "not-enough-free-space-for-backup"))
        return "U 盘/TF 根分区剩余空间不足 300MB，无法备份原 boot_a；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "no-agent-flag"))
        return "卡内一次性代理标记不存在；已拒绝写入。请重新执行第2步准备卡。";
    if (strstr(msg, "blockdev-failed") || strstr(msg, "missing-tool-"))
        return "卡内系统缺少工具或无法读取块设备大小；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "root-on-emmc"))
        return "当前系统运行在 eMMC 上，不是 U 盘/TF 系统；已拒绝写入，eMMC 未被修改。";
    if (strstr(msg, "fsfreeze-failed"))
        return "冻结 U 盘根文件系统失败；未复制 rootfs，eMMC 未被修改。";
    if (strstr(msg, "rootfs-copy-failed"))
        return "复制 rootfs 到 eMMC p20 失败；boot_a 尚未写入（原厂启动分区未被改）。请勿断电，先看日志。";
    if (strstr(msg, "e2fsck") || strstr(msg, "resize2fs"))
        return "eMMC p20 文件系统检查/扩容失败；boot_a 尚未写入（原厂启动分区未被改）。请勿断电，先看日志。";
    if (strstr(msg, "boot-a-write-failed") || strstr(msg, "boot-a-checksum-mismatch"))
        return "写入或校验 eMMC boot_a 失败；rootfs 已复制到 p20，但 boot_a 可能未更新。请勿断电，把日志发给维护者。";
    if (strstr(msg, "logo-backup-failed"))
        return "备份 eMMC logo 分区 (p17) 失败；还没有写入新 Logo，原 Logo 保留，系统仍可从 eMMC 启动。请检查卡剩余空间/连接后重新准备卡再试。";
    if (strstr(msg, "logo-write-failed") || strstr(msg, "logo-checksum-mismatch"))
        return "写入或校验 eMMC logo 分区 (p17) 失败；boot_a/rootfs 已写入，系统仍可从 eMMC 启动（开机 Logo 可能还是旧的）。原 logo 分区备份在卡内 /root/recovery/bk_logo_prev.img；请重新准备卡后重试第4步。";
    if (strstr(msg, "boot-a-backup-failed"))
        return "备份原 boot_a 失败；尚未写入任何 eMMC 数据。";
    return "检查 /tmp/zte-w600e5g-flasher.log 获取代理详细日志。";
}

static int emmc_flash(AppState *st, const char *serial_path)
{
    char err[512] = "";
    Serial ser;
    if (serial_open(serial_path, st, &ser, err, sizeof(err)) != 0) {
        fail_worker(st, "%s", err); return -1;
    }
    set_step(st, "写入笔记本 eMMC");
    set_status(st, "正在通过 TTL 检查 U 盘串口代理...");
    set_progress(st, 50);
    serial_clear(&ser);
    serial_send_line(&ser, "ZTE_AGENT_PING");
    int got_pong = 0;
    long long ping_start = now_ms();
    while (now_ms() - ping_start < 8000) {
        serial_poll(&ser, 100);
        if (ser.saw_agent_pong) { got_pong = 1; break; }
    }
    if (!got_pong) {
        close(ser.fd);
        fail_worker(st, "未检测到 U 盘串口代理：请先点“一键引导到 U 盘启动”，等待系统启动后再试（不接受未准备的卡）");
        return -1;
    }
    wlogf(st, "TTL 串口握手成功（内部标记 PONG；非网络 ping，不需要联网）");
    set_progress(st, 80);
    set_status(st, "预检中：检查卡内 boot_a、eMMC 分区/挂载/容量/剩余空间...");
    serial_clear(&ser);
    serial_send_line(&ser, "ZTE_AGENT_CHECK");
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
    set_agent(st, 1, "预检通过（写入时如 p19 存在会自动合并到 26.6GiB p20）");
    set_progress(st, 120);
    set_status(st, "预检通过（卡/分区/空间正常），发送写入 eMMC 指令（若 p19 存在，先备份 GPT 并自动合并 p19+p20，再写 boot_a + p20）...");
    char token[128];
    snprintf(token, sizeof(token), "%s %ld",
             is_merge_btn ? "ZTE_MERGE_EMMC_NOW" : "ZTE_FLASH_EMMC_NOW",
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
            } else if (strcmp(ser.step, "merge_gpt") == 0) {
                set_progress(st, 230);
                set_status(st, "合并 p19+p20 为新的 p20（26.6GiB），不修改 uboot/misc...");
            } else if (strcmp(ser.step, "merge_gpt_already") == 0) {
                set_progress(st, 230);
                set_status(st, "检测到 p19/p20 已合并，跳过 GPT 修改，继续复制 rootfs...");
            } else if (strcmp(ser.step, "backup_boot_a") == 0) {
                set_progress(st, 250);
                set_status(st, "备份 eMMC boot_a...");
            } else if (strcmp(ser.step, "backup_logo") == 0) {
                set_progress(st, 265);
                set_status(st, "备份 eMMC logo 分区 p17（32MB，自定义 Logo 用）...");
            } else if (strcmp(ser.step, "copy_rootfs") == 0) {
                set_progress(st, 300);
                set_status(st, "复制 rootfs 到 eMMC p20（约 14GB；USB2/慢速卡可能需要 10~25 分钟，请勿断电/拔卡）...");
            } else if (strcmp(ser.step, "resize") == 0) {
                set_progress(st, 550);
                set_status(st, "e2fsck + resize2fs p20...");
            } else if (strcmp(ser.step, "write_boot_a") == 0) {
                set_progress(st, 800);
                set_status(st, "写入并校验 eMMC boot_a...");
            } else if (strcmp(ser.step, "write_logo") == 0) {
                set_progress(st, 860);
                set_status(st, "写入并校验 eMMC logo 分区 p17（两份自定义 BMP）...");
            }
        }
        if (ser.saw_ok && !ok_seen) {
            ok_seen = 1;
            ok_time = now_ms();
            set_progress(st, 900);
            set_status(st, "eMMC 安装完成，等待自动重启到 eMMC...");
            wlogf(st, "TTL: 收到 ZTE_EMMC_INSTALL_OK，等待重启到 eMMC");
        }
        if (ok_seen && ser.saw_emmc_cmdline) {
            close(ser.fd);
            done_worker(st, "检测到 eMMC 启动命令行 root=/dev/mmcblk0p20（写入时如 p19 存在已自动合并并扩展为 26.6GiB），系统已从 eMMC 启动。");
            return 0;
        }
        if (ok_seen && now_ms() - ok_time > 180000) {
            close(ser.fd);
            warn_worker(st, "完成（需确认）：eMMC 已安装并重启",
                        "已收到 ZTE_EMMC_INSTALL_OK 并检测到重启，但未捕获到 eMMC 的启动命令行。请查看笔记本屏幕确认已进入 eMMC 系统。");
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
        return "卡内没有自定义 Logo 文件：请先关掉笔记本并拔出卡，在电脑上点第2步“仅准备已刷好的卡”并选中自定义 BMP，再插卡/第3步引导后重试。";
    if (strstr(msg, "logo-backup-failed"))
        return "备份原 logo 分区失败；尚未写入新 Logo，旧 Logo 仍可用。请检查卡剩余空间后重试。";
    if (strstr(msg, "logo-write-failed") || strstr(msg, "logo-checksum-mismatch"))
        return "写入或校验 logo 分区失败；原分区备份在卡内 /root/recovery/bk_logo_prev.img，可重新执行第2步准备卡后重试。";
    if (strstr(msg, "precheck-"))
        return "预检未通过（卡内代理、logo 分区或 Logo 文件异常）；未写入任何数据。请重新执行第2步准备卡并重新引导。";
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
    serial_send_line(&ser, "ZTE_AGENT_CHECK");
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
    serial_send_line(&ser, "ZTE_LOGO_ONLY_NOW");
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
    wlogf(st, "代理已确认，开始备份并写入 eMMC logo 分区 p17...");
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
                set_status(st, "备份原 eMMC logo 分区 p17（32MB）到卡内...");
            } else if (strcmp(ser.step, "write_logo") == 0) {
                set_progress(st, 700);
                set_status(st, "写入并校验 eMMC logo 分区 p17（两份 BMP）...");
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
    done_worker(st, "已将自定义开机 Logo 写入 eMMC logo 分区 /dev/mmcblk0p17（两份 BMP）并校验 SHA256；原 logo 分区备份在卡内 /root/recovery/bk_logo_prev.img。");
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
        ttl_boot_usb(st, wa->serial);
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
    L->logo_btn_y = L->logo_btn_y;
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
    L->ser_h = L->compact ? 96 : 110;
    L->ser_line_y = y + (L->compact ? 39 : 46);
    L->ser_hint_y = y + (L->compact ? 57 : 66);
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
    L->logo_only_h = L->emmc_btn_h;
    L->logo_only_w = L->compact ? 94 : 112;
    L->logo_only_x = L->emmc_btn_x - 8 - L->logo_only_w;
    L->logo_only_y = L->emmc_btn_y;
    L->merge_h = L->emmc_btn_h;
    L->merge_w = L->compact ? 128 : 152;
    L->merge_x = L->logo_only_x - 8 - L->merge_w;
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
    case OP_TTL_BOOT: return "一键引导到 U 盘启动";
    case OP_EMMC: return "写入笔记本 eMMC";
    case OP_LOGO: return "仅更新开机 Logo";
    case OP_EMMC_MERGE: return "合并 p19+p20 并写入 eMMC";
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
    draw_text(g, g->f_title, &c_text, m, L.compact ? 25 : 34, "ZTE W600E5G 一键刷机");
    if (L.compact) {
        int tw = text_width(g, g->f_title, "ZTE W600E5G 一键刷机");
        draw_text_clipped(g, g->f_small, &c_dim, m + tw + 10, 24,
                          "纯 C / X11 · 写卡准备 → TTL 引导 → 写入 eMMC",
                          m + tw + 8, 10, W - (m + tw + 8) - 340, 22);
    } else {
        draw_text(g, g->f_small, &c_dim, m, 54,
                  "纯 C / X11 · 写卡准备 → TTL 引导 → 写入 eMMC（自动合并 p19+p20）");
    }
    if (geteuid() == 0)
        draw_text(g, g->f_small, &c_good, W - 300, L.compact ? 20 : 30, "root 权限：已具备");
    else
        draw_text(g, g->f_small, &c_bad, W - 330, L.compact ? 20 : 30, "未以 root 运行：写卡/准备不可用");
    draw_button(g, L.exit_x, L.exit_y, L.exit_w, L.exit_h, "退出", 0, busy);

    fill_rect(g, m, L.img_y, W - 2*m, L.img_h, COL_PANEL);
    stroke_rect(g, m, L.img_y, W - 2*m - 1, L.img_h - 1, COL_BORDER);
    draw_text(g, g->f_h2, &c_text, m + 16, L.img_y + (L.compact ? 18 : 22), "1. 固件与开机 Logo");
    draw_button(g, L.logo_btn_x, L.logo_btn_y, L.logo_btn_w, L.logo_btn_h,
                logo[0] ? "开机 Logo：自定义" : "开机 Logo：默认天翼云",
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
                          "路径可编辑（BackSpace/Ctrl+U）；点“选择镜像...”浏览 .img；右上“开机 Logo”可换自定义 1920×1080 BMP");
    else
        draw_text(g, g->f_small, &c_dim, m + 16, L.img_hint_y,
                          "路径可编辑；右上“开机 Logo”可换 1920×1080 24位 BMP");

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
    snprintf(sline, sizeof(sline), "%s  (115200 8N1)", serial[0] ? serial : "/dev/ttyUSB0");
    draw_text(g, g->f_body, &c_text, m + 16, L.ser_line_y, sline);
    if (nserial > 1) {
        draw_text(g, g->f_small, &c_dim, m + 280, L.ser_line_y, "点击此处切换串口");
    }
    draw_text_clipped(g, g->f_small, &c_dim, m + 16, L.ser_hint_y + (L.compact ? 0 : 4),
                      "将刷好的 U 盘/TF 卡插入笔记本，接好 TTL，关机后点右侧按钮再按开机键（只引导，不写 eMMC；全程只用 TTL 串口，不需要网络/WiFi）",
                      m + 16, L.ser_hint_y - 8, W - 2*m - 32, L.ser_h - (L.ser_hint_y - L.ser_y) - 4);
    draw_button(g, L.ser_btn_x, L.ser_btn_y, L.ser_btn_w, L.ser_btn_h,
                "一键引导到 U 盘启动", 1, busy || dialog);

    fill_rect(g, m, L.emmc_y, W - 2*m, L.emmc_h, COL_PANEL);
    stroke_rect(g, m, L.emmc_y, W - 2*m - 1, L.emmc_h - 1, COL_BORDER);
    draw_text(g, g->f_h2, &c_text, m + 16, L.emmc_y + (L.compact ? 18 : 22),
              "4. 写入笔记本 eMMC（单独确认）");
    char amsg[320];
    snprintf(amsg, sizeof(amsg), "串口代理：%s%s%s", agent_ready ? "就绪" : "未就绪",
             agent_msg[0] ? " - " : "", agent_msg);
    draw_text_clipped(g, g->f_small, agent_ready ? &c_good : &c_dim, m + 16,
                      L.emmc_y + (L.compact ? 38 : 46), amsg,
                      m + 16, L.emmc_y + 26, L.merge_x - (m + 16) - 8, 20);
    draw_text_clipped(g, g->f_small, &c_dim, m + 16,
                      L.emmc_y + (L.compact ? 56 : 66),
                      "“写入”会自动合并 p19+p20（若存在）；已合并则直接重装",
                      m + 16, L.emmc_y + (L.compact ? 44 : 52), L.merge_x - (m + 16) - 8, 18);
    draw_button(g, L.merge_x, L.merge_y, L.merge_w, L.merge_h,
                "合并 p19+p20", 1, busy || dialog);
    draw_button(g, L.logo_only_x, L.logo_only_y, L.logo_only_w, L.logo_only_h,
                "仅更新 Logo", 0, busy || dialog);
    draw_button(g, L.emmc_btn_x, L.emmc_btn_y, L.emmc_btn_w, L.emmc_btn_h,
                "写入笔记本 eMMC", 2, busy || dialog);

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
                         "将向 %s 写入镜像（卡数据会被擦除），并注入 boot_a、串口代理%s。\n"
                         "不写笔记本 eMMC、不改原厂 boot chain。",
                         devs[seldev].dev,
                         logo[0] ? "和自定义 Logo" : "");
            else snprintf(msg, sizeof(msg), "没有选择目标 U 盘/TF 卡。");
        } else if (pending == OP_PREPARE) {
            title = "确认准备已刷好的 U 盘/TF 卡？";
            yes = "注入准备";
            if (ndev > 0)
                snprintf(msg, sizeof(msg),
                         "将向 %s 注入 boot_a、串口代理%s（不重写镜像、不写笔记本 eMMC）。\n"
                         "请先关掉笔记本并拔出这张卡！不要在笔记本正运行此卡时准备，会损坏文件系统。",
                         devs[seldev].dev, logo[0] ? "、自定义 Logo" : "");
            else snprintf(msg, sizeof(msg), "没有选择目标 U 盘/TF 卡。");
        } else if (pending == OP_LOGO) {
            title = "确认仅更新开机 Logo？";
            yes = "更新 Logo";
            snprintf(msg, sizeof(msg),
                     "将通过 TTL 串口握手检测卡内代理，只把卡内自定义 Logo 写入笔记本 eMMC 的 logo 分区：\n"
                     "  /dev/mmcblk0p17 (logo，两份 BMP)\n"
                     "  先把原 32MB logo 分区备份到卡内 /root/recovery/bk_logo_prev.img\n"
                     "  不修改 boot_a / p20 rootfs，不重启。\n"
                     "请确认笔记本仍在运行 U 盘系统，且卡内已用新版第2步放入自定义 Logo；不要断电或拔卡！");
        } else if (pending == OP_EMMC) {
            title = "确认写入笔记本 eMMC（自动合并 p19+p20）？";
            yes = "写入 eMMC";
            snprintf(msg, sizeof(msg),
                     "先通过 TTL 串口握手检测卡内代理（不是网络 ping，无需 WiFi），再写 eMMC：\n"
                     "  /dev/mmcblk0p11 (boot_a) + p20 (userdata)\n"
                     "  · p19 存在且布局匹配：自动备份 GPT，把 p19+p20 合成 26.6GiB p20 再重装\n"
                     "  · 已合并过：跳过 GPT 修改，直接重装 rootfs\n"
                     "  · 布局异常：拒绝写入，不动 GPT/rootfs/boot_a\n"
                     "%s"
                     "  自动备份原 boot_a；不改 uboot_a/b、trust、vbmeta、misc。\n"
                     "请确认 U 盘/TF 卡系统已启动；不要断电或拔卡！",
                     logo[0] ?
                     "  自定义 Logo 还会写 /dev/mmcblk0p17 (logo)，\n"
                     "  先把原 32MB logo 备份到卡内 /root/recovery/bk_logo_prev.img\n" :
                     "  未选自定义 Logo：不修改 logo 分区 p17\n");
        } else if (pending == OP_EMMC_MERGE) {
            title = "确认合并 p19+p20 并重装 eMMC？";
            yes = "合并并写入";
            snprintf(msg, sizeof(msg),
                     "严重操作：会清空 eMMC 的 p19（Android super）并把 p19+p20 合并为一个 26.6GiB 的 p20，再重装 TF 卡 rootfs：\n"
                     "  1) 备份原 GPT 到卡内 /root/recovery/emmc_gpt_before_merge.bin\n"
                     "  2) 删除 p19/p20，新建 p20（起始 4831232，结束 60620735，名称 userdata）\n"
                     "  3) 复制 TF rootfs 到新 p20，e2fsck + resize2fs 扩展到 26.6GiB\n"
                     "  4) 写 boot_a；如选了自定义 Logo 还写 p17\n"
                     "不修改 uboot_a/b、trust、vbmeta、misc。写 GPT/rootfs 时严禁断电或拔卡！\n"
                     "请确认笔记本运行的是准备好的 TF 卡系统并已显示“串口代理：就绪”。");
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
                  picker_kind == PICKER_LOGO ? "选择开机 Logo（1920×1080 24位 BMP）" : "选择固件镜像");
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
                          "路径框输入目录/完整 .bmp 路径后回车；↑↓ 选择，回车进入/选中，Esc 返回；.bmp 高亮（须 1920×1080 24位 BMP）" :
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
    serial_send_line(&s, "ZTE_AGENT_PING");
    long long deadline = now_ms() + 250;
    while (now_ms() < deadline) {
        serial_poll(&s, 50);
        if (s.saw_agent_pong) break;
    }
    close(s.fd);
    if (s.saw_agent_pong) {
        set_agent(st, 1, "已连接（TTL 串口握手, 无需联网，可直接写入 eMMC）");
        wlogf(st, "TTL 串口检测到卡内代理（握手成功，不是网络 ping）：可直接点“4. 写入笔记本 eMMC”");
    }
}

static void gui_start_op(Gui *g, Op op)
{
    AppState *st = &g->st;
    char image[1024], dev[64], serial[64], logo[1024];
    int have_dev = 0, have_serial = 0;
    state_lock(st);
    if (st->busy || st->dialog) { state_unlock(st); return; }
    snprintf(image, sizeof(image), "%s", st->image);
    snprintf(serial, sizeof(serial), "%s", st->serial);
    snprintf(logo, sizeof(logo), "%s", st->logo);
    if (st->ndev > 0 && st->seldev < st->ndev) {
        snprintf(dev, sizeof(dev), "%s", st->devs[st->seldev].dev);
        have_dev = 1;
    }
    have_serial = (st->serial[0] != 0);
    state_unlock(st);

    if ((op == OP_WRITE || op == OP_PREPARE) && geteuid() != 0) {
        fail_worker(st, "需要 root 权限：请退出后用 sudo 启动本程序");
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
        if (had) wlogf(st, "已恢复默认开机 Logo（天翼云），下一次准备卡/刷机生效");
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
    if (x >= L.m + 16 && x <= L.m + 380 &&
        y >= L.ser_line_y - 20 && y <= L.ser_line_y + 8) {
        state_lock(st);
        if (st->nserial > 0) {
            st->serial_sel = (st->serial_sel + 1) % st->nserial;
            snprintf(st->serial, sizeof(st->serial), "%s", st->serials[st->serial_sel]);
            st->dirty = 1;
        }
        st->image_active = 0;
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
    if (x >= L.logo_only_x && x <= L.logo_only_x + L.logo_only_w &&
        y >= L.logo_only_y && y <= L.logo_only_y + L.logo_only_h) {
        state_lock(st); st->dialog = 1; st->pending_op = OP_LOGO; st->dirty = 1; state_unlock(st);
        return;
    }
    if (x >= L.emmc_btn_x && x <= L.emmc_btn_x + L.emmc_btn_w &&
        y >= L.emmc_btn_y && y <= L.emmc_btn_y + L.emmc_btn_h) {
        state_lock(st); st->dialog = 1; st->pending_op = OP_EMMC; st->dirty = 1; state_unlock(st);
        return;
    }
    state_lock(st); st->image_active = 0; st->dirty = 1; state_unlock(st);
}

static void on_key(Gui *g, XKeyEvent *ev)
{
    AppState *st = &g->st;
    char buf[32];
    KeySym ks;
    int len = XLookupString(ev, buf, sizeof(buf), &ks, NULL);
    int busy, dialog, active, picker, result_dialog;
    state_lock(st);
    busy = st->busy; dialog = st->dialog; active = st->image_active; picker = st->picker;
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
    XStoreName(g.dpy, g.win, "ZTE W600E5G Flasher (pure C/X11)");
    Atom net_wm_name = XInternAtom(g.dpy, "_NET_WM_NAME", False);
    Atom utf8 = XInternAtom(g.dpy, "UTF8_STRING", False);
    const char *title_utf8 = "ZTE W600E5G 一键刷机";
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
    printf("ZTE W600E5G split-step flasher GUI (pure C/X11)\n"
           "Usage: %s [--image PATH] [--logo CUSTOM_LOGO.bmp]\n"
           "       %s --build-bootimg BOOTFS_DIR OUT_IMG [CUSTOM_LOGO.bmp]\n"
           "       %s --dump-agent-script | --dump-agent-unit\n"
           "Custom logo: 1920x1080, 24-bit uncompressed BMP (BI_RGB), <= 8 MiB.\n"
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
    if (argc >= 4 && strcmp(argv[1], "--build-bootimg") == 0) {
        if (argc > 5) { usage(argv[0]); return 2; }
        const char *blogo = (argc >= 5) ? argv[4] : NULL;
        char err[512] = "";
        if (build_boot_a(argv[2], blogo, argv[3], err, sizeof(err)) != 0) {
            fprintf(stderr, "FAIL: %s\n", err);
            return 1;
        }
        if (blogo)
            printf("OK: built boot_a %s (custom logo: %s)\n", argv[3], blogo);
        else
            printf("OK: built boot_a %s\n", argv[3]);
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
