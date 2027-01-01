#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "rknn_api.h"

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "tiny_rk3568.rknn";
    int iters = argc > 2 ? atoi(argv[2]) : 200;
    FILE *f = fopen(path, "rb");
    if (!f) { perror("fopen"); return 1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *model = malloc(sz);
    if (fread(model, 1, sz, f) != (size_t)sz) { perror("fread"); return 1; }
    fclose(f);

    rknn_context ctx = 0;
    int ret = rknn_init(&ctx, model, sz, 0, NULL);
    if (ret < 0) { printf("rknn_init failed: %d\n", ret); return 1; }
    free(model);

    rknn_sdk_version sv;
    memset(&sv, 0, sizeof(sv));
    if (rknn_query(ctx, RKNN_QUERY_SDK_VERSION, &sv, sizeof(sv)) == 0)
        printf("SDK api=%s driver=%s\n", sv.api_version, sv.drv_version);

    rknn_input_output_num io;
    memset(&io, 0, sizeof(io));
    ret = rknn_query(ctx, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io));
    if (ret < 0) { printf("in_out_num failed %d\n", ret); return 1; }
    printf("n_input=%u n_output=%u\n", io.n_input, io.n_output);

    rknn_tensor_attr in_attr, out_attr;
    memset(&in_attr, 0, sizeof(in_attr));
    in_attr.index = 0;
    if (rknn_query(ctx, RKNN_QUERY_INPUT_ATTR, &in_attr, sizeof(in_attr)) < 0) {
        printf("input attr failed\n"); return 1;
    }
    memset(&out_attr, 0, sizeof(out_attr));
    out_attr.index = 0;
    if (rknn_query(ctx, RKNN_QUERY_OUTPUT_ATTR, &out_attr, sizeof(out_attr)) < 0) {
        printf("output attr failed\n"); return 1;
    }
    printf("input: dims=%u [", in_attr.n_dims);
    for (uint32_t i = 0; i < in_attr.n_dims; i++) printf("%s%u", i ? "," : "", in_attr.dims[i]);
    printf("] fmt=%d type=%d size=%u\n", in_attr.fmt, in_attr.type, in_attr.size);
    printf("output: dims=%u [", out_attr.n_dims);
    for (uint32_t i = 0; i < out_attr.n_dims; i++) printf("%s%u", i ? "," : "", out_attr.dims[i]);
    printf("] fmt=%d type=%d size=%u\n", out_attr.fmt, out_attr.type, out_attr.size);

    uint32_t in_bytes = in_attr.n_elems * sizeof(float);
    float *inbuf = calloc(1, in_bytes);
    for (uint32_t i = 0; i < in_attr.n_elems; i++) inbuf[i] = (float)((i % 17) - 8) / 8.0f;

    rknn_input in;
    memset(&in, 0, sizeof(in));
    in.index = 0;
    in.buf = inbuf;
    in.size = in_bytes;
    in.pass_through = 0;
    in.type = RKNN_TENSOR_FLOAT32;
    in.fmt = RKNN_TENSOR_NCHW;

    ret = rknn_inputs_set(ctx, 1, &in);
    if (ret < 0) { printf("inputs_set failed %d\n", ret); return 1; }
    ret = rknn_run(ctx, NULL);
    if (ret < 0) { printf("run failed %d\n", ret); return 1; }
    rknn_output out;
    memset(&out, 0, sizeof(out));
    out.want_float = 1;
    out.index = 0;
    ret = rknn_outputs_get(ctx, 1, &out, NULL);
    if (ret < 0) { printf("outputs_get failed %d\n", ret); return 1; }
    float *of = (float *)out.buf;
    printf("first outputs: %.6f %.6f %.6f %.6f (out bytes=%u)\n",
           of[0], of[1], of[2], of[3], out.size);
    rknn_outputs_release(ctx, 1, &out);

    for (int i = 0; i < 20; i++) {
        rknn_inputs_set(ctx, 1, &in);
        rknn_run(ctx, NULL);
        memset(&out, 0, sizeof(out));
        out.want_float = 1;
        rknn_outputs_get(ctx, 1, &out, NULL);
        rknn_outputs_release(ctx, 1, &out);
    }
    double t0 = now_ms();
    for (int i = 0; i < iters; i++) {
        rknn_inputs_set(ctx, 1, &in);
        rknn_run(ctx, NULL);
        memset(&out, 0, sizeof(out));
        out.want_float = 1;
        rknn_outputs_get(ctx, 1, &out, NULL);
        rknn_outputs_release(ctx, 1, &out);
    }
    double dt = now_ms() - t0;
    printf("bench %d iters: total=%.2f ms, avg=%.3f ms, %.2f FPS\n",
           iters, dt, dt / iters, 1000.0 * iters / dt);

    rknn_destroy(ctx);
    free(inbuf);
    return 0;
}
