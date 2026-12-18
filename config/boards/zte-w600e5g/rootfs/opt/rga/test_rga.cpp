#include <cstddef>
#include "im2d.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cstdint>

static double now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int main() {
    int sw = 1920, sh = 1080, dw = 1280, dh = 720;
    int fmt = RK_FORMAT_RGBA_8888;
    size_t ssz = (size_t)sw * sh * 4, dsz = (size_t)dw * dh * 4;
    unsigned char *src = (unsigned char *)malloc(ssz);
    unsigned char *dst = (unsigned char *)calloc(1, dsz);
    if (!src || !dst) { printf("malloc fail\n"); return 1; }
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            unsigned char *p = src + ((size_t)y * sw + x) * 4;
            p[0] = (x * 255) / sw; p[1] = (y * 255) / sh; p[2] = (x ^ y) & 0xff; p[3] = 0xff;
        }

    rga_buffer_handle_t shnd = importbuffer_virtualaddr(src, sw, sh, fmt);
    rga_buffer_handle_t dhnd = importbuffer_virtualaddr(dst, dw, dh, fmt);
    if (!shnd || !dhnd) { printf("importbuffer failed shnd=%d dhnd=%d (%s)\n", (int)shnd, (int)dhnd, imStrError()); return 1; }
    rga_buffer_t simg = wrapbuffer_handle(shnd, sw, sh, fmt);
    rga_buffer_t dimg = wrapbuffer_handle(dhnd, dw, dh, fmt);
    IM_STATUS st = imcheck(simg, dimg, {}, {});
    if (st != IM_STATUS_NOERROR) { printf("imcheck failed: %s\n", imStrError(st)); return 1; }

    st = imresize(simg, dimg);
    if (st != IM_STATUS_SUCCESS) { printf("imresize failed: %s\n", imStrError(st)); return 1; }
    printf("resize ok, dst[0..3]=%02x %02x %02x %02x, dst_center=%02x %02x %02x %02x\n",
           dst[0], dst[1], dst[2], dst[3],
           dst[((dh/2)*dw + dw/2)*4+0], dst[((dh/2)*dw + dw/2)*4+1],
           dst[((dh/2)*dw + dw/2)*4+2], dst[((dh/2)*dw + dw/2)*4+3]);

    int n = 300;
    double t0 = now_ms();
    for (int i = 0; i < n; i++) {
        st = imresize(simg, dimg);
        if (st != IM_STATUS_SUCCESS) { printf("resize loop failed %s\n", imStrError(st)); break; }
    }
    double dt = now_ms() - t0;
    printf("RGA resize RGBA %dx%d -> %dx%d: %d iters %.2f ms, avg %.3f ms, %.1f FPS\n",
           sw, sh, dw, dh, n, dt, dt / n, 1000.0 * n / dt);

    releasebuffer_handle(shnd);
    releasebuffer_handle(dhnd);
    free(src); free(dst);

    // NV12 1920x1080 -> RGBA 1280x720 (color conversion + scale)
    size_t nvsz = (size_t)sw * sh * 3 / 2;
    unsigned char *nv = (unsigned char *)malloc(nvsz);
    unsigned char *rgb = (unsigned char *)calloc(1, dsz);
    memset(nv, 0x80, nvsz);
    memset(nv, 0x40, (size_t)sw * sh);
    shnd = importbuffer_virtualaddr(nv, sw, sh, RK_FORMAT_YCbCr_420_SP);
    dhnd = importbuffer_virtualaddr(rgb, dw, dh, fmt);
    if (!shnd || !dhnd) { printf("nv12 importbuffer failed: %s\n", imStrError()); return 1; }
    simg = wrapbuffer_handle(shnd, sw, sh, RK_FORMAT_YCbCr_420_SP);
    dimg = wrapbuffer_handle(dhnd, dw, dh, fmt);
    st = imcvtcolor(simg, dimg, RK_FORMAT_YCbCr_420_SP, fmt);
    if (st != IM_STATUS_SUCCESS) { printf("imcvtcolor failed: %s\n", imStrError(st)); return 1; }
    int m = 300;
    t0 = now_ms();
    for (int i = 0; i < m; i++) {
        st = imcvtcolor(simg, dimg, RK_FORMAT_YCbCr_420_SP, fmt);
        if (st != IM_STATUS_SUCCESS) { printf("imcvtcolor loop failed: %s\n", imStrError(st)); break; }
    }
    dt = now_ms() - t0;
    printf("RGA cvtcolor NV12 %dx%d -> RGBA %dx%d: %d iters %.2f ms, avg %.3f ms, %.1f FPS\n",
           sw, sh, dw, dh, m, dt, dt / m, 1000.0 * m / dt);
    printf("cvt dst[0..3]=%02x %02x %02x %02x\n", rgb[0], rgb[1], rgb[2], rgb[3]);
    releasebuffer_handle(shnd);
    releasebuffer_handle(dhnd);
    free(nv); free(rgb);
    return 0;
}
