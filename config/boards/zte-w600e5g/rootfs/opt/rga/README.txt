Rockchip RGA (2D raster graphics accelerator) userspace for ZTE W600E5G (RK3568)
- librga.so 1.10.6_[3] (prebuilt Linux gcc-aarch64 from https://github.com/airockchip/librga)
- include/ im2d headers, test_rga.cpp, prebuilt test_rga
- Requires /dev/rga readable by user (udev rule 50-rockchip-accel.rules -> group video 0660)
Run: /opt/rga/test_rga
Measured on board: RGBA 1920x1080 -> 1280x720 resize 5.62 ms (178 FPS),
NV12 1920x1080 -> RGBA 1280x720 color convert+scale 5.12 ms (195 FPS).
