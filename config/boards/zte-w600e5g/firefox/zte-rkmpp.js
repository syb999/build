// ZTE W600E5G: use rkmpp hardware decoding in Firefox.
// Firefox's custom planar get_buffer2 path is not compatible with the
// rockchip-multimedia FFmpeg 4.4 rkmpp decoder; let FFmpeg allocate its own
// NV12/YUV420P copy-back frames instead.
pref("media.ffmpeg.customized-buffer-allocation", false);
