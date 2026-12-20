// ZTE W600E5G: use rkmpp hardware decoding in Firefox.
// Firefox's custom planar get_buffer2 path is not compatible with the
// rockchip-multimedia FFmpeg 4.4 rkmpp decoder; let FFmpeg allocate its own
// NV12/YUV420P copy-back frames instead.
pref("media.ffmpeg.customized-buffer-allocation", false);

// 2GB RAM memory tuning and first-run/telemetry quieting (these do not
// disable GPU acceleration or VPU hardware decode).
pref("browser.cache.memory.capacity", 32768);
pref("browser.tabs.unloadOnLowMemory", true);
pref("dom.ipc.processCount", 1);
pref("browser.aboutwelcome.enabled", false);
pref("browser.shell.checkDefaultBrowser", false);
pref("browser.startup.homepage_override.mstone", "ignore");
pref("datareporting.policy.dataSubmissionEnabled", false);
pref("toolkit.telemetry.enabled", false);
pref("toolkit.telemetry.reportingpolicy.firstRun", false);
pref("browser.discovery.enabled", false);
