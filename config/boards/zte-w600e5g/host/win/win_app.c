/* ZTE W600E5G host flasher - native Win32 (static) port.
 * Pure C + Win32 GUI, no X11/Python; writes USB/TF card raw, patches the
 * card initrd (UINITRD2) to inject the serial agent + on-card boot_a builder,
 * then talks to U-Boot / the card agent over a COM port.
 */
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <commdlg.h>
#include <setupapi.h>
#include <winioctl.h>
#include <shellapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <ctype.h>
#include <time.h>
#include <commctrl.h>

#include "fat.h"
#include "initrd_patch.h"
#include "win_embed.h"

#ifndef MAX_PATH
#define MAX_PATH 260
#endif

#define WM_APP_DONE (WM_APP + 10)
#define WM_APP_STATE (WM_APP + 11)

#define IDC_IMAGE 101
#define IDC_BROWSE_IMAGE 102
#define IDC_LOGO 103
#define IDC_LOGO_RESET 104
#define IDC_DISK 105
#define IDC_DISK_REFRESH 106
#define IDC_COM 107
#define IDC_COM_REFRESH 108
#define IDC_BTN_WRITE_PREP 110
#define IDC_BTN_PREP 111
#define IDC_BTN_BOOT 112
#define IDC_BTN_FLASH 113
#define IDC_BTN_LOGO 114
#define IDC_PROGRESS 115
#define IDC_STATUS 116
#define IDC_LOG 117
#define IDC_IMGLABEL 118
#define IDC_LOGOLABEL 119
#define IDC_BTN_CH340 122
#define IDC_BTN_STOP 123

enum { OP_WRITE_PREP = 1, OP_PREP = 2, OP_BOOT = 3, OP_FLASH = 4, OP_LOGO = 5 };

typedef struct {
    int number;
    char model[128];
    unsigned long long size;
    int is_system;
} DiskInfo;

typedef struct { char port[32]; char dev[256]; } ComInfo;

typedef struct {
    HANDLE h;
    int fd; /* unused compatibility field in Serial below */
} Dummy;

static HWND g_hwnd;
static HWND g_edit_image, g_edit_log, g_static_status, g_prog;
static HWND g_cb_disk, g_cb_com, g_static_logo, g_static_img;
static HWND g_btn_write, g_btn_prep, g_btn_boot, g_btn_flash, g_btn_logo, g_btn_ch340, g_btn_stop;
static volatile LONG g_cancel = 0;
static volatile LONG g_cur_op = 0;
static HFONT g_font, g_logfont;

static char g_image[MAX_PATH * 4];
static char g_logo_path[MAX_PATH * 4];
static int g_custom_logo = 0;

static DiskInfo g_disks[32];
static int g_ndisks = 0;
static ComInfo g_coms[32];
static int g_ncoms = 0;

static volatile LONG g_busy = 0;
static volatile LONG g_done = 0;
static int g_done_kind = 0; /* 1 ok, 2 fail, 3 warn */
static char g_done_title[256], g_done_body[2048];
static char g_status[1024];
static volatile LONG g_progress = 0;
static CRITICAL_SECTION g_cs;
static char *g_logbuf = NULL;
static size_t g_loglen = 0, g_logcap = 0, g_logshown = 0;
static FILE *g_logfile = NULL;
static char g_logpath[MAX_PATH * 2];

static unsigned long long now_ms(void) {
    return (unsigned long long)GetTickCount64();
}
static void delay_ms(int ms) { Sleep((DWORD)ms); }

static void seterr(char *buf, size_t cap, const char *fmt, ...) {
    if (!buf || cap == 0) return;
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
}

static wchar_t *w_from_u8(const char *s) {
    if (!s) s = "";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) n = 1;
    wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}
static char *u8_from_w(const wchar_t *w) {
    if (!w) w = L"";
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) n = 1;
    char *s = (char *)malloc((size_t)n);
    if (!s) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

static FILE *wfopen_utf8(const char *path_u8, const wchar_t *mode) {
    wchar_t *w = w_from_u8(path_u8);
    if (!w) return NULL;
    FILE *f = _wfopen(w, mode);
    free(w);
    return f;
}

static void log_file_write(const char *line) {
    if (!g_logfile) return;
    fprintf(g_logfile, "%s", line);
    fflush(g_logfile);
}

static void wlogf(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    SYSTEMTIME st; GetLocalTime(&st);
    char line[1280];
    snprintf(line, sizeof(line), "%02d:%02d:%02d  %s\n", st.wHour, st.wMinute, st.wSecond, msg);
    EnterCriticalSection(&g_cs);
    if (g_loglen + strlen(line) + 1 > g_logcap) {
        size_t ncap = g_logcap ? g_logcap * 2 : (1 << 20);
        while (ncap < g_loglen + strlen(line) + 1) ncap *= 2;
        char *nb = (char *)realloc(g_logbuf, ncap);
        if (nb) { g_logbuf = nb; g_logcap = ncap; }
    }
    if (g_logbuf && g_loglen + strlen(line) + 1 <= g_logcap) {
        memcpy(g_logbuf + g_loglen, line, strlen(line));
        g_loglen += strlen(line);
        g_logbuf[g_loglen] = 0;
    }
    LeaveCriticalSection(&g_cs);
    log_file_write(line);
}

static void set_status(const char *fmt, ...) {
    char msg[900];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    EnterCriticalSection(&g_cs);
    snprintf(g_status, sizeof(g_status), "%s", msg);
    LeaveCriticalSection(&g_cs);
    if (g_hwnd) PostMessage(g_hwnd, WM_APP_STATE, 0, 0);
}
static void set_progress(int p) {
    if (p < 0) p = 0;
    if (p > 1000) p = 1000;
    g_progress = p;
    if (g_hwnd) PostMessage(g_hwnd, WM_APP_STATE, 0, 0);
}
static void set_done(int kind, const char *title, const char *body) {
    EnterCriticalSection(&g_cs);
    g_done_kind = kind;
    snprintf(g_done_title, sizeof(g_done_title), "%s", title ? title : "");
    snprintf(g_done_body, sizeof(g_done_body), "%s", body ? body : "");
    LeaveCriticalSection(&g_cs);
    g_done = 1;
    if (g_hwnd) PostMessage(g_hwnd, WM_APP_DONE, 0, 0);
}
static void finish_ok(const char *title, const char *body) { set_progress(1000); set_done(1, title, body); }
static void finish_fail(const char *body) { set_done(2, "失败", body); }
static void finish_warn(const char *title, const char *body) { set_done(3, title, body); }

static int is_admin(void) {
    BOOL admin = FALSE; PSID sid = NULL; SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
                                 0, 0, 0, 0, 0, 0, &sid)) {
        CheckTokenMembership(NULL, sid, &admin);
        FreeSid(sid);
    }
    return admin ? 1 : 0;
}
/* TokenElevation is the reliable UAC check; fall back to the group SID. */
static int is_elevated(void) {
    HANDLE tok = NULL;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        TOKEN_ELEVATION te; memset(&te, 0, sizeof(te)); DWORD sz = 0;
        int r = -1;
        if (GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &sz))
            r = te.TokenIsElevated ? 1 : 0;
        CloseHandle(tok);
        if (r >= 0) return r;
    }
    return is_admin();
}
static int relaunch_elevated(void) {
    WCHAR exe[MAX_PATH * 4] = L"";
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH * 4)) return 0;
    HINSTANCE r = ShellExecuteW(NULL, L"runas", exe, L"--elevated-retry", NULL, SW_SHOWNORMAL);
    return ((INT_PTR)r > 32) ? 1 : 0;
}

/* ---------------- BMP logo validation ---------------- */
static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t r32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static int load_logo_file(const char *path, uint8_t **out, size_t *outlen, char *err, size_t errsz) {
    *out = NULL; *outlen = 0;
    FILE *f = wfopen_utf8(path, L"rb");
    if (!f) { snprintf(err, errsz, "无法打开 Logo 文件（检查路径/权限）"); return -1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 8 * 1024 * 1024) { fclose(f); snprintf(err, errsz, "Logo 文件大小无效（需 <= 8 MiB）"); return -1; }
    uint8_t *b = (uint8_t *)malloc((size_t)sz);
    if (!b) { fclose(f); snprintf(err, errsz, "内存不足"); return -1; }
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(b); snprintf(err, errsz, "读取 Logo 失败"); return -1; }
    fclose(f);
    size_t len = (size_t)sz;
    if (len < 54 || b[0] != 'B' || b[1] != 'M') { free(b); snprintf(err, errsz, "不是有效的 BMP 文件"); return -1; }
    uint32_t dib = r32(b + 14), off = r32(b + 10);
    int32_t w = (int32_t)r32(b + 18), h = (int32_t)r32(b + 22);
    int32_t ah = h < 0 ? -h : h;
    uint16_t planes = r16(b + 26), bpp = r16(b + 28);
    uint32_t comp = r32(b + 30);
    if (dib < 40 || off < 54 || off > len) { free(b); snprintf(err, errsz, "BMP 文件头损坏"); return -1; }
    if (w != 1920 || ah != 1080) { free(b); snprintf(err, errsz, "分辨率必须是 1920×1080"); return -1; }
    if (planes != 1 || bpp != 24) { free(b); snprintf(err, errsz, "必须是 24 位 RGB BMP"); return -1; }
    if (comp != 0) { free(b); snprintf(err, errsz, "BMP 不能压缩（需要 BI_RGB）"); return -1; }
    size_t stride = ((size_t)w * 3u + 3u) & ~(size_t)3u;
    if (off + stride * (size_t)ah > len) { free(b); snprintf(err, errsz, "BMP 像素数据不完整"); return -1; }
    if (h < 0) {
        uint32_t ahh = (uint32_t)(-h);
        b[22] = (uint8_t)ahh; b[23] = (uint8_t)(ahh >> 8); b[24] = (uint8_t)(ahh >> 16); b[25] = (uint8_t)(ahh >> 24);
    } else if (h > 0) {
        uint8_t *data = b + off;
        for (int32_t y = 0; y < h / 2; y++) {
            uint8_t *r1 = data + (size_t)y * stride;
            uint8_t *r2 = data + (size_t)(h - 1 - y) * stride;
            for (size_t i = 0; i < stride; i++) { uint8_t t = r1[i]; r1[i] = r2[i]; r2[i] = t; }
        }
    }
    *out = b; *outlen = len;
    return 0;
}

/* ---------------- Raw disk access ---------------- */
typedef struct { HANDLE h; } DiskCtx;
typedef struct {
    HANDLE disk;
    HANDLE vols[32];
    int nvols;
} DiskLock;

static const GUID GUID_DISK_IFACE = { 0x53f56307L, 0xb6bf, 0x11d0, { 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b } };
static DWORD g_raw_err = 0;
static uint64_t g_raw_off = 0;

static int raw_read(void *ctx, uint64_t off, void *buf, size_t len) {
    DiskCtx *d = (DiskCtx *)ctx;
    if (len == 0) return 0;
    uint64_t start = off & ~(uint64_t)511;
    size_t lead = (size_t)(off - start);
    size_t tot = ((lead + len + 511) / 512) * 512;
    uint8_t *tmp = (uint8_t *)malloc(tot);
    if (!tmp) return -1;
    LARGE_INTEGER pos; pos.QuadPart = (LONGLONG)start;
    if (!SetFilePointerEx(d->h, pos, NULL, FILE_BEGIN)) { g_raw_err = GetLastError(); g_raw_off = off; free(tmp); return -1; }
    DWORD got = 0;
    if (!ReadFile(d->h, tmp, (DWORD)tot, &got, NULL) || got < tot) { g_raw_err = GetLastError(); g_raw_off = off; free(tmp); return -1; }
    memcpy(buf, tmp + lead, len);
    free(tmp);
    return 0;
}
static int raw_write(void *ctx, uint64_t off, const void *buf, size_t len) {
    DiskCtx *d = (DiskCtx *)ctx;
    if (len == 0) return 0;
    uint64_t start = off & ~(uint64_t)511;
    size_t lead = (size_t)(off - start);
    size_t tot = ((lead + len + 511) / 512) * 512;
    LARGE_INTEGER pos; pos.QuadPart = (LONGLONG)start;
    if (lead == 0 && (len % 512) == 0) {
        if (!SetFilePointerEx(d->h, pos, NULL, FILE_BEGIN)) { g_raw_err = GetLastError(); g_raw_off = off; return -1; }
        DWORD put = 0;
        if (!WriteFile(d->h, buf, (DWORD)len, &put, NULL)) { g_raw_err = GetLastError(); g_raw_off = off; return -1; }
        if (put != len) { g_raw_err = ERROR_WRITE_FAULT; g_raw_off = off; return -1; }
        return 0;
    }
    uint8_t *tmp = (uint8_t *)malloc(tot);
    if (!tmp) { g_raw_err = ERROR_NOT_ENOUGH_MEMORY; g_raw_off = off; return -1; }
    if (!SetFilePointerEx(d->h, pos, NULL, FILE_BEGIN)) { g_raw_err = GetLastError(); g_raw_off = off; free(tmp); return -1; }
    DWORD got = 0;
    if (!ReadFile(d->h, tmp, (DWORD)tot, &got, NULL) || got < tot) { g_raw_err = GetLastError(); g_raw_off = off; free(tmp); return -1; }
    memcpy(tmp + lead, buf, len);
    if (!SetFilePointerEx(d->h, pos, NULL, FILE_BEGIN)) { g_raw_err = GetLastError(); g_raw_off = off; free(tmp); return -1; }
    DWORD put = 0;
    if (!WriteFile(d->h, tmp, (DWORD)tot, &put, NULL)) { g_raw_err = GetLastError(); g_raw_off = off; free(tmp); return -1; }
    if (put != tot) { g_raw_err = ERROR_WRITE_FAULT; g_raw_off = off; free(tmp); return -1; }
    free(tmp);
    return 0;
}

static int get_system_disk(void) {
    WCHAR win[MAX_PATH];
    if (!GetWindowsDirectoryW(win, MAX_PATH)) return -1;
    WCHAR dev[8] = { win[0], L':', L'\\', 0 };
    HANDLE h = CreateFileW(dev, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    uint8_t buf[4096];
    DWORD ret = 0;
    int disk = -1;
    if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, buf, sizeof(buf), &ret, NULL)) {
        VOLUME_DISK_EXTENTS *e = (VOLUME_DISK_EXTENTS *)buf;
        if (e->NumberOfDiskExtents > 0) disk = (int)e->Extents[0].DiskNumber;
    }
    CloseHandle(h);
    return disk;
}

