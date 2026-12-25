// SPDX-License-Identifier: GPL-2.0
/*
 * ZTE W600E5G HDMI audio auto-switch
 *
 * The laptop uses DT force-output for HDMI (HPD is not asserted on the HDMI
 * PHY, DDC/EDID are unavailable), so DRM always reports the HDMI connector as
 * connected.  Detect an actually plugged-in TV from:
 *   1. the raw PHY HPD bit exposed by the patched dw-hdmi driver as
 *      /sys/devices/platform/ <platform>.hdmi/hpd_raw (works if HPD is wired), or
 *   2. an HDMI-CEC poll from the unregistered logical address to TV (0),
 *      which the CEC spec allows even when the physical address/HPD is invalid.
 *
 * On a 0->1 / 1->0 transition switch PulseAudio's default sink (and move
 * existing streams) between ZTE-HDMI-TV and ZTE-SPEAKER.  It never switches on
 * its own when it cannot see any TV state, so the manual toggle still works.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/cec.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOGFILE "/tmp/zte-hdmi-audio-autoswitch.log"
#define CEC_DEV "/dev/cec0"
#define SINK_INT "rk809-sound"
#define SINK_HDMI "hdmi-sound"

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void logmsg(const char *fmt, ...)
{
	FILE *f = fopen(LOGFILE, "a");
	time_t t = time(NULL);
	struct tm tm;
	char ts[32];

	if (!f)
		return;
	localtime_r(&t, &tm);
	strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);
	fprintf(f, "%s ", ts);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fclose(f);
}

static int run_cmd(const char *cmd, char *out, size_t outsz)
{
	FILE *p;
	int rc;

	if (out && outsz)
		out[0] = '\0';
	p = popen(cmd, "r");
	if (!p)
		return -1;
	if (out && outsz) {
		size_t used = 0;
		while (fgets(out + used, (int)(outsz - used), p)) {
			used = strlen(out);
			if (used + 1 >= outsz)
				break;
		}
	}
	rc = pclose(p);
	if (rc == -1)
		return -1;
	if (WIFEXITED(rc))
		return WEXITSTATUS(rc);
	return -1;
}

static int get_default_sink(char *name, size_t namesz)
{
	char buf[512];

	if (run_cmd("pactl get-default-sink 2>/dev/null", buf, sizeof(buf)) != 0)
		return -1;
	buf[strcspn(buf, "\r\n")] = '\0';
	if (!buf[0])
		return -1;
	snprintf(name, namesz, "%s", buf);
	return 0;
}

static int find_sink(const char *match, char *name, size_t namesz)
{
	char buf[8192];
	char *line, *save = NULL;

	if (run_cmd("pactl list short sinks 2>/dev/null", buf, sizeof(buf)) != 0)
		return -1;
	for (line = strtok_r(buf, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		char *tab = strchr(line, '\t');
		char *end;

		if (!tab)
			continue;
		*tab = '\0';
		end = strchr(tab + 1, '\t');
		if (end)
			*end = '\0';
		if (strstr(tab + 1, match)) {
			snprintf(name, namesz, "%s", tab + 1);
			return 0;
		}
	}
	return -1;
}

static void move_streams(const char *sink)
{
	char buf[8192];
	char *line, *save = NULL;

	if (run_cmd("pactl list short sink-inputs 2>/dev/null", buf, sizeof(buf)) != 0)
		return;
	for (line = strtok_r(buf, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		char cmd[512];
		char *tab = strchr(line, '\t');

		if (!tab)
			continue;
		*tab = '\0';
		snprintf(cmd, sizeof(cmd), "pactl move-sink-input '%s' '%s' >/dev/null 2>&1",
			 line, sink);
		run_cmd(cmd, NULL, 0);
	}
}

static int apply_audio(int want_hdmi)
{
	char sink[256];
	const char *match = want_hdmi ? SINK_HDMI : SINK_INT;

	if (find_sink(match, sink, sizeof(sink)) != 0)
		return -1;

	if (want_hdmi) {
		char cmd[512];
		snprintf(cmd, sizeof(cmd),
			 "pactl set-sink-port '%s' hdmi-output-0 >/dev/null 2>&1 || true",
			 sink);
		run_cmd(cmd, NULL, 0);
	} else {
		char cmd[512];
		snprintf(cmd, sizeof(cmd),
			 "pactl set-sink-port '%s' analog-output-speaker >/dev/null 2>&1 || true",
			 sink);
		run_cmd(cmd, NULL, 0);
	}

	char cmd[512];
	snprintf(cmd, sizeof(cmd), "pactl set-default-sink '%s' >/dev/null 2>&1", sink);
	if (run_cmd(cmd, NULL, 0) != 0)
		return -1;
	move_streams(sink);
	logmsg("audio -> %s (%s)", want_hdmi ? "HDMI" : "internal", sink);
	return 0;
}

static int read_hpd_raw(void)
{
	glob_t g;
	int val = -1;
	const char *env = getenv("ZTE_HPD_RAW");
	const char *patterns[] = {
		"/sys/devices/platform/*.hdmi/hpd_raw",
		"/sys/bus/platform/devices/*.hdmi/hpd_raw",
	};
	size_t i;

	if (env && *env) {
		FILE *f = fopen(env, "r");
		int v;
		if (f) {
			if (fscanf(f, "%d", &v) == 1)
				val = v ? 1 : 0;
			fclose(f);
		}
		return val;
	}
	for (i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
		if (glob(patterns[i], 0, NULL, &g) == 0) {
			if (g.gl_pathc > 0) {
				FILE *f = fopen(g.gl_pathv[0], "r");
				int v;
				if (f) {
					if (fscanf(f, "%d", &v) == 1)
						val = v ? 1 : 0;
					fclose(f);
				}
			}
			globfree(&g);
			if (val >= 0)
				break;
		}
	}
	return val;
}

static int cec_configure(void)
{
	int fd;
	struct cec_log_addrs las;
	const char *dev = getenv("ZTE_CEC_DEV");

	if (!dev || !*dev)
		dev = CEC_DEV;
	fd = open(dev, O_RDWR);
	if (fd < 0)
		return -1;

	memset(&las, 0, sizeof(las));
	las.cec_version = CEC_OP_CEC_VERSION_2_0;
	las.num_log_addrs = 1;
	las.vendor_id = CEC_VENDOR_ID_NONE;
	las.flags = CEC_LOG_ADDRS_FL_CDC_ONLY;
	/* CDC_ONLY makes the kernel sanitise this to the unregistered LA. */
	las.log_addr_type[0] = CEC_LOG_ADDR_TYPE_UNREGISTERED;
	las.primary_device_type[0] = CEC_OP_PRIM_DEVTYPE_PLAYBACK;
	snprintf(las.osd_name, sizeof(las.osd_name), "ZTE HDMI");

	if (ioctl(fd, CEC_ADAP_S_LOG_ADDRS, &las) < 0) {
		logmsg("CEC configure failed: %s", strerror(errno));
		close(fd);
		return -1;
	}
	logmsg("CEC configured (unregistered poll mode)");
	return fd;
}

