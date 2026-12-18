RKNN runtime for ZTE W600E5G (RK3568 NPU)
- librknnrt.so 2.5.0 aarch64 (from rknn-toolkit2 v2.5.0 rknpu2 runtime)
- rknn_api.h, test_npu.c (C benchmark/API test), test_npu (prebuilt aarch64)
- bench_rk3568.rknn: 224x224 5-conv fp16 CNN (450M MACs, ~9.5 ms / 105 FPS)
- tiny_rk3568.rknn: tiny 8x8 conv+relu model
Run: /opt/rknn/test_npu /opt/rknn/bench_rk3568.rknn 100