static void unlock_disk(DiskLock *dl);
static int lock_disk(int disknum, DiskLock *dl, char *err, size_t errsz) {
    memset(dl, 0, sizeof(*dl));
    dl->disk = INVALID_HANDLE_VALUE;
    /* Microsoft's required sequence for raw disk writes: lock/dismount every
     * mounted volume FIRST (keeping the volume handles alive), then open the
     * physical drive. Opening the physical handle first can make the later
     * FSCTL_LOCK_VOLUME fail, and writes inside a mounted volume's extents
     * are denied by Windows unless that volume is locked or dismounted. */
    WCHAR vol[MAX_PATH * 4];
    HANDLE fv = FindFirstVolumeW(vol, MAX_PATH * 4);
    if (fv == INVALID_HANDLE_VALUE) {
        snprintf(err, errsz, "无法枚举系统卷（错误 %lu），不能安全锁定 U 盘", (unsigned long)GetLastError());
        return -1;
    }
    do {
        /* Query extents with a zero-access handle first, so an access-denied
         * open of an unrelated/system volume doesn't hide a target volume. */
        HANDLE qh = CreateFileW(vol, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, 0, NULL);
        if (qh == INVALID_HANDLE_VALUE) continue;
        uint8_t buf[4096]; DWORD ret = 0;
        int match = 0;
        if (DeviceIoControl(qh, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, buf, sizeof(buf), &ret, NULL)) {
            VOLUME_DISK_EXTENTS *e = (VOLUME_DISK_EXTENTS *)buf;
            for (DWORD i = 0; i < e->NumberOfDiskExtents; i++)
                if ((int)e->Extents[i].DiskNumber == disknum) { match = 1; break; }
        }
        CloseHandle(qh);
        if (!match) continue;
        char *vu8 = u8_from_w(vol);
        wlogf("匹配到目标盘卷: %s", vu8 ? vu8 : "(无法显示)");
        free(vu8);
        HANDLE vh = INVALID_HANDLE_VALUE;
        DWORD oe = 0;
        for (int tr = 0; tr < 20; tr++) {
            vh = CreateFileW(vol, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, OPEN_EXISTING, 0, NULL);
            if (vh != INVALID_HANDLE_VALUE) break;
            oe = GetLastError();
            Sleep(100);
        }
        if (vh == INVALID_HANDLE_VALUE) {
            snprintf(err, errsz, "无法以读写权限打开目标卷（错误 %lu：被占用/拒绝访问），请关闭占用后重试", (unsigned long)oe);
            FindVolumeClose(fv);
            for (int i = 0; i < dl->nvols; i++) CloseHandle(dl->vols[i]);
            dl->nvols = 0;
            return -1;
        }
        int locked = 0;
        DWORD le = 0;
        for (int tr = 0; tr < 20; tr++) {
            DWORD cb = 0;
            if (DeviceIoControl(vh, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &cb, NULL)) { locked = 1; break; }
            le = GetLastError();
            Sleep(150);
        }
        DWORD cb = 0;
        int dismounted = DeviceIoControl(vh, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, &cb, NULL) ? 1 : 0;
        if (!locked && !dismounted) {
            DWORD de = GetLastError();
            snprintf(err, errsz, "无法锁定/卸载 U 盘卷（锁定错误 %lu，卸载错误 %lu：可能被资源管理器/杀毒占用，请关闭占用后重试）",
                     (unsigned long)le, (unsigned long)de);
            CloseHandle(vh);
            FindVolumeClose(fv);
            for (int i = 0; i < dl->nvols; i++) CloseHandle(dl->vols[i]);
            dl->nvols = 0;
            return -1;
        }
        wlogf("目标卷已%s%s（锁定错误=%lu）", locked ? "锁定" : "未锁定", dismounted ? "+卸载" : "", (unsigned long)le);
        if (dl->nvols < 32) dl->vols[dl->nvols++] = vh;
        else CloseHandle(vh);
    } while (FindNextVolumeW(fv, vol, MAX_PATH * 4));
    FindVolumeClose(fv);

    WCHAR path[64];
    swprintf(path, 64, L"\\\\.\\PhysicalDrive%d", disknum);
    dl->disk = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_FLAG_WRITE_THROUGH, NULL);
    if (dl->disk == INVALID_HANDLE_VALUE)
        dl->disk = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, 0, NULL);
    if (dl->disk == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_ACCESS_DENIED)
            snprintf(err, errsz, "无法打开 PhysicalDrive%d（错误 5：被拒绝访问；请确认已同意管理员 UAC，或被安全软件拦截）", disknum);
        else if (e == ERROR_SHARING_VIOLATION)
            snprintf(err, errsz, "无法打开 PhysicalDrive%d（错误 32：设备被其他程序占用，请关闭占用后重试）", disknum);
        else
            snprintf(err, errsz, "无法打开 PhysicalDrive%d（错误 %lu）", disknum, (unsigned long)e);
        for (int i = 0; i < dl->nvols; i++) CloseHandle(dl->vols[i]);
        dl->nvols = 0;
        return -1;
    }
    return 0;
}
static void unlock_disk(DiskLock *dl) {
    if (dl->disk != INVALID_HANDLE_VALUE && dl->disk) CloseHandle(dl->disk);
    for (int i = 0; i < dl->nvols; i++) CloseHandle(dl->vols[i]);
    memset(dl, 0, sizeof(*dl));
    dl->disk = INVALID_HANDLE_VALUE;
}

static unsigned long long query_disk_size_handle(HANDLE h) {
    DWORD ret = 0;
    STORAGE_READ_CAPACITY src;
    memset(&src, 0, sizeof(src));
    src.Version = sizeof(src);
    src.Size = sizeof(src);
    if (DeviceIoControl(h, IOCTL_STORAGE_READ_CAPACITY, NULL, 0, &src, sizeof(src), &ret, NULL)) {
        if (src.DiskLength.QuadPart > 0) return (unsigned long long)src.DiskLength.QuadPart;
        unsigned long long n = (unsigned long long)src.NumberOfBlocks.QuadPart;
        unsigned long long bl = src.BlockLength;
        if (n && bl) return n * bl;
    }
    GET_LENGTH_INFORMATION gli;
    if (DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &gli, sizeof(gli), &ret, NULL) &&
        gli.Length.QuadPart > 0)
        return (unsigned long long)gli.Length.QuadPart;
    DISK_GEOMETRY_EX dg;
    if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, &dg, sizeof(dg), &ret, NULL) &&
        dg.DiskSize.QuadPart > 0)
        return (unsigned long long)dg.DiskSize.QuadPart;
    return 0;
}

static unsigned long long query_disk_size(int dnum) {
    WCHAR path[64];
    swprintf(path, 64, L"\\\\.\\PhysicalDrive%d", dnum);
    unsigned long long size = 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        size = query_disk_size_handle(h);
        CloseHandle(h);
        if (size) return size;
    }
    h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        size = query_disk_size_handle(h);
        CloseHandle(h);
    }
    return size;
}

static void scan_disks(void) {
    g_ndisks = 0;
    int sysdisk = get_system_disk();
    HDEVINFO hi = SetupDiGetClassDevsW(&GUID_DISK_IFACE, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hi != INVALID_HANDLE_VALUE) {
        SP_DEVICE_INTERFACE_DATA did; did.cbSize = sizeof(did);
        for (DWORD i = 0; SetupDiEnumDeviceInterfaces(hi, NULL, &GUID_DISK_IFACE, i, &did); i++) {
            DWORD need = 0;
            SetupDiGetDeviceInterfaceDetailW(hi, &did, NULL, 0, &need, NULL);
            if (need == 0) continue;
            SP_DEVICE_INTERFACE_DETAIL_DATA_W *det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)malloc(need);
            if (!det) continue;
            det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            if (!SetupDiGetDeviceInterfaceDetailW(hi, &did, det, need, &need, NULL)) { free(det); continue; }
            /* GENERIC_READ needed for IOCTL_STORAGE_READ_CAPACITY / IOCTL_DISK_GET_LENGTH_INFO */
            HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (h == INVALID_HANDLE_VALUE)
                h = CreateFileW(det->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            free(det);
            if (h == INVALID_HANDLE_VALUE) continue;
            STORAGE_PROPERTY_QUERY q; memset(&q, 0, sizeof(q));
            q.PropertyId = StorageDeviceProperty; q.QueryType = PropertyStandardQuery;
            uint8_t sbuf[1024]; memset(sbuf, 0, sizeof(sbuf)); DWORD ret = 0;
            int is_usb = 0;
            char model[128] = "";
            if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), sbuf, sizeof(sbuf), &ret, NULL)) {
                STORAGE_DEVICE_DESCRIPTOR *sd = (STORAGE_DEVICE_DESCRIPTOR *)sbuf;
                is_usb = (sd->BusType == BusTypeUsb) || sd->RemovableMedia;
                if (sd->ProductIdOffset && sd->ProductIdOffset < ret) {
                    const char *p = (const char *)sbuf + sd->ProductIdOffset;
                    size_t maxlen = ret - sd->ProductIdOffset;
                    size_t pl = 0;
                    while (pl < maxlen && pl < 120 && p[pl]) pl++;
                    while (pl > 0 && (p[pl - 1] == ' ' || p[pl - 1] == '\t')) pl--;
                    size_t j = 0;
                    while (pl > 0 && (p[0] == ' ' || p[0] == '\t')) { p++; pl--; }
                    for (size_t k = 0; k < pl && p[k] && j + 1 < sizeof(model); k++)
                        if (p[k] >= 32 && p[k] < 127) model[j++] = p[k];
                    model[j] = 0;
                }
            }
            STORAGE_DEVICE_NUMBER sdn; DWORD ret2 = 0;
            int dnum = -1;
            if (DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &sdn, sizeof(sdn), &ret2, NULL))
                dnum = (int)sdn.DeviceNumber;
            unsigned long long size = query_disk_size_handle(h);
            CloseHandle(h);
            if (!is_usb || dnum < 0 || g_ndisks >= 32) continue;
            if (dnum == sysdisk) continue; /* never list system disk */
            if (!size) size = query_disk_size(dnum);
            int dup = 0;
            for (int k = 0; k < g_ndisks; k++) if (g_disks[k].number == dnum) dup = 1;
            if (dup) continue;
            DiskInfo *di = &g_disks[g_ndisks++];
            di->number = dnum;
            snprintf(di->model, sizeof(di->model), "%s", model);
            di->size = size;
            di->is_system = 0;
        }
        SetupDiDestroyDeviceInfoList(hi);
    }
    /* Update combo box */
    SendMessageW(g_cb_disk, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < g_ndisks; i++) {
        char line[256];
        if (g_disks[i].size)
            snprintf(line, sizeof(line), "PhysicalDrive%d  %s  %.1f GB",
                     g_disks[i].number, g_disks[i].model[0] ? g_disks[i].model : "USB",
                     (double)g_disks[i].size / 1073741824.0);
        else
            snprintf(line, sizeof(line), "PhysicalDrive%d  %s  (容量未知)",
                     g_disks[i].number, g_disks[i].model[0] ? g_disks[i].model : "USB");
        wchar_t *wl = w_from_u8(line);
        SendMessageW(g_cb_disk, CB_ADDSTRING, 0, (LPARAM)wl);
        if (i == 0) SendMessageW(g_cb_disk, CB_SETCURSEL, 0, 0);
        free(wl);
        wlogf("磁盘: %s", line);
    }
    wlogf("扫描到 %d 个 USB 可移动磁盘（已排除系统盘）", g_ndisks);
}

static int has_ch340_usb(void) {
    HDEVINFO hi = SetupDiGetClassDevsW(NULL, L"USB", NULL, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (hi == INVALID_HANDLE_VALUE) return 0;
    int found = 0;
    SP_DEVINFO_DATA did; did.cbSize = sizeof(did);
    for (DWORD i = 0; !found && SetupDiEnumDeviceInfo(hi, i, &did); i++) {
        WCHAR ids[1024]; DWORD type = 0, sz = sizeof(ids);
        if (!SetupDiGetDeviceRegistryPropertyW(hi, &did, SPDRP_HARDWAREID, &type, (PBYTE)ids, sz, NULL))
            continue;
        if (type != REG_MULTI_SZ) continue;
        for (WCHAR *p = ids; *p; p += wcslen(p) + 1) {
            if (wcsstr(p, L"VID_1A86") || wcsstr(p, L"VID_4348")) { found = 1; break; }
        }
    }
    SetupDiDestroyDeviceInfoList(hi);
    return found;
}

static void scan_coms(void) {
    g_ncoms = 0;
    HKEY hk;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        DWORD idx = 0;
        for (;;) {
            WCHAR vname[256], vdata[256];
            DWORD vsz = 256, dsz = sizeof(vdata), type = 0;
            LONG rc = RegEnumValueW(hk, idx++, vname, &vsz, NULL, &type, (LPBYTE)vdata, &dsz);
            if (rc == ERROR_NO_MORE_ITEMS) break;
            if (rc != ERROR_SUCCESS || type != REG_SZ) continue;
            if (g_ncoms >= 32) break;
            char *p = u8_from_w(vdata);
            char *d = u8_from_w(vname);
            if (p && d) {
                snprintf(g_coms[g_ncoms].port, sizeof(g_coms[g_ncoms].port), "%s", p);
                snprintf(g_coms[g_ncoms].dev, sizeof(g_coms[g_ncoms].dev), "%s", d);
                g_ncoms++;
            }
            free(p); free(d);
        }
        RegCloseKey(hk);
    }
    SendMessageW(g_cb_com, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < g_ncoms; i++) {
        char line[300];
        snprintf(line, sizeof(line), "%s  (%s)", g_coms[i].port, g_coms[i].dev);
        wchar_t *wl = w_from_u8(line);
        SendMessageW(g_cb_com, CB_ADDSTRING, 0, (LPARAM)wl);
        if (i == 0) SendMessageW(g_cb_com, CB_SETCURSEL, 0, 0);
        free(wl);
    }
    wlogf("扫描到 %d 个串口", g_ncoms);
    if (g_ncoms == 0) {
        if (has_ch340_usb())
            wlogf("检测到 CH340/CH341 USB 设备，但系统还没有生成 COM 口：缺少驱动，请点“安装 CH340/CH341 驱动”");
        else
            wlogf("未发现串口：若使用 USB 转 TTL（CH340），请插好设备并点“安装 CH340/CH341 驱动”");
    }
}

static int run_process_wait(const wchar_t *cmdline, DWORD *exitcode) {
    WCHAR cmd[4096];
    wcsncpy(cmd, cmdline, 4095);
    cmd[4095] = 0;
    STARTUPINFOW si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        *exitcode = GetLastError();
        return -1;
    }
    DWORD wr = WaitForSingleObject(pi.hProcess, 120000);
    DWORD ec = 0;
    if (wr == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        ec = 1460; /* WAIT_TIMEOUT */
    } else {
        GetExitCodeProcess(pi.hProcess, &ec);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    *exitcode = ec;
    return 0;
}

static int extract_driver_files(WCHAR *drvdir, size_t drvcap, char *err, size_t errsz) {
    WCHAR tmp[MAX_PATH * 2] = L"";
    GetTempPathW(MAX_PATH * 2, tmp);
    swprintf(drvdir, drvcap, L"%szte_w600e5g_ch341ser", tmp);
    CreateDirectoryW(drvdir, NULL);
    static const struct { int id; const wchar_t *name; } files[] = {
        { 201, L"CH341SER.INF" }, { 202, L"CH341SER.CAT" },
        { 203, L"CH341S64.sys" }, { 204, L"CH341SER.sys" }, { 205, L"CH341M64.sys" },
        { 206, L"CH341PT.DLL" }, { 207, L"CH341PORTS.DLL" },
        { 208, L"CH341PTA64.DLL" }, { 209, L"CH341PORTSA64.DLL" }
    };
    for (int i = 0; i < (int)(sizeof(files) / sizeof(files[0])); i++) {
        HRSRC rs = FindResourceW(NULL, MAKEINTRESOURCEW(files[i].id), RT_RCDATA);
        if (!rs) { snprintf(err, errsz, "exe 中缺少驱动资源 %d", files[i].id); return -1; }
        DWORD sz = SizeofResource(NULL, rs);
        HGLOBAL hg = LoadResource(NULL, rs);
        const void *data = hg ? LockResource(hg) : NULL;
        if (!data || !sz) { snprintf(err, errsz, "读取驱动资源 %d 失败", files[i].id); return -1; }
        WCHAR path[MAX_PATH * 3];
        swprintf(path, MAX_PATH * 3, L"%ls\\%ls", drvdir, files[i].name);
        HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            snprintf(err, errsz, "释放驱动文件失败（Win32 错误 %lu）", (unsigned long)GetLastError());
            return -1;
        }
        DWORD put = 0;
        BOOL ok = WriteFile(h, data, sz, &put, NULL);
        DWORD we = GetLastError();
        CloseHandle(h);
        if (!ok || put != sz) { snprintf(err, errsz, "写入驱动文件失败（Win32 错误 %lu）", (unsigned long)we); return -1; }
    }
    return 0;
}