/* returns 1 if TV ACKed poll, 0 if NACK/no TV, -1 on error */
static int cec_poll_tv(int fd)
{
	struct cec_msg msg;

	if (fd < 0)
		return -1;
	memset(&msg, 0, sizeof(msg));
	msg.msg[0] = (CEC_LOG_ADDR_UNREGISTERED << 4) | CEC_LOG_ADDR_TV;
	msg.len = 1;
	msg.timeout = 250;
	if (ioctl(fd, CEC_TRANSMIT, &msg) < 0) {
		if (errno != EINTR)
			logmsg("CEC poll ioctl: %s", strerror(errno));
		return -1;
	}
	return (msg.tx_status & CEC_TX_STATUS_OK) ? 1 : 0;
}

static void usage(const char *argv0)
{
	fprintf(stderr, "Usage: %s [--once] [--verbose]\n", argv0);
}

int main(int argc, char **argv)
{
	int once = 0;
	int detect_only = 0;
	int verbose = 0;
	int hpd, cec, det, last = -2;
	int cand = -1, cand_cnt = 0;
	int cec_fd;
	int tick = 0;
	int cec_val = -1;
	int wait_logged = 0;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--once"))
			once = 1;
		else if (!strcmp(argv[i], "--detect"))
			detect_only = 1;
		else if (!strcmp(argv[i], "--verbose"))
			verbose = 1;
		else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			usage(argv[0]);
			return 0;
		} else {
			usage(argv[0]);
			return 2;
		}
	}

	hpd = read_hpd_raw();
	cec_fd = cec_configure();
	cec = cec_poll_tv(cec_fd);
	if (hpd == 1 || cec == 1)
		det = 1;
	else if (hpd == 0 || cec == 0)
		det = 0;
	else
		det = -1;
	if (detect_only) {
		printf("%d\n", det);
		if (cec_fd >= 0)
			close(cec_fd);
		return 0;
	}
	if (once) {
		char def[256] = "";
		get_default_sink(def, sizeof(def));
		printf("hpd_raw=%d cec=%d det=%d default_sink=%s\n",
		       hpd, cec, det, def);
		if (cec_fd >= 0)
			close(cec_fd);
		return 0;
	}

	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGHUP, on_signal);

	logmsg("daemon start: hpd_raw=%d cec=%d", hpd, cec);

	while (!g_stop) {
		hpd = read_hpd_raw();
		if (cec_fd < 0 && (tick % 10) == 0) {
			cec_fd = cec_configure();
			cec_val = -1;
		}
		if (cec_fd >= 0 && (tick % 2) == 0)
			cec_val = cec_poll_tv(cec_fd);
		cec = cec_val;

		if (hpd == 1 || cec == 1)
			det = 1;
		else if (hpd == 0 || cec == 0)
			det = 0;
		else
			det = -1;

		if (last == -2) {
			/* At startup only auto-pick HDMI when presence is detected;
			 * when absent keep the saved PulseAudio/manual choice. */
			if (det == 1) {
				if (apply_audio(1) == 0)
					last = 1;
			} else if (det == 0 || det == -1) {
				last = det;
				if (det == -1 && !wait_logged) {
					logmsg("no HDMI presence detector available (hpd_raw and CEC both absent)");
					wait_logged = 1;
				}
			}
		} else if (det >= 0 && det != last) {
			/* debounce 2 consecutive samples */
			if (det == cand) {
				cand_cnt++;
			} else {
				cand = det;
				cand_cnt = 1;
			}
			if (cand_cnt >= 2 && apply_audio(det) == 0) {
				last = det;
				cand_cnt = 0;
			}
		} else {
			cand = det;
			cand_cnt = 0;
		}

		if (verbose)
			printf("hpd_raw=%d cec=%d det=%d last=%d\n", hpd, cec, det, last);

		tick++;
		for (int i = 0; i < 10 && !g_stop; i++)
			usleep(100000); /* 1 s, responsive to SIGTERM */
	}

	if (cec_fd >= 0)
		close(cec_fd);
	logmsg("daemon stop");
	return 0;
}
