Rockchip MPP (Media Process Platform) userspace for ZTE W600E5G (RK3568)
- Built from https://github.com/rockchip-linux/mpp (native aarch64, Release, BUILD_TEST=ON)
- librockchip_mpp.so.0 (+ .so/.so.1 symlinks), mpi_dec_test, mpi_enc_test, mpp_info_test
- /opt/mpp/samples: test_h264.h264 (720p30 90f), test_h264_1080p.h264 (1080p30 90f), test_hevc.h265 (720p30 90f)
- Requires udev rule /etc/udev/rules.d/50-rockchip-accel.rules (mpp_service + dma_heap -> group video 0660)
Example (decode H.264 1080p, no YUV dump):
  /opt/mpp/mpi_dec_test -i /opt/mpp/samples/test_h264_1080p.h264 -w 1920 -h 1080 -t 7 -n 90 -v qf
  t=7 H.264, t=16777220 HEVC. Add "-o out.yuv" to write decoded frames (disk I/O becomes bottleneck).
Measured on board: 720p H.264 ~503 FPS, 1080p H.264 ~226 FPS decode-only; HEVC 720p ~39 FPS with YUV file dump (disk-bound).