static void install_ch340_driver(void) {
    WCHAR drvdir[MAX_PATH * 3] = L"";
    char err[512] = "";
    set_status("正在释放内置 CH340/CH341 驱动...");
    if (extract_driver_files(drvdir, MAX_PATH * 3, err, sizeof(err)) != 0) {
        wlogf("CH340 驱动释放失败: %s", err);
        MessageBoxW(g_hwnd, L"驱动释放失败，请查看日志", L"CH340 驱动", MB_ICONERROR);
        return;
    }
    WCHAR sysdir[MAX_PATH] = L"", infpath[MAX_PATH * 4] = L"", cmd[4096] = L"";
    GetSystemDirectoryW(sysdir, MAX_PATH);
    swprintf(infpath, MAX_PATH * 4, L"%ls\\CH341SER.INF", drvdir);
    swprintf(cmd, 4096, L"\"%ls\\pnputil.exe\" /add-driver \"%ls\" /install", sysdir, infpath);
    wlogf("正在安装 CH340/CH341 驱动: pnputil /add-driver CH341SER.INF /install");
    set_status("正在安装 CH340/CH341 驱动...");
    DWORD ec = 0;
    int rr = run_process_wait(cmd, &ec);
    if (rr != 0) wlogf("无法启动 pnputil: 错误 %lu", (unsigned long)ec);
    else wlogf("pnputil /add-driver 退出码 = %lu", (unsigned long)ec);
    swprintf(cmd, 4096, L"\"%ls\\pnputil.exe\" /scan-devices", sysdir);
    DWORD ec2 = 0;
    run_process_wait(cmd, &ec2);
    Sleep(1500);
    scan_coms();
    if (g_ncoms > 0) {
        set_status("CH340/CH341 驱动安装完成，识别到 %d 个串口", g_ncoms);
        wlogf("CH340 驱动安装后已识别到 %d 个串口", g_ncoms);
        MessageBoxW(g_hwnd, L"CH340/CH341 驱动安装完成，已识别到串口，请在上方下拉框选择对应 COM 口。",
                    L"CH340 驱动", MB_ICONINFORMATION);
    } else if (rr == 0 && ec == 0) {
        Sleep(1500);
        scan_coms();
        set_status("驱动已安装，但暂未发现串口；请拔插 CH340 设备后点“刷新”");
        MessageBoxW(g_hwnd, L"驱动已安装，但暂未发现串口。\n请拔插一次 USB-TTL（CH340）或点“刷新”；如仍无串口请检查设备管理器是否有黄色感叹号。",
                    L"CH340 驱动", MB_ICONWARNING);
    } else {
        char msg[512];
        snprintf(msg, sizeof(msg), "驱动安装命令失败（退出码 %lu）。可手动安装压缩包中 drivers\\CH341SER\\CH341SER.INF，或运行官方 CH341SER.EXE。详见日志。", (unsigned long)ec);
        wlogf("CH340 驱动安装失败，退出码 %lu", (unsigned long)ec);
        set_status("CH340 驱动安装失败，退出码 %lu", (unsigned long)ec);
        wchar_t *wm = w_from_u8(msg);
        MessageBoxW(g_hwnd, wm ? wm : L"驱动安装失败", L"CH340 驱动", MB_ICONERROR);
        free(wm);
    }
}

static int get_selected_disk(DiskInfo *out) {
    int sel = (int)SendMessageW(g_cb_disk, CB_GETCURSEL, 0, 0);
    if (sel < 0 || sel >= g_ndisks) return -1;
    *out = g_disks[sel];
    return 0;
}
static int get_selected_com(char *out, size_t outsz) {
    int sel = (int)SendMessageW(g_cb_com, CB_GETCURSEL, 0, 0);
    if (sel < 0 || sel >= g_ncoms) return -1;
    snprintf(out, outsz, "%s", g_coms[sel].port);
    return 0;
}

static int parse_gpt_bootfs_buf(const uint8_t *buf, size_t len, uint64_t *part_off, uint64_t *part_size, char *err, size_t errsz) {
    *part_off = 0; *part_size = 0;
    if (len < 1536 || memcmp(buf + 512, "EFI PART", 8) != 0) {
        snprintf(err, errsz, "目标不是 GPT 分区表（写入镜像后分区无效？）");
        return -1;
    }
    const uint8_t *hdr = buf + 512;
    uint32_t entsz = r32(hdr + 84);
    uint32_t nent = r32(hdr + 80);
    uint64_t lba = (uint64_t)r32(hdr + 72) | ((uint64_t)r32(hdr + 76) << 32);
    if (entsz < 128 || entsz > 512 || nent == 0 || nent > 256) { snprintf(err, errsz, "GPT 参数异常"); return -1; }
    uint64_t eoff = lba * 512, elen = (uint64_t)entsz * nent;
    if (eoff > len || elen > len - eoff) { snprintf(err, errsz, "GPT 分区表超出前 1 MiB（lba=%llu）", (unsigned long long)lba); return -1; }
    const uint8_t *ents = buf + eoff;
    uint64_t first_off = 0, first_size = 0;
    for (uint32_t i = 0; i < nent; i++) {
        const uint8_t *e = ents + (size_t)i * entsz;
        int allzero = 1;
        for (int k = 0; k < 16; k++) if (e[k]) { allzero = 0; break; }
        if (allzero) continue;
        uint64_t first = (uint64_t)r32(e + 32) | ((uint64_t)r32(e + 36) << 32);
        uint64_t last = (uint64_t)r32(e + 40) | ((uint64_t)r32(e + 44) << 32);
        if (last < first) continue;
        char name[80]; int j = 0;
        for (int k = 0; k < 36; k++) {
            uint16_t c = (uint16_t)(e[56 + k * 2] | (e[57 + k * 2] << 8));
            if (!c) break;
            char lc = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
            if (j + 1 < (int)sizeof(name)) name[j++] = (lc >= 32 && lc < 127) ? lc : '?';
        }
        name[j] = 0;
        uint64_t off = first * 512;
        uint64_t sz = (last - first + 1) * 512;
        if (!first_size) { first_off = off; first_size = sz; }
        if (strstr(name, "bootfs")) {
            *part_off = off; *part_size = sz;
            return 0;
        }
    }
    if (!first_size) { snprintf(err, errsz, "GPT 中找不到有效分区"); return -1; }
    *part_off = first_off; *part_size = first_size;
    return 0;
}

static int parse_gpt_bootfs(DiskCtx *d, uint64_t *part_off, uint64_t *part_size, char *err, size_t errsz) {
    uint8_t *buf = (uint8_t *)malloc(1024 * 1024);
    if (!buf) { snprintf(err, errsz, "内存不足"); return -1; }
    if (raw_read(d, 0, buf, 1024 * 1024) != 0) {
        free(buf); snprintf(err, errsz, "读取磁盘前 1 MiB 失败"); return -1;
    }
    int rc = parse_gpt_bootfs_buf(buf, 1024 * 1024, part_off, part_size, err, errsz);
    free(buf);
    return rc;
}

static int parse_gpt_bootfs_file(FILE *f, uint64_t *part_off, uint64_t *part_size, char *err, size_t errsz) {
    uint8_t *buf = (uint8_t *)malloc(1024 * 1024);
    if (!buf) { snprintf(err, errsz, "内存不足"); return -1; }
    _fseeki64(f, 0, SEEK_SET);
    if (fread(buf, 1, 1024 * 1024, f) != 1024 * 1024) {
        free(buf); snprintf(err, errsz, "读取镜像前 1 MiB 失败"); return -1;
    }
    int rc = parse_gpt_bootfs_buf(buf, 1024 * 1024, part_off, part_size, err, errsz);
    free(buf);
    return rc;
}

/* ---------------- Raw payload area (never touches FAT) ---------------- */
static void raw_write_fail(char *err, size_t errsz, long long done, size_t wlen, DWORD we);
static void save_raw_cfg(const char *text);
#define RAW_AREA_RESERVE (256ULL * 1024 * 1024)
#define RAW_UINIT_DELTA  (1ULL * 1024 * 1024)
#define RAW_LOGO_DELTA   (32ULL * 1024 * 1024)
#define RAW_CFG_MAGIC    "ZTEW6CFG1"

typedef struct {
    uint64_t uinit_lba, uinit_size, logo_lba, logo_size;
    uint32_t uinit_crc, logo_crc;
} RawCfg;

typedef struct {
    uint8_t *uinit; size_t uinitlen;
    uint8_t *logo;  size_t logolen;
} RawPayload;

typedef struct { FILE *f; } FileFatCtx;
static int filefat_read(void *ctx, uint64_t off, void *buf, size_t len) {
    FileFatCtx *c = (FileFatCtx *)ctx;
    if (_fseeki64(c->f, (long long)off, SEEK_SET) != 0) return -1;
    return fread(buf, 1, len, c->f) == len ? 0 : -1;
}
static int filefat_write(void *ctx, uint64_t off, const void *buf, size_t len) {
    (void)ctx; (void)off; (void)buf; (void)len; return -1;
}

static uint32_t crc32_std(const uint8_t *p, size_t n) {
    static uint32_t tab[256]; static int inited = 0;
    if (!inited) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            tab[i] = c;
        }
        inited = 1;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = tab[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static int build_raw_payload(RawPayload *pl, char *err, size_t errsz) {
    memset(pl, 0, sizeof(*pl));
    if (!g_image[0]) { seterr(err, errsz, "请先选择固件镜像文件"); return -1; }
    FILE *f = wfopen_utf8(g_image, L"rb");
    if (!f) { seterr(err, errsz, "无法打开镜像文件"); return -1; }
    uint64_t boff = 0, bsize = 0;
    if (parse_gpt_bootfs_file(f, &boff, &bsize, err, errsz) != 0) { fclose(f); return -1; }
    FileFatCtx fc = { f };
    FatIo fio = { &fc, filefat_read, filefat_write };
    Fat ifat;
    if (fat_init(&ifat, fio, boff, err, errsz) != 0) { fclose(f); return -1; }
    uint8_t *uinit = NULL; size_t uinitlen = 0;
    if (fat_read_file(&ifat, "uInitrd", &uinit, &uinitlen, err, errsz) != 0) {
        fat_close(&ifat); fclose(f); return -1;
    }
    fat_close(&ifat); fclose(f);
    InjectFiles inj = { agent_script, agent_script_len, agent_unit, agent_unit_len,
                        mkbootimg_py, mkbootimg_py_len, hook_script, hook_script_len };
    if (patch_initrd(uinit, uinitlen, &inj, NULL, 0, &pl->uinit, &pl->uinitlen, err, errsz) != 0) {
        free(uinit); return -1;
    }
    free(uinit);
    if (g_custom_logo && g_logo_path[0]) {
        if (load_logo_file(g_logo_path, &pl->logo, &pl->logolen, err, errsz) != 0) {
            free(pl->uinit); pl->uinit = NULL; pl->uinitlen = 0; return -1;
        }
    }
    return 0;
}

static uint64_t image_file_size(void) {
    if (!g_image[0]) return 0;
    FILE *f = wfopen_utf8(g_image, L"rb");
    if (!f) return 0;
    _fseeki64(f, 0, SEEK_END);
    long long sz = _ftelli64(f);
    fclose(f);
    return sz > 0 ? (uint64_t)sz : 0;
}

static int raw_area_check(uint64_t disksize, char *err, size_t errsz) {
    uint64_t isz = image_file_size();
    if (!isz) { seterr(err, errsz, "无法读取镜像大小"); return -1; }
    if (disksize <= RAW_AREA_RESERVE) { seterr(err, errsz, "U 盘容量过小"); return -1; }
    uint64_t area = disksize - RAW_AREA_RESERVE;
    if (area < isz + RAW_LOGO_DELTA + 16ULL * 1024 * 1024) {
        seterr(err, errsz, "U 盘容量不足：需要镜像 %.1f MB + 末尾 256 MiB 原始保留区",
               (double)isz / 1048576.0);
        return -1;
    }
    return 0;
}

static int write_raw_payload(DiskCtx *dc, uint64_t disksize, RawPayload *pl, char *err, size_t errsz) {
    if (raw_area_check(disksize, err, errsz) != 0) return -1;
    uint64_t area = disksize - RAW_AREA_RESERVE;
    uint32_t ucrc = crc32_std(pl->uinit, pl->uinitlen);
    uint32_t lcrc = pl->logolen ? crc32_std(pl->logo, pl->logolen) : 0;
    uint64_t uinit_lba = (area + RAW_UINIT_DELTA) / 512;
    uint64_t logo_lba = (area + RAW_LOGO_DELTA) / 512;
    char hdr[512]; memset(hdr, 0, sizeof(hdr));
    snprintf(hdr, sizeof(hdr) - 1,
             RAW_CFG_MAGIC "\n"
             "uinit_lba=%llu\n"
             "uinit_size=%llu\n"
             "uinit_crc=%08x\n"
             "logo_lba=%llu\n"
             "logo_size=%llu\n"
             "logo_crc=%08x\n",
             (unsigned long long)uinit_lba, (unsigned long long)pl->uinitlen, ucrc,
             (unsigned long long)logo_lba, (unsigned long long)pl->logolen, lcrc);
    if (raw_write(dc, area, hdr, 512) != 0) {
        raw_write_fail(err, errsz, area, 512, g_raw_err); return -1;
    }
    save_raw_cfg(hdr);
    size_t ulp = (pl->uinitlen + 511) & ~(size_t)511;
    uint8_t *tmp = (uint8_t *)calloc(1, ulp ? ulp : 512);
    if (!tmp) { seterr(err, errsz, "内存不足"); return -1; }
    memcpy(tmp, pl->uinit, pl->uinitlen);
    if (raw_write(dc, area + RAW_UINIT_DELTA, tmp, ulp) != 0) {
        raw_write_fail(err, errsz, area + RAW_UINIT_DELTA, ulp, g_raw_err);
        free(tmp); return -1;
    }
    free(tmp);
    if (pl->logolen) {
        size_t lp = (pl->logolen + 511) & ~(size_t)511;
        tmp = (uint8_t *)calloc(1, lp ? lp : 512);
        if (!tmp) { seterr(err, errsz, "内存不足"); return -1; }
        memcpy(tmp, pl->logo, pl->logolen);
        if (raw_write(dc, area + RAW_LOGO_DELTA, tmp, lp) != 0) {
            raw_write_fail(err, errsz, area + RAW_LOGO_DELTA, lp, g_raw_err);
            free(tmp); return -1;
        }
        free(tmp);
    }
    if (!FlushFileBuffers(dc->h)) {
        snprintf(err, errsz, "刷新原始载荷区失败（Win32 错误 %lu）", (unsigned long)GetLastError());
        return -1;
    }
    wlogf("已写入原始载荷区 @%.1f MB：UINITRD2 %zu 字节 crc=%08x；Logo %zu 字节 crc=%08x（FAT 完全未修改）",
          (double)area / 1048576.0, pl->uinitlen, ucrc, pl->logolen, lcrc);
    return 0;
}

static int cfg_get_u64(const char *text, const char *key, uint64_t *out);
static int cfg_get_u32hex(const char *text, const char *key, uint32_t *out);

static int raw_cfg_file_path(wchar_t *out, size_t cap) {
    WCHAR base[MAX_PATH * 2];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, ARRAYSIZE(base));
    if (n == 0 || n >= ARRAYSIZE(base)) {
        GetTempPathW(ARRAYSIZE(base), base);
    }
    swprintf(out, cap, L"%ls\\zte-w600e5g-flasher-win.cfg", base);
    return 0;
}

static void save_raw_cfg(const char *text) {
    wchar_t path[MAX_PATH * 2 + 64];
    raw_cfg_file_path(path, ARRAYSIZE(path));
    FILE *f = _wfopen(path, L"wb");
    if (!f) { wlogf("警告：无法保存原始载荷配置到 %ls（Win32 错误 %lu）", path, (unsigned long)GetLastError()); return; }
    fwrite(text, 1, strlen(text), f);
    fflush(f); fclose(f);
    wlogf("已保存原始载荷配置：%ls", path);
}

static int load_saved_cfg(RawCfg *cfg, char *err, size_t errsz) {
    wchar_t path[MAX_PATH * 2 + 64];
    raw_cfg_file_path(path, ARRAYSIZE(path));
    FILE *f = _wfopen(path, L"rb");
    if (!f) { seterr(err, errsz, "找不到已保存的原始载荷配置（%ls）：请先在本机执行一次写入/准备卡", path); return -1; }
    char buf[1024]; size_t n = fread(buf, 1, sizeof(buf) - 1, f); fclose(f);
    buf[n] = 0;
    if (strstr(buf, RAW_CFG_MAGIC) == NULL) { seterr(err, errsz, "已保存的原始载荷配置无效"); return -1; }
    memset(cfg, 0, sizeof(*cfg));
    if (cfg_get_u64(buf, "uinit_lba", &cfg->uinit_lba) ||
        cfg_get_u64(buf, "uinit_size", &cfg->uinit_size) ||
        cfg_get_u32hex(buf, "uinit_crc", &cfg->uinit_crc) ||
        cfg_get_u64(buf, "logo_lba", &cfg->logo_lba) ||
        cfg_get_u64(buf, "logo_size", &cfg->logo_size) ||
        cfg_get_u32hex(buf, "logo_crc", &cfg->logo_crc)) {
        seterr(err, errsz, "已保存的原始载荷配置解析失败"); return -1;
    }
    if (cfg->uinit_size < 1024 || cfg->uinit_size > 128ULL * 1024 * 1024) {
        seterr(err, errsz, "已保存配置中的 UINITRD2 大小异常"); return -1;
    }
    return 0;
}

static int cfg_get_u64(const char *text, const char *key, uint64_t *out) {
    char pat[64]; snprintf(pat, sizeof(pat), "%s=", key);
    const char *p = strstr(text, pat);
    if (!p) return -1;
    p += strlen(pat);
    char *end = NULL;
    unsigned long long v = strtoull(p, &end, 10);
    if (end == p) return -1;
    *out = (uint64_t)v;
    return 0;
}
static int cfg_get_u32hex(const char *text, const char *key, uint32_t *out) {
    char pat[64]; snprintf(pat, sizeof(pat), "%s=", key);
    const char *p = strstr(text, pat);
    if (!p) return -1;
    p += strlen(pat);
    char *end = NULL;
    unsigned long v = strtoul(p, &end, 16);
    if (end == p) return -1;
    *out = (uint32_t)v;
    return 0;
}

static int read_raw_config(int disknum, uint64_t disksize, RawCfg *cfg, char *err, size_t errsz) {
    memset(cfg, 0, sizeof(*cfg));
    if (disksize <= RAW_AREA_RESERVE) { seterr(err, errsz, "U 盘容量过小"); return -1; }
    uint64_t area = disksize - RAW_AREA_RESERVE;
    wchar_t path[64]; swprintf(path, 64, L"\\\\.\\PhysicalDrive%d", disknum);
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        seterr(err, errsz, "无法以只读方式打开 PhysicalDrive%d（Win32 错误 %lu）",
               disknum, (unsigned long)GetLastError());
        return -1;
    }
    DiskCtx dc; dc.h = h;
    char buf[513];
    int rc = raw_read(&dc, area, buf, 512);
    CloseHandle(h);
    if (rc != 0) { seterr(err, errsz, "读取卡末尾原始载荷区失败（需先用 v1.0.32 全盘写入准备卡）"); return -1; }
    buf[512] = 0;
    if (strstr(buf, RAW_CFG_MAGIC) != buf) {
        seterr(err, errsz, "卡末尾没有原始载荷配置（此卡不是由 Windows v1.0.32 准备的，请全盘写入一次）");
        return -1;
    }
    if (cfg_get_u64(buf, "uinit_lba", &cfg->uinit_lba) ||
        cfg_get_u64(buf, "uinit_size", &cfg->uinit_size) ||
        cfg_get_u32hex(buf, "uinit_crc", &cfg->uinit_crc) ||
        cfg_get_u64(buf, "logo_lba", &cfg->logo_lba) ||
        cfg_get_u64(buf, "logo_size", &cfg->logo_size) ||
        cfg_get_u32hex(buf, "logo_crc", &cfg->logo_crc)) {
        seterr(err, errsz, "原始载荷配置解析失败"); return -1;
    }
    if (cfg->uinit_size < 1024 || cfg->uinit_size > 128ULL * 1024 * 1024) {
        seterr(err, errsz, "原始载荷配置中的 UINITRD2 大小异常"); return -1;
    }
    return 0;
}

/* ---------------- Serial (Win32 COM) ---------------- */
typedef struct {
    HANDLE h;
    char raw[131073];
    size_t rawlen;
    char line[512];
    size_t linelen;
    int saw_agent_ready, saw_agent_pong, saw_agent_ack;
    int saw_getty_ttyS2; unsigned long long getty_ms;
    int saw_check_ok, saw_check_fail;
    int saw_kernel_panic;
    char check_info[300], check_fail[200];
    int saw_ok, saw_fail;
    char fail_msg[512];
    int saw_logo_ok;
    char logo_fail[256];
    char last_line[256];
    int step_flag;
    char step[64];
    int saw_emmc_cmdline;
    int saw_linux_version;
    unsigned long rx_bytes;
} Serial;

static void serial_line(Serial *s, const char *line) {
    if (!line[0]) return;
    snprintf(s->last_line, sizeof(s->last_line), "%.200s", line);
    wlogf("TTL: %s", line);
    if (strstr(line, "ZTE_AGENT_READY")) s->saw_agent_ready = 1;
    if (strstr(line, "ZTE_AGENT_BUILD_BOOTIMG")) { /* just logs */ }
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
    if (strstr(line, "Kernel panic") || strstr(line, "hung_task: blocked tasks")) s->saw_kernel_panic = 1;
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
    if (strstr(line, "ZTE_LOGO_ONLY_FAIL")) snprintf(s->logo_fail, sizeof(s->logo_fail), "%s", line);
    if (strstr(line, "Linux version") || strstr(line, " login:") || strstr(line, "Password:"))
        s->saw_linux_version = 1;
    if (strstr(line, "root=/dev/mmcblk") && (strstr(line, "Kernel command line:") || strstr(line, "bootargs")))
        s->saw_emmc_cmdline = 1;
}

static void serial_poll(Serial *s, int timeout_ms) {
    unsigned long long end = now_ms() + (unsigned long long)timeout_ms;
    uint8_t buf[4096];
    for (;;) {
        if (g_cancel) break;
        DWORD n = 0;
        if (s->h != INVALID_HANDLE_VALUE) {
            if (ReadFile(s->h, buf, sizeof(buf), &n, NULL) && n > 0) {
                s->rx_bytes += n;
                for (DWORD i = 0; i < n; i++) {
                    unsigned char c = buf[i];
                    if (c == '\r' || c == '\n') {
                        s->line[s->linelen] = 0;
                        if (s->linelen > 0) serial_line(s, s->line);
                        s->linelen = 0;
                    } else if (c == '\b') {
                        if (s->linelen) s->linelen--;
                    } else if (c >= 32 && c < 127) {
                        if (s->linelen + 1 < sizeof(s->line)) s->line[s->linelen++] = (char)c;
                    }
                }
                if (s->rawlen + n > 131072) {
                    size_t drop = s->rawlen + n - 131072;
                    if (drop > s->rawlen) drop = s->rawlen;
                    memmove(s->raw, s->raw + drop, s->rawlen - drop);
                    s->rawlen -= drop;
                }
                memcpy(s->raw + s->rawlen, buf, n);
                s->rawlen += n;
                s->raw[s->rawlen] = 0;
            }
        }
        if (now_ms() >= end) break;
        if (n == 0) Sleep(2);
    }
}
static int serial_contains(Serial *s, const char *pat) {
    size_t plen = strlen(pat);
    if (!plen) return 1;
    if (s->rawlen < plen) return 0;
    for (size_t i = 0; i + plen <= s->rawlen; i++)
        if (memcmp(s->raw + i, pat, plen) == 0) return 1;
    return 0;
}
static void serial_clear(Serial *s) { s->rawlen = 0; s->raw[0] = 0; s->linelen = 0; }
static void serial_tail(Serial *s, char *out, size_t outsz) {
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
static int serial_write_all(Serial *s, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    while (len) {
        DWORD n = 0;
        if (!WriteFile(s->h, p, (DWORD)len, &n, NULL) || n == 0) return -1;
        p += n; len -= n;
    }
    return 0;
}
static void serial_send_cmd(Serial *s, const char *cmd) {
    serial_write_all(s, cmd, strlen(cmd));
    serial_write_all(s, "\r", 1);
}
static void serial_send_line(Serial *s, const char *line) {
    serial_write_all(s, line, strlen(line));
    serial_write_all(s, "\n", 1);
}
static int serial_open_port(const char *port, Serial *s, char *err, size_t errsz) {
    memset(s, 0, sizeof(*s));
    s->h = INVALID_HANDLE_VALUE;
    char path[64];
    snprintf(path, sizeof(path), "\\\\.\\%s", port);
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        snprintf(err, errsz, "无法打开串口 %s（检查 TTL 是否插好/端口是否被占用）", port);
        return -1;
    }
    DCB dcb; memset(&dcb, 0, sizeof(dcb)); dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(h, &dcb)) { CloseHandle(h); snprintf(err, errsz, "GetCommState 失败"); return -1; }
    dcb.BaudRate = CBR_115200;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fErrorChar = FALSE;
    dcb.fNull = FALSE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    dcb.fAbortOnError = FALSE;
    dcb.XonChar = 0x11;
    dcb.XoffChar = 0x13;
    if (!SetCommState(h, &dcb)) { CloseHandle(h); snprintf(err, errsz, "SetCommState 失败"); return -1; }
    EscapeCommFunction(h, SETDTR);
    EscapeCommFunction(h, SETRTS);
    COMMTIMEOUTS ct; memset(&ct, 0, sizeof(ct));
    ct.ReadIntervalTimeout = 10;
    ct.ReadTotalTimeoutMultiplier = 0;
    ct.ReadTotalTimeoutConstant = 20;
    ct.WriteTotalTimeoutMultiplier = 0;
    ct.WriteTotalTimeoutConstant = 200;
    SetCommTimeouts(h, &ct);
    PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR);
    s->h = h;
    return 0;
}
static void serial_close(Serial *s) {
    if (s->h != INVALID_HANDLE_VALUE && s->h) CloseHandle(s->h);
    s->h = INVALID_HANDLE_VALUE;
}

static int serial_wait_prompt(Serial *s, int timeout_ms) {
    unsigned long long end = now_ms() + (unsigned long long)timeout_ms;
    while (now_ms() < end) {
        if (g_cancel) return -2;
        serial_poll(s, 80);
        if (serial_contains(s, "=>")) return 0;
    }
    return -1;
}
static void serial_drain(Serial *s, int quiet_ms, int max_ms) {
    unsigned long long start = now_ms(), last = start;
    unsigned long prev = s->rx_bytes;
    while (now_ms() - start < (unsigned long long)max_ms) {
        serial_poll(s, 50);
        unsigned long long t = now_ms();
        if (s->rx_bytes != prev) { prev = s->rx_bytes; last = t; }
        if (t - last >= (unsigned long long)quiet_ms) break;
    }
}

static const char *emmc_fail_hint(const char *msg) {
    if (!msg) return "检查日志和 TTL 串口";
    if (strstr(msg, "precheck-root-on-emmc")) return "笔记本当前系统运行在 eMMC 上，不是从 U 盘/TF 启动；已拒绝写入。";
    if (strstr(msg, "missing-bootimg")) return "卡内 boot_a 未生成（可能卡内缺少 /boot 文件或 python3）；未写入 eMMC。";
    if (strstr(msg, "merge-layout-mismatch")) return "eMMC p19/p20 布局不符；没有修改 GPT/rootfs。";
    if (strstr(msg, "merge-partition-mounted")) return "eMMC p19/p20 正在挂载，已拒绝写入。";
    if (strstr(msg, "boot-a-partition-too-small")) return "eMMC boot_a 分区小于 160MiB。";
    if (strstr(msg, "p20-smaller-than-rootfs")) return "eMMC p20 小于 U 盘 rootfs。";
    if (strstr(msg, "not-enough-free-space")) return "U 盘剩余空间不足备份；已拒绝写入。";
    if (strstr(msg, "logo-")) return "自定义 Logo 分区备份/写入/校验失败；eMMC 系统仍可启动。";
    if (strstr(msg, "root-on-emmc")) return "当前运行在 eMMC，不是 U 盘系统；已拒绝写入。";
    if (strstr(msg, "precheck-")) return "预检未通过，未向 eMMC 写入任何数据。";
    return "检查日志和卡内代理状态。";
}

static int send_usb_read(Serial *s, uint64_t addr, uint64_t lba, uint64_t size,
                         char *err, size_t errsz) {
    uint64_t off = 0;
    while (off < size) {
        uint64_t chunk = size - off;
        if (chunk > 1024 * 1024) chunk = 1024 * 1024;
        uint64_t sectors = (chunk + 511) / 512;
        char cmd[160];
        snprintf(cmd, sizeof(cmd), "usb read 0x%llx 0x%llx 0x%llx",
                 (unsigned long long)(addr + off),
                 (unsigned long long)(lba + off / 512),
                 (unsigned long long)sectors);
        serial_clear(s);
        serial_send_cmd(s, cmd);
        if (serial_wait_prompt(s, 15000) != 0) {
            seterr(err, errsz, "U-Boot usb read 超时（lba=%llu off=%llu）",
                   (unsigned long long)lba, (unsigned long long)off);
            return -1;
        }
        if (serial_contains(s, "USB read: error") || serial_contains(s, "Read error") ||
            serial_contains(s, "** Unable") || serial_contains(s, "Unknown command")) {
            seterr(err, errsz, "U-Boot usb read 失败（lba=%llu off=%llu）",
                   (unsigned long long)lba, (unsigned long long)off);
            return -1;
        }
        off += chunk;
    }
    return 0;
}

static int ttl_boot_usb(const char *port) {
    char err[512] = "";
    Serial ser;
    if (serial_open_port(port, &ser, err, sizeof(err)) != 0) { finish_fail(err); return -1; }
    DiskInfo di; RawCfg rcfg; int have_disk = 0;
    if (get_selected_disk(&di) == 0 && read_raw_config(di.number, di.size, &rcfg, err, sizeof(err)) == 0) {
        have_disk = 1;
        wlogf("TTL: 原始载荷区: UINITRD2 lba=%llu size=%llu crc=%08x；Logo size=%llu（读自U盘）",
              (unsigned long long)rcfg.uinit_lba, (unsigned long long)rcfg.uinit_size,
              rcfg.uinit_crc, (unsigned long long)rcfg.logo_size);
    } else if (load_saved_cfg(&rcfg, err, sizeof(err)) == 0) {
        wlogf("TTL: 原始载荷区: UINITRD2 lba=%llu size=%llu crc=%08x；Logo size=%llu（U盘已插到笔记本，读自本机保存的配置）",
              (unsigned long long)rcfg.uinit_lba, (unsigned long long)rcfg.uinit_size,
              rcfg.uinit_crc, (unsigned long long)rcfg.logo_size);
    } else {
        serial_close(&ser); finish_fail(err); return -1;
    }
    (void)have_disk;
    set_status("请插好准备好的 U 盘/TF 卡并接好 TTL，现在按笔记本电源键；程序正在发送 Ctrl+C 等待 U-Boot...");
    wlogf("TTL: 等待 U-Boot 提示符 =>（按电源键开机；长按 12 秒可强制关机）");
    serial_clear(&ser);
    unsigned long long ws = now_ms(), next_log = ws + 10000, next_ctrl = ws;
    int got = 0;
    while (now_ms() - ws < 240000) {
        if (g_cancel) { serial_close(&ser); finish_fail("已取消 TTL 引导"); return -1; }
        unsigned long long t = now_ms();
        if (t >= next_ctrl) { uint8_t c = 0x03; serial_write_all(&ser, &c, 1); next_ctrl += 100; }
        serial_poll(&ser, 30);
        if (serial_contains(&ser, "=>")) { got = 1; break; }
        if (ser.saw_linux_version || ser.saw_emmc_cmdline) {
            char tail[240]; serial_tail(&ser, tail, sizeof(tail));
            wlogf("TTL: 未进入 U-Boot，检测到系统已开始启动（最后输出: %.180s）", tail);
            serial_close(&ser);
            finish_fail("未进入 U-Boot：检测到操作系统已经开始启动（通常是从 eMMC 启动），Ctrl+C 没有打断 U-Boot。\n"
                        "请检查 TTL 接线：模块 TXD → 笔记本 RX、模块 RXD → 笔记本 TX、GND 共地；并确认笔记本已关机后再点按钮、再按电源键。\n"
                        "（新版本会立即停止等待，不再卡住；可按停止/关闭窗口退出）");
            return -1;
        }
        if (now_ms() >= next_log) { wlogf("TTL: 仍在等待 U-Boot（%llu 秒）...请按电源键开机", (now_ms() - ws) / 1000); next_log += 10000; }
    }
    if (!got) { serial_close(&ser); finish_fail("TTL 超时：未检测到 U-Boot => 提示符。检查 U 盘/TF、TTL 接线/端口和电源键操作"); return -1; }
    wlogf("TTL: 已进入 U-Boot =>，等待 Ctrl+C 缓冲清空...");
    serial_drain(&ser, 500, 8000);
    serial_clear(&ser);
    serial_write_all(&ser, "\r", 1);
    if (serial_wait_prompt(&ser, 5000) != 0) {
        char tail[240]; serial_tail(&ser, tail, sizeof(tail));
        serial_close(&ser); finish_fail("U-Boot 提示符同步失败"); return -1;
    }
    serial_drain(&ser, 250, 3000);
    serial_clear(&ser);
    delay_ms(150);
    wlogf("TTL: U-Boot 提示符已就绪");
    set_progress(150);
    int ok_storage = 0;
    for (int attempt = 1; attempt <= 3 && !ok_storage; attempt++) {
        serial_clear(&ser);
        serial_send_cmd(&ser, "usb reset");
        if (g_cancel) { serial_close(&ser); finish_fail("已取消 TTL 引导"); return -1; }
        if (serial_wait_prompt(&ser, 30000) != 0) { serial_close(&ser); finish_fail(g_cancel ? "已取消 TTL 引导" : "U-Boot usb reset 后未返回 =>"); return -1; }
        delay_ms(120);
        serial_clear(&ser);
        serial_send_cmd(&ser, "usb storage");
        if (serial_wait_prompt(&ser, 15000) != 0) { serial_close(&ser); finish_fail(g_cancel ? "已取消 TTL 引导" : "U-Boot usb storage 超时未返回 =>"); return -1; }
        if (serial_contains(&ser, "0 Storage Device(s) found")) {
            wlogf("TTL: usb storage 第 %d 次未发现 U 盘/TF", attempt);
            set_status("未发现 U 盘/TF，重试 USB 枚举...");
            delay_ms(800);
            continue;
        }
        if (serial_contains(&ser, "Device 0:") || serial_contains(&ser, "Storage Device(s) found")) {
            ok_storage = 1; break;
        }
        delay_ms(500);
    }
    if (!ok_storage) { serial_close(&ser); finish_fail("U-Boot 未发现 U 盘/TF 存储设备。请断电，把读卡器插紧到可用 USB-A 口后重试"); return -1; }
    wlogf("TTL: usb storage 已发现 U 盘/TF");
    set_progress(300);
    const char *cmds[] = {
        "fatload usb 0:1 0x280000 Image",
        "fatload usb 0:1 0xa100000 dtb/rockchip/rk3568-zte-w600e5g.dtb"
    };
    for (int i = 0; i < 2; i++) {
        set_status("TTL: %s", cmds[i]);
        delay_ms(120);
        serial_clear(&ser);
        serial_send_cmd(&ser, cmds[i]);
        int good = 0;
        unsigned long long fs = now_ms(), next_fat_log = fs + 5000;
        while (now_ms() - fs < 120000) {
            if (g_cancel) { serial_close(&ser); finish_fail("已取消 TTL 引导"); return -1; }
            serial_poll(&ser, 80);
            if (serial_contains(&ser, "bytes read")) { good = 1; break; }
            if (serial_contains(&ser, "File not found") || serial_contains(&ser, "Unable to read file") ||
                serial_contains(&ser, "** Unable") || serial_contains(&ser, "** Bad") ||
                serial_contains(&ser, "Bad device") || serial_contains(&ser, "Invalid partition") ||
                serial_contains(&ser, "Wrong partition") || serial_contains(&ser, "Unrecognized filesystem") ||
                serial_contains(&ser, "Failed to load") || serial_contains(&ser, "Unknown command")) {
                serial_close(&ser);
                finish_fail("U-Boot fatload 失败（请确认卡是刚用本工具写入的）");
                return -1;
            }
            if (serial_contains(&ser, "=>")) { serial_close(&ser); finish_fail("U-Boot fatload 失败（无 bytes read）"); return -1; }
            if (now_ms() >= next_fat_log) { wlogf("TTL: 等待 %.120s（%llu 秒）...", cmds[i], (now_ms() - fs) / 1000); next_fat_log += 5000; }
        }
        if (!good) { serial_close(&ser); finish_fail("U-Boot fatload 超时(120 秒)"); return -1; }
        if (serial_wait_prompt(&ser, 8000) != 0) { serial_close(&ser); finish_fail(g_cancel ? "已取消 TTL 引导" : "U-Boot fatload 后未返回提示符"); return -1; }
        wlogf("TTL: %.200s -> OK", cmds[i]);
        delay_ms(120);
    }
    set_status("TTL: 从卡末尾原始区加载注入的 UINITRD2...");
    wlogf("TTL: usb read raw UINITRD2 @0xa200000 lba=%llu size=%llu",
          (unsigned long long)rcfg.uinit_lba, (unsigned long long)rcfg.uinit_size);
    if (send_usb_read(&ser, 0xa200000, rcfg.uinit_lba, rcfg.uinit_size, err, sizeof(err)) != 0) {
        serial_close(&ser); finish_fail(err); return -1;
    }
    wlogf("TTL: usb read raw UINITRD2 -> OK");
    /* Verify RAM contents against standard CRC32: Image 9126fd39, dtb 8c6da1cb, UINITRD2 cfg.uinit_crc. */
    {
        char cmdbuf[128]; char expect[16];
        struct { const char *what; const char *expect; } checks[3];
        checks[0].what = "Image"; checks[0].expect = "9126fd39";
        checks[1].what = "dtb"; checks[1].expect = "8c6da1cb";
        checks[2].what = "UINITRD2"; snprintf(expect, sizeof(expect), "%08x", rcfg.uinit_crc); checks[2].expect = expect;
        const char *cmdsz[3];
        cmdsz[0] = "crc32 0x280000 0x2b66a00";
        cmdsz[1] = "crc32 0xa100000 0x2f696";
        snprintf(cmdbuf, sizeof(cmdbuf), "crc32 0xa200000 0x%llx", (unsigned long long)rcfg.uinit_size);
        cmdsz[2] = cmdbuf;
        for (int ci = 0; ci < 3; ci++) {
            serial_clear(&ser);
            serial_send_cmd(&ser, cmdsz[ci]);
            if (serial_wait_prompt(&ser, 5000) != 0) { serial_close(&ser); finish_fail("U-Boot crc32 后未返回 =>"); return -1; }
            int ok = strstr(ser.raw, checks[ci].expect) != NULL;
            wlogf("TTL: RAM CRC %s 期望=%s 结果=%s", checks[ci].what, checks[ci].expect, ok ? "一致" : "不一致");
            if (!ok) {
                serial_close(&ser);
                char m[256]; snprintf(m, sizeof(m), "%s 载入内存后 CRC32 不符（期望 %s）：U-Boot 从 U 盘读取出错", checks[ci].what, checks[ci].expect);
                finish_fail(m); return -1;
            }
            delay_ms(80);
        }
    }
    set_status("TTL: 启动 U 盘/TF 系统...");
    serial_clear(&ser);
    serial_send_cmd(&ser,
        "setenv bootargs \"root=/dev/sda2 rootwait rootfstype=ext4 "
        "console=ttyS2,115200 earlycon consoleblank=0 loglevel=7 cma=256M\"");
    if (serial_wait_prompt(&ser, 5000) != 0) { serial_close(&ser); finish_fail("U-Boot setenv 后未返回 =>"); return -1; }
    /* Confirm the environment really took the command line (long serial
     * commands can be truncated by a U-Boot CLI buffer). */
    delay_ms(80);
    serial_clear(&ser);
    serial_send_cmd(&ser, "printenv bootargs");
    if (serial_wait_prompt(&ser, 3000) != 0) { serial_close(&ser); finish_fail("U-Boot printenv bootargs 后未返回 =>"); return -1; }
    if (strstr(ser.raw, "bootargs=root=/dev/sda2") == NULL)
        wlogf("警告：printenv 未看到预期的 bootargs=root=/dev/sda2 开头");
    delay_ms(100);
    serial_clear(&ser);
    serial_send_cmd(&ser, "booti 0x280000 0xa200000 0xa100000");
    set_progress(400);
    wlogf("TTL: booti 已发送，等待 U 盘系统启动和串口代理就绪...");
    set_status("等待 U 盘系统启动（首次启动可能需要几十秒）...");
    int ready = 0;
    unsigned long long bs = now_ms(), next_bl = bs + 10000;
    while (now_ms() - bs < 180000) {
        if (g_cancel) { serial_close(&ser); finish_fail("已取消 TTL 引导"); return -1; }
        serial_poll(&ser, 200);
        if (ser.saw_agent_ready) { ready = 1; break; }
        if (ser.saw_emmc_cmdline) {
            serial_close(&ser);
            finish_fail("检测到系统从 eMMC 启动（root=/dev/mmcblk0p20），不是 U 盘系统。\n"
                        "说明 booti 没有成功启动 U 盘：请格式化后的日志确认是哪一步失败（fatload/booti/rootfs），或本卡未被正确准备。");
            return -1;
        }
        if (ser.saw_getty_ttyS2 && !ser.saw_agent_ready && now_ms() - ser.getty_ms > 3000) {
            serial_close(&ser);
            finish_fail("U 盘系统已启动，但串口代理没有运行（ttyS2 被 Serial Getty 占用）。请用本工具重新执行第 2 步准备卡后再试。");
            return -1;
        }
        if (now_ms() >= next_bl) { wlogf("等待 U 盘系统/串口代理就绪（%llu 秒）...", (now_ms() - bs) / 1000); next_bl += 10000; }
    }
    if (!ready) { serial_close(&ser); finish_fail("180 秒内未检测到串口代理 ZTE_AGENT_READY。请查看笔记本屏幕/日志"); return -1; }
    serial_close(&ser);
    wlogf("TTL: 检测到 ZTE_AGENT_READY，U 盘系统已启动，串口代理就绪");
    finish_ok("已引导到 U 盘系统", "串口代理已就绪。请先在笔记本上确认系统正常，然后再点“写入笔记本 eMMC”。");
    return 0;
}

static int emmc_flash(const char *port) {
    char err[512] = "";
    Serial ser;
    if (serial_open_port(port, &ser, err, sizeof(err)) != 0) { finish_fail(err); return -1; }
    set_status("正在通过 TTL 检查 U 盘串口代理...");
    set_progress(50);
    serial_clear(&ser);
    serial_send_line(&ser, "ZTE_AGENT_PING");
    int got_pong = 0;
    unsigned long long ps = now_ms();
    while (now_ms() - ps < 8000) { if (g_cancel) { serial_close(&ser); finish_fail("已取消"); return -1; } serial_poll(&ser, 100); if (ser.saw_agent_pong) { got_pong = 1; break; } }
    if (!got_pong) {
        serial_close(&ser);
        finish_fail("未检测到 U 盘串口代理：请先点“一键引导到 U 盘启动”，等待 U 盘系统启动后再试（不接受未准备的卡）");
        return -1;
    }
    wlogf("TTL 串口握手成功（内部标记 PONG；不是网络 ping，不需要联网）");
    set_progress(80);
    set_status("预检中：检查卡内 boot_a、eMMC 分区/挂载/容量/剩余空间...");
    serial_clear(&ser);
    serial_send_line(&ser, "ZTE_AGENT_CHECK");
    int check_ok = 0, check_fail = 0;
    unsigned long long cs = now_ms();
    while (now_ms() - cs < 5000) {
        if (g_cancel) { serial_close(&ser); finish_fail("已取消"); return -1; }
        serial_poll(&ser, 100);
        if (ser.saw_check_ok) { check_ok = 1; break; }
        if (ser.saw_check_fail) { check_fail = 1; break; }
    }
    if (check_fail) {
        char msg[512]; snprintf(msg, sizeof(msg), "预检未通过，未向 eMMC 写入任何数据：%.200s\n%s", ser.check_fail, emmc_fail_hint(ser.check_fail));
        serial_close(&ser); finish_fail(msg); return -1;
    }
    if (!check_ok) {
        serial_close(&ser);
        finish_fail("预检未通过：卡内串口代理不响应预检指令（旧代理），未写入任何数据。请关机后重新执行第 2 步准备卡。");
        return -1;
    }
    wlogf("TTL: 预检通过: %.240s", ser.check_info);
    set_progress(120);
    set_status("预检通过，发送写入 eMMC 指令（自动合并 p19+p20 到 26.6GiB p20）...");
    char token[128];
    snprintf(token, sizeof(token), "ZTE_FLASH_EMMC_NOW %ld", (long)time(NULL));
    ser.saw_kernel_panic = 0; ser.saw_fail = 0; ser.fail_msg[0] = 0;
    serial_send_line(&ser, token);
    int got_ack = 0;
    unsigned long long as = now_ms();
    while (now_ms() - as < 10000) {
        serial_poll(&ser, 100);
        if (ser.saw_agent_ack) { got_ack = 1; break; }
        if (ser.saw_fail) {
            char msg[512]; snprintf(msg, sizeof(msg), "串口代理拒绝/失败：%.200s\n%s", ser.fail_msg, emmc_fail_hint(ser.fail_msg));
            serial_close(&ser); finish_fail(msg); return -1;
        }
    }
    if (!got_ack) { serial_close(&ser); finish_fail("串口代理未确认写入指令（请重新执行第 2 步准备卡）"); return -1; }
    wlogf("代理已确认，开始备份和复制（约数分钟，请勿断电/拔卡）");
    set_progress(150);
    int ok_seen = 0;
    unsigned long long is = now_ms(), ok_time = 0, next_il = is + 5000;
    while (now_ms() - is < 3600000) {
        if (g_cancel) {
            serial_close(&ser);
            finish_warn("已取消等待", "已停止监视串口；如果设备端已经开始写 eMMC，它会继续完成，请勿断电直到确认结束。");
            return -1;
        }
        serial_poll(&ser, 200);
        if (!ok_seen && ser.saw_kernel_panic) {
            serial_close(&ser);
            finish_fail("eMMC 安装期间内核 panic（Kernel panic / hung_task），安装已中断。请重新准备卡并重试。");
            return -1;
        }
        if (ser.saw_fail && !ok_seen) {
            char msg[512]; snprintf(msg, sizeof(msg), "eMMC 安装失败：%.200s\n%s", ser.fail_msg[0] ? ser.fail_msg : "device agent error", emmc_fail_hint(ser.fail_msg));
            serial_close(&ser); finish_fail(msg); return -1;
        }
        if (ser.step_flag) {
            ser.step_flag = 0;
            wlogf("自动安装阶段: %.100s", ser.step);
            if (strcmp(ser.step, "backup_gpt") == 0) { set_progress(200); set_status("备份 eMMC 原 GPT..."); }
            else if (strcmp(ser.step, "merge_gpt") == 0) { set_progress(230); set_status("合并 p19+p20 为 26.6GiB p20..."); }
            else if (strcmp(ser.step, "merge_gpt_already") == 0) { set_progress(230); set_status("p19/p20 已合并，继续复制 rootfs..."); }
            else if (strcmp(ser.step, "backup_boot_a") == 0) { set_progress(250); set_status("备份 eMMC boot_a..."); }
            else if (strcmp(ser.step, "backup_logo") == 0) { set_progress(265); set_status("备份 eMMC logo 分区 p17..."); }
            else if (strcmp(ser.step, "copy_rootfs") == 0) { set_progress(300); set_status("复制 rootfs 到 eMMC p20（约 10~25 分钟，请勿断电/拔卡）..."); }
            else if (strcmp(ser.step, "resize") == 0) { set_progress(550); set_status("e2fsck + resize2fs p20..."); }
            else if (strcmp(ser.step, "write_boot_a") == 0) { set_progress(800); set_status("写入并校验 eMMC boot_a..."); }
            else if (strcmp(ser.step, "write_logo") == 0) { set_progress(860); set_status("写入并校验 eMMC logo 分区 p17..."); }
        }
        if (ser.saw_ok && !ok_seen) {
            ok_seen = 1; ok_time = now_ms(); set_progress(900);
            set_status("eMMC 安装完成，等待自动重启到 eMMC...");
            wlogf("TTL: 收到 ZTE_EMMC_INSTALL_OK，等待重启到 eMMC");
        }
        if (ok_seen && ser.saw_emmc_cmdline) {
            serial_close(&ser);
            finish_ok("写入 eMMC 完成", "检测到 eMMC 启动命令行 root=/dev/mmcblk0p20，系统已从 eMMC 启动。");
            return 0;
        }
        if (ok_seen && now_ms() - ok_time > 180000) {
            serial_close(&ser);
            finish_warn("完成（需确认）", "已收到 ZTE_EMMC_INSTALL_OK 并检测到重启，但未捕获到 eMMC 启动命令行。请查看笔记本屏幕确认已进入 eMMC 系统。");
            return 0;
        }
        if (!ok_seen && now_ms() - is > 3600000) { serial_close(&ser); finish_fail("等待 eMMC 自动安装超时（60 分钟）"); return -1; }
        if (!ok_seen && now_ms() >= next_il) { wlogf("等待 eMMC 安装（%llu 秒）...", (now_ms() - is) / 1000); next_il += 5000; }
    }
    serial_close(&ser);
    finish_fail("等待 eMMC 安装/启动超时");
    return -1;
}

static int op_logo_only(const char *port) {
    char err[256] = "";
    Serial ser;
    if (serial_open_port(port, &ser, err, sizeof(err)) != 0) { finish_fail(err); return -1; }
    set_status("TTL 串口握手：检测卡内代理与自定义 Logo...");
    set_progress(100);
    serial_clear(&ser);
    serial_send_line(&ser, "ZTE_AGENT_CHECK");
    int check_ok = 0;
    unsigned long long dl = now_ms() + 8000;
    while (now_ms() < dl) {
        serial_poll(&ser, 100);
        if (ser.saw_check_ok) { check_ok = 1; break; }
        if (ser.saw_check_fail) break;
    }
    if (!check_ok) {
        char msg[512]; snprintf(msg, sizeof(msg), "预检失败，未写入任何数据：%s", ser.saw_check_fail ? ser.check_fail : "卡内代理无响应");
        serial_close(&ser); finish_fail(msg); return -1;
    }
    set_progress(200);
    set_status("预检通过，发送“仅更新开机 Logo”指令...");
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
        char msg[512]; snprintf(msg, sizeof(msg), "更新开机 Logo 失败：%s", ser.logo_fail[0] ? ser.logo_fail : "串口代理未确认");
        serial_close(&ser); finish_fail(msg); return -1;
    }
    set_progress(350);
    unsigned long long st = now_ms();
    int ok = 0;
    while (now_ms() - st < 300000) {
        if (g_cancel) { serial_close(&ser); finish_warn("已取消等待", "已停止监视串口；设备端可能仍在写入 Logo。"); return -1; }
        serial_poll(&ser, 150);
        if (ser.step_flag) {
            ser.step_flag = 0;
            wlogf("自动安装阶段: %.100s", ser.step);
            if (strcmp(ser.step, "backup_logo") == 0) { set_progress(450); set_status("备份原 eMMC logo 分区 p17..."); }
            else if (strcmp(ser.step, "write_logo") == 0) { set_progress(700); set_status("写入并校验 eMMC logo 分区 p17..."); }
        }
        if (ser.logo_fail[0]) {
            serial_close(&ser); finish_fail(ser.logo_fail); return -1;
        }
        if (ser.saw_logo_ok) { ok = 1; break; }
    }
    serial_close(&ser);
    if (!ok) { finish_fail("等待更新开机 Logo 超时（5 分钟）"); return -1; }
    finish_ok("仅更新 Logo 完成", "自定义开机 Logo 已写入 eMMC p17（两份 BMP）并校验 SHA256；原 p17 备份在卡内 /root/recovery/bk_logo_prev.img。");
    return 0;
}

/* ---------------- Card write / prepare ---------------- */
static void raw_write_fail(char *err, size_t errsz, long long done, size_t wlen, DWORD we) {
    wlogf("写入磁盘失败：偏移 %lld，raw_off %llu，块长度 %zu，Win32 错误 %lu",
          done, (unsigned long long)g_raw_off, wlen, (unsigned long)we);
    snprintf(err, errsz, "写入磁盘失败（偏移 %.1f MB，Win32 错误 %lu：%s）",
             (double)done / 1048576.0, (unsigned long)we,
             we == ERROR_ACCESS_DENIED ? "访问被拒绝，卷可能未锁定或被安全机制拦截" :
             we == ERROR_WRITE_PROTECT ? "U 盘写保护" :
             we == ERROR_INVALID_PARAMETER ? "参数无效/扇区对齐问题" : "请查看日志");
}

/* Write the image body (everything after the first 1 MiB) while the source
 * GPT is still NOT on the target. Windows re-reads/mounts partitions as soon
 * as a new GPT header lands in sector 0-33; if that happens mid-write, later
 * WriteFile calls inside volume extents fail with ERROR_ACCESS_DENIED. So we
 * write body -> patch bootfs -> write first 1 MiB (GPT/boot) last. */
static int write_image_body(DiskCtx *d, const char *image, unsigned long long disksize,
                            uint64_t *boot_off, uint64_t *boot_size, char *err, size_t errsz) {
    FILE *f = wfopen_utf8(image, L"rb");
    if (!f) { snprintf(err, errsz, "无法打开镜像文件（检查路径/权限）"); return -1; }
    _fseeki64(f, 0, SEEK_END);
    long long isz = _ftelli64(f);
    if (isz <= 0) { fclose(f); snprintf(err, errsz, "镜像文件为空或无效"); return -1; }
    if (!disksize) { fclose(f); snprintf(err, errsz, "无法获取目标 U 盘容量，请刷新后重试"); return -1; }
    if ((unsigned long long)isz > disksize) { fclose(f); snprintf(err, errsz, "目标 U 盘容量不足（镜像大于 U 盘）"); return -1; }
    if (isz <= 1024 * 1024) { fclose(f); snprintf(err, errsz, "镜像文件过小（小于 1 MiB）"); return -1; }
    if (parse_gpt_bootfs_file(f, boot_off, boot_size, err, errsz) != 0) { fclose(f); return -1; }
    if (*boot_off < 1024 * 1024 || *boot_size == 0 ||
        *boot_off > (uint64_t)isz || *boot_size > (uint64_t)isz - *boot_off) {
        fclose(f);
        snprintf(err, errsz, "镜像 bootfs 分区位置异常（offset=%llu size=%llu）",
                 (unsigned long long)*boot_off, (unsigned long long)*boot_size);
        return -1;
    }
    wlogf("镜像大小 %.1f MB，bootfs @ %.1f MB（写入顺序：主体 -> 卡准备 -> GPT/引导头最后写）",
          (double)isz / 1048576.0, (double)*boot_off / 1048576.0);
    const size_t CH = 4 * 1024 * 1024;
    uint8_t *buf = (uint8_t *)malloc(CH);
    if (!buf) { fclose(f); snprintf(err, errsz, "内存不足"); return -1; }
    _fseeki64(f, 1024 * 1024, SEEK_SET);
    long long done = 1024 * 1024;
    set_status("正在写入镜像主体（最后写分区表，避免 Windows 中途挂载新分区）...");
    while (done < isz) {
        if (g_cancel) { free(buf); fclose(f); snprintf(err, errsz, "已取消 U 盘写入（卡上数据不完整，请重新写入）"); return -1; }
        size_t want = CH;
        if ((long long)want > isz - done) want = (size_t)(isz - done);
        size_t got = fread(buf, 1, want, f);
        if (got == 0) { free(buf); fclose(f); snprintf(err, errsz, "读取镜像失败（偏移 %.1f MB）", (double)done / 1048576.0); return -1; }
        size_t wlen = got;
        if (wlen % 512) {
            size_t pad = 512 - (wlen % 512);
            memset(buf + wlen, 0, pad);
            wlen += pad;
        }
        if (raw_write(d, (uint64_t)done, buf, wlen) != 0) {
            raw_write_fail(err, errsz, done, wlen, g_raw_err);
            free(buf); fclose(f);
            return -1;
        }
        done += (long long)got;
        set_progress((int)((done * 800) / isz));
    }
    free(buf); fclose(f);
    if (!FlushFileBuffers(d->h)) {
        DWORD fe = GetLastError();
        wlogf("FlushFileBuffers 失败：Win32 错误 %lu", (unsigned long)fe);
        snprintf(err, errsz, "刷新磁盘缓存失败（Win32 错误 %lu）", (unsigned long)fe);
        return -1;
    }
    return 0;
}

static int write_image_head(DiskCtx *d, const char *image, char *err, size_t errsz) {
    const size_t CH = 1024 * 1024;
    uint8_t *buf = (uint8_t *)malloc(CH);
    if (!buf) { snprintf(err, errsz, "内存不足"); return -1; }
    FILE *f = wfopen_utf8(image, L"rb");
    if (!f) { free(buf); snprintf(err, errsz, "无法打开镜像文件（检查路径/权限）"); return -1; }
    if (fread(buf, 1, CH, f) != CH) {
        free(buf); fclose(f); snprintf(err, errsz, "读取镜像前 1 MiB 失败"); return -1;
    }
    fclose(f);
    if (raw_write(d, 0, buf, CH) != 0) {
        raw_write_fail(err, errsz, 0, CH, g_raw_err);
        free(buf);
        return -1;
    }
    free(buf);
    if (!FlushFileBuffers(d->h)) {
        DWORD fe = GetLastError();
        wlogf("最后 1 MiB 已写入，但 FlushFileBuffers 返回错误 %lu（数据已由 write-through 写入，继续）", (unsigned long)fe);
    }
    return 0;
}

static int prepare_card_on_disk_at(DiskLock *dl, uint64_t poff, uint64_t psize, char *err, size_t errsz) {
    (void)psize;
    DiskCtx dc;
    dc.h = dl->disk;
    FatIo fio = { &dc, raw_read, raw_write };
    Fat fat;
    if (fat_init(&fat, fio, poff, err, errsz) != 0) return -1;
    int ok = 0;
    if (fat_file_exists(&fat, "Image", &ok, err, errsz) != 0) { fat_close(&fat); return -1; }
    if (!ok) { fat_close(&fat); snprintf(err, errsz, "卡 bootfs 缺少 Image，可能镜像未写入或不是 Armbian 镜像"); return -1; }
    ok = 0;
    if (fat_file_exists(&fat, "dtb/rockchip/rk3568-zte-w600e5g.dtb", &ok, err, errsz) != 0) { fat_close(&fat); return -1; }
    if (!ok) { fat_close(&fat); snprintf(err, errsz, "卡 bootfs 缺少 rk3568-zte-w600e5g.dtb，不是 W600E5G 镜像"); return -1; }
    uint8_t *uinit = NULL; size_t uinitlen = 0;
    if (fat_read_file(&fat, "uInitrd", &uinit, &uinitlen, err, errsz) != 0) { fat_close(&fat); return -1; }
    uint8_t *logo = NULL; size_t logolen = 0;
    if (g_custom_logo && g_logo_path[0]) {
        if (load_logo_file(g_logo_path, &logo, &logolen, err, errsz) != 0) { free(uinit); fat_close(&fat); return -1; }
    }
    InjectFiles inj = { agent_script, agent_script_len, agent_unit, agent_unit_len,
                        mkbootimg_py, mkbootimg_py_len, hook_script, hook_script_len };
    uint8_t *patched = NULL; size_t patchedlen = 0;
    /* Keep the custom BMP OUT of UINITRD2: embedding a 6 MiB logo pushes the
     * uImage ramdisk to ~23.7 MiB, which the vendor U-Boot/kernel booti path
     * resets right after "Starting kernel ...". Store it as a separate FAT
     * root file instead; the card agent copies it to rootfs before building
     * boot_a / writing p17. */
    if (patch_initrd(uinit, uinitlen, &inj, NULL, 0, &patched, &patchedlen, err, errsz) != 0) {
        free(uinit); free(logo); fat_close(&fat); return -1;
    }
    if (fat_write_root_file(&fat, "UINITRD2", patched, patchedlen, err, errsz) != 0) {
        free(uinit); free(logo); free(patched); fat_close(&fat); return -1;
    }
    if (logo && logolen > 0) {
        if (fat_write_root_file(&fat, "CUSTOM.BMP", logo, logolen, err, errsz) != 0) {
            free(uinit); free(logo); free(patched); fat_close(&fat); return -1;
        }
        if (fat_write_root_file(&fat, "LOGO.TXT", (const uint8_t *)"custom\n", 7, err, errsz) != 0) {
            free(uinit); free(logo); free(patched); fat_close(&fat); return -1;
        }
    } else {
        if (fat_write_root_file(&fat, "LOGO.TXT", (const uint8_t *)"default\n", 8, err, errsz) != 0) {
            free(uinit); free(patched); fat_close(&fat); return -1;
        }
    }
    wlogf("已写入卡 bootfs：UINITRD2（%zu 字节，注入串口代理 + 设备端 boot_a 生成器）；%s",
          patchedlen, logo ? "自定义 Logo 单独存为 CUSTOM.BMP（不嵌入 initrd）" : "默认 Logo（LOGO.TXT=default）");
    free(uinit); free(logo); free(patched);
    fat_close(&fat);
    FlushFileBuffers(dl->disk);
    return 0;
}

static int volume_path_join(wchar_t *dst, size_t cap, const wchar_t *dir, const wchar_t *name);

static int path_has_bootfs(const wchar_t *dir) {
    wchar_t p[MAX_PATH * 4];
    if (volume_path_join(p, ARRAYSIZE(p), dir, L"Image") != 0 ||
        GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) return 0;
    if (volume_path_join(p, ARRAYSIZE(p), dir, L"uInitrd") != 0 ||
        GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) return 0;
    if (volume_path_join(p, ARRAYSIZE(p), dir, L"dtb\\rockchip\\rk3568-zte-w600e5g.dtb") != 0 ||
        GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) return 0;
    return 1;
}

/* Returns 1=match, 0=other disk, -1=unknown (extent query failed). */
static int volume_disk_check(const wchar_t *devpath, int disknum) {
    HANDLE h = CreateFileW(devpath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    uint8_t b[4096]; DWORD ret = 0;
    int res = -1;
    if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, b, sizeof(b), &ret, NULL)) {
        VOLUME_DISK_EXTENTS *v = (VOLUME_DISK_EXTENTS *)b;
        res = 0;
        for (DWORD i = 0; i < v->NumberOfDiskExtents; i++) {
            if ((DWORD)v->Extents[i].DiskNumber == (DWORD)disknum) { res = 1; break; }
        }
    }
    CloseHandle(h);
    return res;
}

/* Find the mounted volume path for the bootfs partition. We deliberately do
 * not rely on matching GPT offset to volume extents (some USB readers/volumes
 * report extents oddly); instead check every mounted volume for the unique
 * bootfs files (Image + uInitrd + rk3568-zte-w600e5g.dtb) and, when possible,
 * require the volume to live on the selected physical disk. */
static int find_partition_mount(int disknum, uint64_t part_off,
                                wchar_t *out, size_t outcap,
                                wchar_t *temp_mnt, size_t tempcap, int *mounted_by_us,
                                char *err, size_t errsz) {
    (void)part_off;
    *mounted_by_us = 0;
    temp_mnt[0] = 0;
    wchar_t p[MAX_PATH * 4];

    /* 1) Drive letters (normal case: Windows assigns bootfs a letter). */
    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; i++) {
        if (!(drives & (1u << i))) continue;
        wchar_t root[4] = { (wchar_t)(L'A' + i), L':', L'\\', 0 };
        if (!path_has_bootfs(root)) continue;
        wchar_t dev[16];
        swprintf(dev, ARRAYSIZE(dev), L"\\\\.\\%c:", (wchar_t)(L'A' + i));
        int chk = volume_disk_check(dev, disknum);
        if (chk == 0) continue; /* that file layout belongs to another disk */
        wcsncpy(out, root, outcap - 1); out[outcap - 1] = 0;
        wlogf("找到 bootfs 卷：%ls（磁盘匹配=%s）", root, chk == 1 ? "是" : "未知");
        return 0;
    }

    /* 2) Volume GUID paths without a drive letter. */
    WCHAR vol[MAX_PATH * 4];
    HANDLE fv = FindFirstVolumeW(vol, ARRAYSIZE(vol));
    if (fv == INVALID_HANDLE_VALUE) {
        seterr(err, errsz, "FindFirstVolumeW 失败（Win32 错误 %lu）", (unsigned long)GetLastError());
        return -1;
    }
    int rc = -1;
    do {
        int chk = volume_disk_check(vol, disknum);
        if (chk == 0) continue;
        /* Try direct GUID path first (works if volume is mounted). */
        if (path_has_bootfs(vol)) {
            wcsncpy(out, vol, outcap - 1); out[outcap - 1] = 0;
            rc = 0; break;
        }
        WCHAR names[2048]; DWORD nlen = 0;
        if (GetVolumePathNamesForVolumeNameW(vol, names, ARRAYSIZE(names), &nlen) && nlen > 0) {
            const wchar_t *q = names;
            while (*q) {
                if (path_has_bootfs(q)) {
                    wcsncpy(out, q, outcap - 1); out[outcap - 1] = 0;
                    rc = 0; break;
                }
                q += wcslen(q) + 1;
            }
            if (rc == 0) break;
        }
        /* No usable mount point: mount temporarily and inspect. */
        WCHAR tmp[MAX_PATH]; GetTempPathW(ARRAYSIZE(tmp), tmp);
        swprintf(temp_mnt, tempcap, L"%szte_bootfs_mnt_%lu\\", tmp, (unsigned long)GetCurrentProcessId());
        CreateDirectoryW(temp_mnt, NULL);
        if (!SetVolumeMountPointW(temp_mnt, vol)) {
            temp_mnt[0] = 0;
            continue;
        }
        if (path_has_bootfs(temp_mnt)) {
            *mounted_by_us = 1;
            wcsncpy(out, temp_mnt, outcap - 1); out[outcap - 1] = 0;
            rc = 0; break;
        }
        DeleteVolumeMountPointW(temp_mnt);
        RemoveDirectoryW(temp_mnt);
        temp_mnt[0] = 0;
    } while (FindNextVolumeW(fv, vol, ARRAYSIZE(vol)));
    FindVolumeClose(fv);
    if (rc != 0) {
        seterr(err, errsz,
               "找不到含 uInitrd/Image/设备树的 bootfs 分区卷：请确认 U 盘第一个分区在 Windows 里可见且未加密/写保护");
    }
    return rc;
}

static int volume_path_join(wchar_t *dst, size_t cap, const wchar_t *dir, const wchar_t *name) {
    size_t n = wcslen(dir);
    if (n == 0 || n + wcslen(name) + 1 >= cap) return -1;
    swprintf(dst, cap, L"%ls%ls", dir, name);
    return 0;
}

static int volume_read_file(const wchar_t *dir, const wchar_t *name,
                            uint8_t **out, size_t *outlen, char *err, size_t errsz) {
    WCHAR path[MAX_PATH * 4];
    if (volume_path_join(path, ARRAYSIZE(path), dir, name) != 0) { seterr(err, errsz, "路径过长"); return -1; }
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        seterr(err, errsz, "无法读取卡上 %ls（Win32 错误 %lu）", name, (unsigned long)GetLastError());
        return -1;
    }
    LARGE_INTEGER sz; sz.QuadPart = 0;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (LONGLONG)512 * 1024 * 1024) {
        CloseHandle(h); seterr(err, errsz, "卡上 %ls 大小异常（%lld）", name, (long long)sz.QuadPart); return -1;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz.QuadPart);
    if (!buf) { CloseHandle(h); seterr(err, errsz, "内存不足"); return -1; }
    size_t done = 0, want = (size_t)sz.QuadPart;
    while (done < want) {
        DWORD got = 0, chunk = (DWORD)((want - done) > (1u << 20) ? (1u << 20) : (want - done));
        if (!ReadFile(h, buf + done, chunk, &got, NULL) || got == 0) {
            CloseHandle(h); free(buf);
            seterr(err, errsz, "读取卡上 %ls 失败（Win32 错误 %lu）", name, (unsigned long)GetLastError());
            return -1;
        }
        done += got;
    }
    CloseHandle(h);
    *out = buf; *outlen = want;
    return 0;
}

static int volume_write_file(const wchar_t *dir, const wchar_t *name,
                             const void *buf, size_t len, char *err, size_t errsz) {
    WCHAR path[MAX_PATH * 4];
    if (volume_path_join(path, ARRAYSIZE(path), dir, name) != 0) { seterr(err, errsz, "路径过长"); return -1; }
    HANDLE h = INVALID_HANDLE_VALUE;
    DWORD lasterr = 0;
    for (int attempt = 0; attempt < 10; attempt++) {
        h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) break;
        lasterr = GetLastError();
        if (lasterr != ERROR_SHARING_VIOLATION && lasterr != ERROR_ACCESS_DENIED) break;
        Sleep(200);
    }
    if (h == INVALID_HANDLE_VALUE) {
        seterr(err, errsz, "无法写入卡上 %ls（Win32 错误 %lu：%s）", name, (unsigned long)lasterr,
               lasterr == ERROR_ACCESS_DENIED ? "拒绝访问/卷只读/杀毒占用" :
               lasterr == ERROR_SHARING_VIOLATION ? "文件被其他程序占用" : "磁盘错误");
        return -1;
    }
    size_t done = 0;
    while (done < len) {
        DWORD put = 0, chunk = (DWORD)((len - done) > (1u << 20) ? (1u << 20) : (len - done));
        if (!WriteFile(h, (const uint8_t *)buf + done, chunk, &put, NULL) || put == 0) {
            lasterr = GetLastError(); CloseHandle(h);
            seterr(err, errsz, "写入卡上 %ls 失败（Win32 错误 %lu）", name, (unsigned long)lasterr);
            return -1;
        }
        done += put;
    }
    FlushFileBuffers(h);
    CloseHandle(h);
    return 0;
}

static unsigned long long fnv64(const uint8_t *p, size_t n) {
    unsigned long long h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

#if 0
static int prepare_card_via_fs(int disknum, uint64_t poff, uint64_t psize,
                               char *err, size_t errsz) {
    wchar_t mnt[MAX_PATH * 2], tempmnt[MAX_PATH * 2] = L"";
    int mounted_by_us = 0;
    if (find_partition_mount(disknum, poff, mnt, ARRAYSIZE(mnt),
                             tempmnt, ARRAYSIZE(tempmnt), &mounted_by_us, err, errsz) != 0)
        return -1;
    int rc = -1;
    uint8_t *uinit = NULL, *logo = NULL, *patched = NULL;
    size_t uinitlen = 0, logolen = 0, patchedlen = 0;
    wchar_t p[MAX_PATH * 4];
    if (verify_repair_bootfs(mnt, err, errsz) != 0) goto done;
    if (volume_path_join(p, ARRAYSIZE(p), mnt, L"Image") != 0 ||
        GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) {
        seterr(err, errsz, "卡的 bootfs 中找不到 Image（卷 %ls）", mnt); goto done;
    }
    if (volume_path_join(p, ARRAYSIZE(p), mnt, L"dtb\\rockchip\\rk3568-zte-w600e5g.dtb") != 0 ||
        GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) {
        seterr(err, errsz, "卡的 bootfs 中找不到 rk3568-zte-w600e5g.dtb"); goto done;
    }
    if (volume_read_file(mnt, L"uInitrd", &uinit, &uinitlen, err, errsz) != 0) goto done;
    if (g_custom_logo && g_logo_path[0]) {
        if (load_logo_file(g_logo_path, &logo, &logolen, err, errsz) != 0) goto done;
    }
    InjectFiles inj = { agent_script, agent_script_len, agent_unit, agent_unit_len,
                        mkbootimg_py, mkbootimg_py_len, hook_script, hook_script_len };
    if (patch_initrd(uinit, uinitlen, &inj, NULL, 0, &patched, &patchedlen, err, errsz) != 0) goto done;
    wlogf("准备卡（文件系统写入）：卷 %ls，uInitrd %zu -> UINITRD2 %zu 字节", mnt, uinitlen, patchedlen);
    if (volume_write_file(mnt, L"UINITRD2", patched, patchedlen, err, errsz) != 0) goto done;
    if (logo && logolen > 0) {
        if (volume_write_file(mnt, L"CUSTOM.BMP", logo, logolen, err, errsz) != 0) goto done;
        if (volume_write_file(mnt, L"LOGO.TXT", "custom\n", 7, err, errsz) != 0) goto done;
        wlogf("已写入 CUSTOM.BMP（%zu 字节）+ LOGO.TXT=custom", logolen);
    } else {
        volume_path_join(p, ARRAYSIZE(p), mnt, L"CUSTOM.BMP");
        DeleteFileW(p);
        if (volume_write_file(mnt, L"LOGO.TXT", "default\n", 8, err, errsz) != 0) goto done;
        wlogf("已写入 LOGO.TXT=default（已删除旧 CUSTOM.BMP）");
    }
    /* Re-verify after writing: if the FAT allocator overlaps existing files
     * (broken FAT state from earlier raw writes), Image/dtb/uInitrd may have
     * been clobbered by the UINITRD2/CUSTOM write. Repair them now and log. */
    if (verify_repair_bootfs(mnt, err, errsz) != 0) goto done;
    rc = 0;
done:
    free(uinit); free(logo); free(patched);
    if (mounted_by_us) {
        DeleteVolumeMountPointW(tempmnt);
        RemoveDirectoryW(tempmnt);
    }
    return rc;
}

static int parse_gpt_bootfs_ro(int disknum, uint64_t *poff, uint64_t *psize,
                               char *err, size_t errsz) {
    wchar_t path[64];
    swprintf(path, 64, L"\\\\.\\PhysicalDrive%d", disknum);
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        seterr(err, errsz, "无法以只读方式打开 PhysicalDrive%d（Win32 错误 %lu）",
               disknum, (unsigned long)GetLastError());
        return -1;
    }
    DiskCtx dc; dc.h = h;
    int rc = parse_gpt_bootfs(&dc, poff, psize, err, errsz);
    CloseHandle(h);
    return rc;
}

#endif

static int op_prepare(int write_image) {
    DiskInfo di;
    if (get_selected_disk(&di) != 0) { finish_fail("请先选择目标 U 盘/TF 卡"); return -1; }
    if (!g_image[0]) { finish_fail("请先选择固件镜像文件"); return -1; }
    char err[512] = "";
    RawPayload pl;
    if (build_raw_payload(&pl, err, sizeof(err)) != 0) { finish_fail(err); return -1; }
    if (raw_area_check(di.size, err, sizeof(err)) != 0) {
        free(pl.uinit); free(pl.logo); finish_fail(err); return -1;
    }
    DiskLock dl;
    if (lock_disk(di.number, &dl, err, sizeof(err)) != 0) {
        free(pl.uinit); free(pl.logo); finish_fail(err); return -1;
    }
    DiskCtx dc; dc.h = dl.disk;
    int rc = 0;
    DWORD cb = 0;
    if (write_image) {
        if (DeviceIoControl(dl.disk, IOCTL_DISK_DELETE_DRIVE_LAYOUT, NULL, 0, NULL, 0, &cb, NULL)) {
            wlogf("已清除目标盘旧分区表（防止 Windows 写入期间挂载旧卷）");
            DeviceIoControl(dl.disk, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &cb, NULL);
            Sleep(500);
        } else {
            wlogf("清除旧分区表失败（Win32 错误 %lu），继续依赖已锁定/卸载的卷写入", (unsigned long)GetLastError());
        }
        wlogf("开始写入镜像 %s -> PhysicalDrive%d", g_image, di.number);
        uint64_t poff = 0, psize = 0;
        if (write_image_body(&dc, g_image, di.size, &poff, &psize, err, sizeof(err)) != 0) rc = -1;
        if (rc == 0) {
            set_status("正在写入 GPT/引导头（1 MiB）...");
            set_progress(900);
            rc = write_image_head(&dc, g_image, err, sizeof(err));
        }
        if (rc == 0) {
            FlushFileBuffers(dl.disk);
            DeviceIoControl(dl.disk, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &cb, NULL);
            Sleep(500);
        }
    }
    if (rc == 0) {
        set_status(write_image ? "镜像写完，写入卡末尾原始载荷区（不改 FAT）..." : "正在写入卡末尾原始载荷区（不改 FAT）...");
        set_progress(write_image ? 940 : 300);
        rc = write_raw_payload(&dc, di.size, &pl, err, sizeof(err));
    }
    if (rc == 0) {
        DeviceIoControl(dl.disk, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &cb, NULL);
        Sleep(300);
    }
    unlock_disk(&dl);
    free(pl.uinit); free(pl.logo);
    if (rc != 0) { finish_fail(err); return -1; }
    set_progress(1000);
    finish_ok(write_image ? "写入并准备 U 盘/TF 卡完成" : "准备完成（仅更新卡末尾原始载荷区，未改动 FAT/镜像）",
              "未写笔记本 eMMC。现在把卡插入笔记本，接好 TTL，点“一键引导到 U 盘启动”。\n\n注意：Windows 版不再修改镜像的 FAT 分区；UINITRD2/自定义 Logo 放在卡末尾保留区，由 U-Boot 的 usb read 直接加载。");
    return 0;
}

/* ---------------- Worker / GUI ---------------- */
static DWORD WINAPI worker_thread(LPVOID param) {
    int op = (int)(intptr_t)param;
    char com[64] = "";
    int rc = 0;
    switch (op) {
        case OP_WRITE_PREP: rc = op_prepare(1); break;
        case OP_PREP: rc = op_prepare(0); break;
        case OP_BOOT:
            if (get_selected_com(com, sizeof(com)) != 0) { finish_fail("请先选择 TTL 串口"); rc = -1; break; }
            rc = ttl_boot_usb(com); break;
        case OP_FLASH:
            if (get_selected_com(com, sizeof(com)) != 0) { finish_fail("请先选择 TTL 串口"); rc = -1; break; }
            rc = emmc_flash(com); break;
        case OP_LOGO:
            if (get_selected_com(com, sizeof(com)) != 0) { finish_fail("请先选择 TTL 串口"); rc = -1; break; }
            rc = op_logo_only(com); break;
    }
    (void)rc;
    g_cur_op = 0;
    g_busy = 0;
    PostMessage(g_hwnd, WM_APP_STATE, 0, 0);
    return 0;
}

static void set_busy_ui(int busy) {
    EnableWindow(g_btn_write, !busy);
    EnableWindow(g_btn_prep, !busy);
    EnableWindow(g_btn_boot, !busy);
    EnableWindow(g_btn_flash, !busy);
    EnableWindow(g_btn_logo, !busy);
    EnableWindow(g_btn_ch340, !busy);
    EnableWindow(g_btn_stop, busy);
    EnableWindow(g_cb_disk, !busy);
    EnableWindow(g_cb_com, !busy);
    int ids[] = { IDC_BROWSE_IMAGE, IDC_LOGO, IDC_LOGO_RESET, IDC_DISK_REFRESH, IDC_COM_REFRESH };
    for (int i = 0; i < 5; i++) {
        HWND c = GetDlgItem(g_hwnd, ids[i]);
        if (c) EnableWindow(c, !busy);
    }
}

static void start_op(int op) {
    if (InterlockedCompareExchange(&g_busy, 1, 0) != 0) return;
    g_done = 0;
    g_cancel = 0;
    g_cur_op = op;
    set_progress(0);
    set_status("处理中...");
    set_busy_ui(1);
    HANDLE th = CreateThread(NULL, 0, worker_thread, (LPVOID)(intptr_t)op, 0, NULL);
    if (th) CloseHandle(th);
}

static void sync_image_from_edit(void) {
    WCHAR buf[MAX_PATH * 4 + 16] = L"";
    GetWindowTextW(g_edit_image, buf, MAX_PATH * 4);
    char *u = u8_from_w(buf);
    if (!u) return;
    snprintf(g_image, sizeof(g_image), "%s", u);
    free(u);
}

static void pick_image_file(void) {
    WCHAR file[MAX_PATH * 4] = L"";
    if (g_image[0]) { wchar_t *w = w_from_u8(g_image); if (w) { wcsncpy(file, w, MAX_PATH * 4 - 1); free(w); } }
    OPENFILENAMEW ofn; memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = L"固件镜像 (*.img;*.raw)\0*.img;*.raw\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH * 4;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    ofn.lpstrTitle = L"选择固件镜像 (.img)";
    if (GetOpenFileNameW(&ofn)) {
        char *u = u8_from_w(file);
        if (u) {
            snprintf(g_image, sizeof(g_image), "%s", u);
            wchar_t *ww = w_from_u8(g_image);
            SetWindowTextW(g_edit_image, ww ? ww : L"");
            free(ww); free(u);
        }
    }
}
static void pick_logo_file(void) {
    WCHAR file[MAX_PATH * 4] = L"";
    OPENFILENAMEW ofn; memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = L"开机 Logo (*.bmp)\0*.bmp\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH * 4;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    ofn.lpstrTitle = L"选择开机 Logo（1920×1080 24 位 BMP）";
    if (GetOpenFileNameW(&ofn)) {
        char *u = u8_from_w(file);
        if (!u) return;
        uint8_t *b = NULL; size_t len = 0; char err[256] = "";
        if (load_logo_file(u, &b, &len, err, sizeof(err)) != 0) {
            wchar_t *msg = w_from_u8(err);
            MessageBoxW(g_hwnd, msg ? msg : L"无效的 BMP", L"开机 Logo 无效", MB_ICONERROR);
            free(msg); free(u); return;
        }
        free(b);
        snprintf(g_logo_path, sizeof(g_logo_path), "%s", u);
        g_custom_logo = 1;
        SetWindowTextW(g_static_logo, L"开机 Logo：自定义（1920×1080 BMP）");
        wlogf("已选择自定义开机 Logo：%s", u);
        free(u);
    }
}

static void layout_controls(int w, int h) {
    int pad = 16;
    int y = 14;
    int lw = 110, bw = 110;
    MoveWindow(g_static_img, pad, y + 4, lw, 24, TRUE);
    MoveWindow(g_edit_image, pad + lw, y, w - pad * 2 - lw - bw - 10, 26, TRUE);
    MoveWindow(GetDlgItem(g_hwnd, IDC_BROWSE_IMAGE), w - pad - bw, y, bw, 28, TRUE);
    y += 38;
    MoveWindow(g_static_logo, pad, y + 4, w - pad * 2 - 240, 24, TRUE);
    MoveWindow(GetDlgItem(g_hwnd, IDC_LOGO), w - pad - 230, y, 112, 28, TRUE);
    MoveWindow(GetDlgItem(g_hwnd, IDC_LOGO_RESET), w - pad - 112, y, 112, 28, TRUE);
    y += 42;
    MoveWindow(GetDlgItem(g_hwnd, 120), pad, y + 4, lw, 24, TRUE);
    MoveWindow(g_cb_disk, pad + lw, y, w - pad * 2 - lw - 100, 28, TRUE);
    MoveWindow(GetDlgItem(g_hwnd, IDC_DISK_REFRESH), w - pad - 90, y, 90, 28, TRUE);
    y += 38;
    MoveWindow(GetDlgItem(g_hwnd, 121), pad, y + 4, lw, 24, TRUE);
    MoveWindow(g_cb_com, pad + lw, y, w - pad * 2 - lw - 100, 28, TRUE);
    MoveWindow(GetDlgItem(g_hwnd, IDC_COM_REFRESH), w - pad - 90, y, 90, 28, TRUE);
    y += 38;
    MoveWindow(g_btn_ch340, pad, y, 260, 32, TRUE);
    y += 42;
    int bw1 = (w - pad * 2 - 20) / 3;
    MoveWindow(g_btn_write, pad, y, bw1, 36, TRUE);
    MoveWindow(g_btn_prep, pad + bw1 + 10, y, bw1, 36, TRUE);
    MoveWindow(g_btn_boot, pad + (bw1 + 10) * 2, y, bw1, 36, TRUE);
    y += 46;
    MoveWindow(g_btn_flash, pad, y, bw1, 36, TRUE);
    MoveWindow(g_btn_logo, pad + bw1 + 10, y, bw1, 36, TRUE);
    MoveWindow(g_btn_stop, pad + (bw1 + 10) * 2, y, bw1, 36, TRUE);
    y += 48;
    MoveWindow(g_prog, pad, y, w - pad * 2, 20, TRUE);
    y += 26;
    MoveWindow(g_static_status, pad, y, w - pad * 2, 26, TRUE);
    y += 32;
    MoveWindow(g_edit_log, pad, y, w - pad * 2, h - y - pad, TRUE);
}

static HWND mkbutton(const wchar_t *txt, int id) {
    return CreateWindowW(L"BUTTON", txt, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                         0, 0, 10, 10, g_hwnd, (HMENU)(intptr_t)id, GetModuleHandleW(NULL), NULL);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_hwnd = hwnd;
        HINSTANCE hi = GetModuleHandleW(NULL);
        g_static_img = CreateWindowW(L"STATIC", L"固件镜像:", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd, (HMENU)(intptr_t)IDC_IMGLABEL, hi, NULL);
        g_edit_image = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 0, 0, 10, 10, hwnd, (HMENU)(intptr_t)IDC_IMAGE, hi, NULL);
        mkbutton(L"选择镜像...", IDC_BROWSE_IMAGE);
        g_static_logo = CreateWindowW(L"STATIC", L"开机 Logo：默认天翼云", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd, (HMENU)(intptr_t)IDC_LOGOLABEL, hi, NULL);
        mkbutton(L"选择Logo", IDC_LOGO);
        mkbutton(L"恢复默认", IDC_LOGO_RESET);
        CreateWindowW(L"STATIC", L"目标 U 盘/TF 卡:", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd, (HMENU)120, hi, NULL);
        g_cb_disk = CreateWindowW(L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, 100, 200, hwnd, (HMENU)(intptr_t)IDC_DISK, hi, NULL);
        mkbutton(L"刷新", IDC_DISK_REFRESH);
        CreateWindowW(L"STATIC", L"TTL 串口:", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd, (HMENU)121, hi, NULL);
        g_cb_com = CreateWindowW(L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, 100, 200, hwnd, (HMENU)(intptr_t)IDC_COM, hi, NULL);
        mkbutton(L"刷新", IDC_COM_REFRESH);
        g_btn_ch340 = mkbutton(L"安装 CH340/CH341 驱动", IDC_BTN_CH340);
        g_btn_write = mkbutton(L"写入并准备 U盘/TF卡", IDC_BTN_WRITE_PREP);
        g_btn_prep = mkbutton(L"仅准备已刷好的卡", IDC_BTN_PREP);
        g_btn_boot = mkbutton(L"一键引导到 U盘启动", IDC_BTN_BOOT);
        g_btn_flash = mkbutton(L"写入笔记本 eMMC", IDC_BTN_FLASH);
        g_btn_logo = mkbutton(L"仅更新 Logo", IDC_BTN_LOGO);
        g_btn_stop = mkbutton(L"停止/取消等待", IDC_BTN_STOP);
        EnableWindow(g_btn_stop, FALSE);
        g_prog = CreateWindowW(PROGRESS_CLASSW, L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd, (HMENU)(intptr_t)IDC_PROGRESS, hi, NULL);
        SendMessageW(g_prog, PBM_SETRANGE32, 0, 1000);
        g_static_status = CreateWindowW(L"STATIC", L"就绪", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd, (HMENU)(intptr_t)IDC_STATUS, hi, NULL);
        g_edit_log = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
            0, 0, 10, 10, hwnd, (HMENU)(intptr_t)IDC_LOG, hi, NULL);
        g_font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
        g_logfont = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
        HWND kids[] = { g_static_img, g_edit_image, g_static_logo, g_cb_disk, g_cb_com, g_btn_write, g_btn_prep, g_btn_boot, g_btn_flash, g_btn_logo, g_btn_stop, g_btn_ch340, g_static_status };
        for (int i = 0; i < (int)(sizeof(kids)/sizeof(kids[0])); i++)
            SendMessageW(kids[i], WM_SETFONT, (WPARAM)g_font, TRUE);
        for (int id = IDC_BROWSE_IMAGE; id <= IDC_LOGO_RESET; id++) { HWND c = GetDlgItem(hwnd, id); if (c) SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE); }
        for (int id = IDC_DISK_REFRESH; id <= IDC_COM_REFRESH; id++) { HWND c = GetDlgItem(hwnd, id); if (c) SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE); }
        HWND st1 = GetDlgItem(hwnd, 120), st2 = GetDlgItem(hwnd, 121);
        if (st1) SendMessageW(st1, WM_SETFONT, (WPARAM)g_font, TRUE);
        if (st2) SendMessageW(st2, WM_SETFONT, (WPARAM)g_font, TRUE);
        SendMessageW(g_edit_log, WM_SETFONT, (WPARAM)g_logfont, TRUE);
        SetTimer(hwnd, 1, 200, NULL);
        scan_disks();
        scan_coms();
        RECT rc; GetClientRect(hwnd, &rc);
        layout_controls(rc.right, rc.bottom);
        return 0;
    }
    case WM_SIZE:
        layout_controls(LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_TIMER: {
        EnterCriticalSection(&g_cs);
        if (g_loglen > g_logshown) {
            size_t addlen = g_loglen - g_logshown;
            char *tmp = (char *)malloc(addlen + 1);
            if (tmp) {
                memcpy(tmp, g_logbuf + g_logshown, addlen);
                tmp[addlen] = 0;
                g_logshown = g_loglen;
                LeaveCriticalSection(&g_cs);
                wchar_t *w = w_from_u8(tmp);
                free(tmp);
                if (w) {
                    /* Win32 multiline EDIT needs CRLF; our log buffer only has LF. */
                    size_t wl = wcslen(w), j = 0;
                    wchar_t *w2 = (wchar_t *)malloc((wl * 2 + 2) * sizeof(wchar_t));
                    if (w2) {
                        for (size_t k = 0; k < wl; k++) {
                            if (w[k] == L'\n' && (j == 0 || w2[j - 1] != L'\r')) w2[j++] = L'\r';
                            w2[j++] = w[k];
                        }
                        w2[j] = 0;
                        int len = GetWindowTextLengthW(g_edit_log);
                        SendMessageW(g_edit_log, EM_SETSEL, len, len);
                        SendMessageW(g_edit_log, EM_REPLACESEL, FALSE, (LPARAM)w2);
                        SendMessageW(g_edit_log, EM_SCROLLCARET, 0, 0);
                        free(w2);
                    }
                    free(w);
                }
            } else LeaveCriticalSection(&g_cs);
        } else LeaveCriticalSection(&g_cs);
        char st[1024];
        EnterCriticalSection(&g_cs);
        snprintf(st, sizeof(st), "%s", g_status);
        LeaveCriticalSection(&g_cs);
        wchar_t *ws = w_from_u8(st);
        if (ws) { SetWindowTextW(g_static_status, ws); free(ws); }
        SendMessageW(g_prog, PBM_SETPOS, (WPARAM)g_progress, 0);
        return 0;
    }
    case WM_APP_STATE:
        return 0;
    case WM_APP_DONE:
        while (InterlockedExchange(&g_done, 0)) {
            set_busy_ui(0);
            char title[256], body[2048];
            EnterCriticalSection(&g_cs);
            snprintf(title, sizeof(title), "%s", g_done_title);
            snprintf(body, sizeof(body), "%s", g_done_body);
            LeaveCriticalSection(&g_cs);
            wchar_t *wt = w_from_u8(title), *wb = w_from_u8(body);
            UINT flags = MB_OK | (g_done_kind == 1 ? MB_ICONINFORMATION : (g_done_kind == 2 ? MB_ICONERROR : MB_ICONWARNING));
            MessageBoxW(hwnd, wb ? wb : L"", wt ? wt : L"", flags);
            free(wt); free(wb);
            break;
        }
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (g_busy && id != 0) {
            if (id >= IDC_BTN_WRITE_PREP && id <= IDC_BTN_LOGO) return 0;
        }
        switch (id) {
        case IDC_BROWSE_IMAGE: pick_image_file(); break;
        case IDC_LOGO: pick_logo_file(); break;
        case IDC_LOGO_RESET:
            g_custom_logo = 0; g_logo_path[0] = 0;
            SetWindowTextW(g_static_logo, L"开机 Logo：默认天翼云");
            wlogf("已恢复默认开机 Logo（天翼云）");
            break;
        case IDC_DISK_REFRESH: scan_disks(); break;
        case IDC_COM_REFRESH: scan_coms(); break;
        case IDC_BTN_CH340: install_ch340_driver(); break;
        case IDC_BTN_STOP:
            if (g_busy) {
                g_cancel = 1;
                wlogf("用户点击停止/取消");
                set_status("正在取消，请稍候...");
            }
            break;
        case IDC_BTN_WRITE_PREP: {
            sync_image_from_edit();
            if (!g_image[0]) { MessageBoxW(hwnd, L"请先选择固件镜像文件", L"提示", MB_ICONWARNING); break; }
            DiskInfo di;
            if (get_selected_disk(&di) != 0) { MessageBoxW(hwnd, L"请先选择目标 U 盘/TF 卡", L"提示", MB_ICONWARNING); break; }
            wchar_t msg[512];
            swprintf(msg, 512, L"确定要写入并准备 PhysicalDrive%d 吗？\n\n此操作会擦除该 U 盘/TF 卡上的全部数据！", di.number);
            if (MessageBoxW(hwnd, msg, L"确认写入", MB_YESNO | MB_ICONWARNING) == IDYES) start_op(OP_WRITE_PREP);
            break;
        }
        case IDC_BTN_PREP: {
            sync_image_from_edit();
            DiskInfo di;
            if (get_selected_disk(&di) != 0) { MessageBoxW(hwnd, L"请先选择目标 U 盘/TF 卡", L"提示", MB_ICONWARNING); break; }
            start_op(OP_PREP);
            break;
        }
        case IDC_BTN_BOOT: start_op(OP_BOOT); break;
        case IDC_BTN_FLASH: {
            if (MessageBoxW(hwnd, L"确认把 U 盘系统写入笔记本 eMMC 吗？\n\n会先备份 boot_a 并自动合并 p19+p20 到 p20，随后复制 rootfs、写入 boot_a 并重启。请勿断电。",
                            L"确认写入 eMMC", MB_YESNO | MB_ICONWARNING) == IDYES) start_op(OP_FLASH);
            break;
        }
        case IDC_BTN_LOGO: {
            if (MessageBoxW(hwnd, L"仅更新笔记本 eMMC 的开机 Logo 分区 p17（不复制 rootfs、不改 boot_a）？", L"确认仅更新 Logo", MB_YESNO | MB_ICONWARNING) == IDYES)
                start_op(OP_LOGO);
            break;
        }
        }
        return 0;
    }
    case WM_CLOSE:
        if (g_busy) {
            int op = (int)g_cur_op;
            if (op == OP_WRITE_PREP || op == OP_PREP) {
                MessageBoxW(hwnd, L"正在写 U 盘/TF 卡，此时关闭会留下不完整的卡；请等写完后再关闭。", L"正在写卡", MB_ICONWARNING);
                return 0;
            }
            if (op == OP_FLASH || op == OP_LOGO) {
                if (MessageBoxW(hwnd, L"当前正在等待串口/设备操作。\n退出会立即关闭本程序；若设备端已经开始写 eMMC，设备端会继续执行，不会随本窗口停止。\n\n确定退出？",
                                L"确认退出", MB_YESNO | MB_ICONWARNING) != IDYES)
                    return 0;
            }
            g_cancel = 1;
            DestroyWindow(hwnd);
            return 0;
        }
        DestroyWindow(hwnd); return 0;
    case WM_DESTROY:
        KillTimer(hwnd, 1);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE hp, LPWSTR cmd, int show) {
    (void)hp; (void)cmd;
    /* The manifest requests elevation; if the host ignored it (some launchers
     * strip manifests), relaunch ourselves elevated instead of refusing later. */
    if (!is_elevated() && !wcsstr(GetCommandLineW(), L"--elevated-retry")) {
        if (relaunch_elevated()) return 0;
    }
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);
    InitializeCriticalSection(&g_cs);
    WCHAR tmpw[MAX_PATH * 2] = L"", logw[MAX_PATH * 3] = L"";
    GetTempPathW(MAX_PATH * 2, tmpw);
    swprintf(logw, MAX_PATH * 3, L"%szte-w600e5g-flasher-win.log", tmpw);
    char *logu8 = u8_from_w(logw);
    if (logu8) { snprintf(g_logpath, sizeof(g_logpath), "%s", logu8); free(logu8); }
    g_logfile = _wfopen(logw, L"w");
    if (g_logfile) fputs("\xEF\xBB\xBF", g_logfile);
    wlogf("ZTE W600E5G Windows 刷机工具启动（%s）", is_elevated() ? "已提升管理员" : "未提升权限");
    wlogf("日志文件: %s", g_logpath);
    if (!is_elevated()) wlogf("提示：当前进程未提升权限，写 U 盘/TF 卡会失败；请重新运行并同意 UAC");

    WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wndproc;
    wc.hInstance = hi;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"ZteW600E5GFlasherWin";
    wc.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"ZTE W600E5G 一键刷机工具（Windows 静态版）",
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_VISIBLE,
                                CW_USEDEFAULT, CW_USEDEFAULT, 1000, 760, NULL, NULL, hi, NULL);
    if (!hwnd) return 1;
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (g_logfile) fclose(g_logfile);
    return 0;
}
