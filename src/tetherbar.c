/*
 * tetherbar — tray control for an Android phone's tethering, over adb (USB, or Wi-Fi once unplugged).
 *
 * Two independent channels are exposed: the Wi-Fi hotspot (softap) and USB
 * tethering (rndis/ncm). Each has its own on/off command and its own indicator
 * in the icon, because on many phones only one of them is actually reachable
 * from an unprivileged adb shell.
 *
 * Design notes:
 *  - Native XEmbed tray icon (libX11 + cairo). i3bar speaks XEmbed, not SNI,
 *    so docking directly avoids depending on snixembed being up.
 *  - Phone presence comes from the adb server's host:track-devices stream, so
 *    plug/unplug is push-driven: no polling and no wakeups while unplugged.
 *  - Switching goes through a tiny companion app on the phone (companion/),
 *    driven with `am broadcast`. An unprivileged adb shell cannot start
 *    tethering itself: `cmd wifi start-softap` is privileged, and `svc usb
 *    setFunctions rndis` only flips the gadget mode without telling the
 *    Tethering service, which then reverts it within seconds and can knock the
 *    phone off the USB bus. The app holds WRITE_SETTINGS (grantable from adb)
 *    and calls TetheringManager, so requests are real and stick.
 *  - Tethering state is read from `dumpsys tethering`'s "Tether state" list,
 *    which is what the service itself believes. The grep pattern is written as
 *    `Tethered[S]tate` so it cannot match its own command text if that ever
 *    shows up in a dump. (Do NOT use `dumpsys wifi` for this: it embeds adbd's
 *    log buffer, which echoes the command line being run.)
 *  - Wireless debugging is classic `adb tcpip`: adbd restarts listening on a
 *    TCP port as well as USB. No pairing is needed, since this laptop's key is
 *    already authorised over USB. The phone drops off USB for a moment while
 *    adbd restarts; track-devices sees it come back. The `adb connect` line
 *    goes on the clipboard: the tray owns CLIPBOARD and PRIMARY itself from a
 *    hidden window, the one-shot CLI hands it to xclip.
 *  - Once a phone seen over USB listens on Wi-Fi, the tray reconnects adb to
 *    it by itself; see "wireless auto-reconnect" below.
 */
#define _GNU_SOURCE
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <cairo/cairo-xlib.h>
#include <cairo/cairo.h>
#include <math.h>
#include <arpa/inet.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define VERSION "1.4.0"

enum { CH_WIFI = 0, CH_USB, CH_N };
static const char *ch_name[CH_N] = { "wifi", "usb" };
static const char *ch_label[CH_N] = { "Wi-Fi hotspot", "USB tethering" };

/* ------------------------------------------------------------------ util */

static int verbose;

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void logmsg(const char *fmt, ...)
{
	va_list ap;
	if (!verbose)
		return;
	fprintf(stderr, "[tetherbar] ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

static void die(const char *fmt, ...)
{
	va_list ap;
	fprintf(stderr, "tetherbar: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

/* Truncating copy that always NUL-terminates. memcpy rather than strncpy so
 * GCC doesn't warn about the deliberate truncation. */
static void strlcpy_(char *dst, const char *src, size_t n)
{
	size_t l;
	if (!n)
		return;
	l = strlen(src);
	if (l > n - 1)
		l = n - 1;
	memcpy(dst, src, l);
	dst[l] = '\0';
}

static char *trim(char *s)
{
	char *e;
	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
		s++;
	e = s + strlen(s);
	while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
		*--e = '\0';
	return s;
}

/* Find a "KEY=VAL" line in `out`; returns VAL's length (-1 if absent). */
static int kv_find(const char *out, const char *key, const char **val)
{
	size_t kl = strlen(key);
	const char *p = out;
	while (*p) {
		const char *e = strchr(p, '\n');
		size_t len = e ? (size_t)(e - p) : strlen(p);
		while (len && (p[len - 1] == '\r' || p[len - 1] == ' '))
			len--;
		if (len > kl && !strncmp(p, key, kl) && p[kl] == '=') {
			*val = p + kl + 1;
			return (int)(len - kl - 1);
		}
		if (!e)
			break;
		p = e + 1;
	}
	return -1;
}

/* Value of a "KEY=ON|OFF" line in `out`; returns -1 if absent, else 0/1. */
static int kv_flag(const char *out, const char *key)
{
	const char *v;
	int vl = kv_find(out, key, &v);
	if (vl == 2 && !strncmp(v, "ON", 2))
		return 1;
	if (vl == 3 && !strncmp(v, "OFF", 3))
		return 0;
	return -1;
}

/* Copy a "KEY=VAL" value into dst; returns -1 (dst empty) if absent. */
static int kv_str(const char *out, const char *key, char *dst, size_t n)
{
	const char *v;
	int vl = kv_find(out, key, &v);
	dst[0] = '\0';
	if (vl < 0)
		return -1;
	if ((size_t)vl >= n)
		vl = (int)n - 1;
	memcpy(dst, v, (size_t)vl);
	dst[vl] = '\0';
	return 0;
}

static void first_line(const char *src, char *dst, size_t n)
{
	size_t i = 0;
	while (src[i] && src[i] != '\n' && i + 1 < n) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

static int looks_like_failure(const char *out)
{
	return strstr(out, "Exception") || strstr(out, "does not have access") ||
	       strstr(out, "does not have permission") || strstr(out, "Permission Denial") ||
	       strstr(out, "denied") || strstr(out, "Error:") || strstr(out, "error:") ||
	       strstr(out, "Unknown command") || strstr(out, "not found");
}

/* ---------------------------------------------------------------- config */

struct cfg {
	char adb[256];
	int primary;                  /* channel of --on/--off/--toggle by default */
	char ssid[128];
	char pass[128];
	char companion[96];           /* package of the on-phone companion app */
	char cmd_on[CH_N][512];
	char cmd_off[CH_N][512];
	char cmd_status[768];
	int adb_tcp_port;             /* wireless debugging port */
	int adb_autoconnect;          /* reconnect adb over Wi-Fi by itself */
	int poll_ms, fast_poll_ms, timeout_ms;
	char col_on[16], col_off[16], col_absent[16], col_busy[16], col_err[16], col_usb[16];
	int notify;
};

static struct cfg cfg = {
	.adb = "adb",
	.primary = CH_USB,
	.companion = "dev.devj.tetherctl",
	.adb_tcp_port = 5555,
	.adb_autoconnect = 1,
	.poll_ms = 4000,
	.fast_poll_ms = 900,
	.timeout_ms = 8000,
	.col_on = "#6ec46e",
	.col_off = "#a6acb4",
	.col_absent = "#8b9199",
	.col_busy = "#e0a33a",
	.col_err = "#e05a5a",
	.col_usb = "#5aa9e0",
	.notify = 1,
};

static char cfg_path[512];

static void cfg_default_path(void)
{
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	if (xdg && *xdg)
		snprintf(cfg_path, sizeof cfg_path, "%s/tetherbar/config", xdg);
	else
		snprintf(cfg_path, sizeof cfg_path, "%s/.config/tetherbar/config",
			 home ? home : ".");
}

static void cfg_load(void)
{
	FILE *f = fopen(cfg_path, "r");
	char line[900];
	if (!f)
		return;
	while (fgets(line, sizeof line, f)) {
		char *k, *v, *eq;
		k = trim(line);
		if (!*k || *k == '#' || *k == ';')
			continue;
		eq = strchr(k, '=');
		if (!eq)
			continue;
		*eq = '\0';
		v = trim(eq + 1);
		k = trim(k);
		if (!strcmp(k, "adb")) strlcpy_(cfg.adb, v, sizeof cfg.adb);
		else if (!strcmp(k, "primary")) cfg.primary = strcmp(v, "wifi") ? CH_USB : CH_WIFI;
		else if (!strcmp(k, "ssid")) strlcpy_(cfg.ssid, v, sizeof cfg.ssid);
		else if (!strcmp(k, "passphrase")) strlcpy_(cfg.pass, v, sizeof cfg.pass);
		else if (!strcmp(k, "companion")) strlcpy_(cfg.companion, v, sizeof cfg.companion);
		else if (!strcmp(k, "wifi_cmd_on")) strlcpy_(cfg.cmd_on[CH_WIFI], v, sizeof cfg.cmd_on[0]);
		else if (!strcmp(k, "wifi_cmd_off")) strlcpy_(cfg.cmd_off[CH_WIFI], v, sizeof cfg.cmd_off[0]);
		else if (!strcmp(k, "usb_cmd_on")) strlcpy_(cfg.cmd_on[CH_USB], v, sizeof cfg.cmd_on[0]);
		else if (!strcmp(k, "usb_cmd_off")) strlcpy_(cfg.cmd_off[CH_USB], v, sizeof cfg.cmd_off[0]);
		else if (!strcmp(k, "cmd_status")) strlcpy_(cfg.cmd_status, v, sizeof cfg.cmd_status);
		else if (!strcmp(k, "adb_tcp_port")) cfg.adb_tcp_port = atoi(v);
		else if (!strcmp(k, "adb_autoconnect")) cfg.adb_autoconnect = !strcmp(v, "on") || !strcmp(v, "1");
		else if (!strcmp(k, "poll_ms")) cfg.poll_ms = atoi(v);
		else if (!strcmp(k, "fast_poll_ms")) cfg.fast_poll_ms = atoi(v);
		else if (!strcmp(k, "timeout_ms")) cfg.timeout_ms = atoi(v);
		else if (!strcmp(k, "color_on")) strlcpy_(cfg.col_on, v, sizeof cfg.col_on);
		else if (!strcmp(k, "color_off")) strlcpy_(cfg.col_off, v, sizeof cfg.col_off);
		else if (!strcmp(k, "color_absent")) strlcpy_(cfg.col_absent, v, sizeof cfg.col_absent);
		else if (!strcmp(k, "color_busy")) strlcpy_(cfg.col_busy, v, sizeof cfg.col_busy);
		else if (!strcmp(k, "color_error")) strlcpy_(cfg.col_err, v, sizeof cfg.col_err);
		else if (!strcmp(k, "color_usb")) strlcpy_(cfg.col_usb, v, sizeof cfg.col_usb);
		else if (!strcmp(k, "notify")) cfg.notify = !strcmp(v, "on") || !strcmp(v, "1");
	}
	fclose(f);
	if (cfg.poll_ms < 500) cfg.poll_ms = 500;
	if (cfg.fast_poll_ms < 300) cfg.fast_poll_ms = 300;
	if (cfg.timeout_ms < 1000) cfg.timeout_ms = 1000;
	if (cfg.adb_tcp_port < 1 || cfg.adb_tcp_port > 65535) cfg.adb_tcp_port = 5555;
}

/* -------------------------------------------------------------- commands */

/*
 * Status: the Tethering service's own view. Lines look like
 *     wlan0 - TetheredState - lastError = 0
 * Note the hotspot may live on wlan0 itself when the chip has no STA/AP
 * concurrency, so the Wi-Fi pattern must not exclude it.
 */
#define STATUS_CMD                                                             \
	"T=$(dumpsys tethering 2>/dev/null); W=OFF; U=OFF; "                    \
	"echo \"$T\" | grep -qE '^ *(wlan|softap|ap_br)[a-z_]*[0-9]+ - Tethered[S]tate' && W=ON; " \
	"echo \"$T\" | grep -qE '^ *(rndis|usb|ncm)[0-9]+ - Tethered[S]tate' && U=ON; " \
	"echo \"WIFI=$W\"; echo \"USB=$U\""

static void cmd_for(int ch, int on, char *dst, size_t n)
{
	const char *ov = on ? cfg.cmd_on[ch] : cfg.cmd_off[ch];
	if (*ov) {
		strlcpy_(dst, ov, n);
		return;
	}
	/* --include-stopped-packages: a freshly installed app that has never been
	 * opened is in the "stopped" state and would otherwise be skipped. The
	 * receiver answers through the broadcast result, which am prints. */
	snprintf(dst, n,
		 "am broadcast --user current --include-stopped-packages "
		 "-n %s/.TetherReceiver -a %s.SET --es channel %s --es state %s 2>&1",
		 cfg.companion, cfg.companion, ch_name[ch], on ? "on" : "off");
}

/*
 * Wireless debugging: adbd records its TCP port in service.adb.tcp.port when
 * `adb tcpip` restarts it, and sets it back to 0 on `adb usb`. The address is
 * the phone's IPv4 on its Wi-Fi interface (wlan*, or the AP interface while
 * the hotspot is on).
 */
#define ADBW_STATUS_CMD                                                        \
	"echo \"ADB_TCP=$(getprop service.adb.tcp.port)\"; "                     \
	"echo \"ADB_IP=$(ip -4 -o addr 2>/dev/null | "                           \
	"sed -nE 's/^[0-9]+: *(s?wlan|ap)[0-9]+ +inet ([0-9.]+).*/\\2/p' | head -n1)\""

static void status_cmd(char *dst, size_t n)
{
	if (*cfg.cmd_status)
		snprintf(dst, n, "{ %s; }; " ADBW_STATUS_CMD, cfg.cmd_status);
	else
		strlcpy_(dst, STATUS_CMD "; " ADBW_STATUS_CMD, n);
}

/*
 * Interpret the output of a switch command. Returns 0 on success, else fills
 * `msg` with something worth showing in the tooltip.
 *   am prints:  Broadcast completed: result=1, data="started"
 *   result=1 accepted, result=2 refused (data says why), result=0 no receiver.
 */
static int action_failed(const char *out, int exit_status, char *msg, size_t n)
{
	const char *r = strstr(out, "result=");
	if (r) {
		int code = atoi(r + 7);
		const char *d = strstr(r, "data=\"");
		if (code == 1)
			return 0;
		if (code == 0) {
			snprintf(msg, n, "companion app not found — run companion/install.sh");
			return 1;
		}
		if (d) {
			const char *e = strchr(d + 6, '"');
			size_t l = e ? (size_t)(e - d - 6) : strlen(d + 6);
			if (l >= n) l = n - 1;
			memcpy(msg, d + 6, l);
			msg[l] = '\0';
		} else {
			snprintf(msg, n, "companion refused (result=%d)", code);
		}
		return 1;
	}
	if (exit_status != 0 || looks_like_failure(out)) {
		first_line(out, msg, n);
		if (!*msg)
			snprintf(msg, n, "command failed (exit %d)", exit_status);
		return 1;
	}
	return 0;
}
/* ------------------------------------------------------------- adb jobs */

enum { JOB_NONE = 0, JOB_STATUS, JOB_ACT, JOB_ADBW };

struct job {
	int type;
	int ch;                 /* JOB_ACT: channel being switched */
	int want;               /* JOB_ACT/JOB_ADBW: desired state */
	pid_t pid;
	int fd;
	long long deadline;
	char out[4096];
	size_t olen;
};

static struct job job = { .fd = -1 };
static char dev_serial[128];   /* adb -s target: USB serial, or ip:port over Wi-Fi */
static int dev_usb;             /* dev_serial is the USB device */
static char dev_phone[64];      /* the phone's USB serial, either way */
#define WIFI_POLL_MS 15000      /* status poll over Wi-Fi: spare the phone's radio */

static int job_running(void) { return job.type != JOB_NONE; }

static void job_reset(void)
{
	if (job.fd >= 0)
		close(job.fd);
	job.fd = -1;
	job.type = JOB_NONE;
	job.pid = 0;
	job.olen = 0;
	job.out[0] = '\0';
}

/* Run `adb -s <serial> <args...>` in the background as the current job. */
static void job_spawn(int type, int ch, int want, char *const args[])
{
	int pfd[2];
	pid_t pid;

	if (job_running() || !*dev_serial)
		return;
	if (pipe(pfd) < 0)
		return;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return;
	}
	if (pid == 0) {
		setpgid(0, 0);          /* own group, so a timeout kills adb too */
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[0]);
		close(pfd[1]);
		{
			char *argv[8] = { cfg.adb, (char *)"-s", dev_serial };
			int i;
			for (i = 0; args[i] && i < 4; i++)
				argv[3 + i] = args[i];
			execvp(cfg.adb, argv);
		}
		_exit(127);
	}
	close(pfd[1]);
	fcntl(pfd[0], F_SETFL, O_NONBLOCK);
	fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
	job.type = type;
	job.ch = ch;
	job.want = want;
	job.pid = pid;
	job.fd = pfd[0];
	job.olen = 0;
	job.out[0] = '\0';
	job.deadline = now_ms() + cfg.timeout_ms;
	logmsg("job type=%d ch=%d: %s %s", type, ch, args[0], args[1] ? args[1] : "");
}

static void job_start(int type, int ch, int want, const char *remote)
{
	char *args[] = { (char *)"shell", (char *)remote, NULL };
	if (*remote)
		job_spawn(type, ch, want, args);
}

/* `adb tcpip PORT` / `adb usb` — both restart adbd on the phone. */
static void adbw_args(int on, char port[8], char *args[3])
{
	snprintf(port, 8, "%d", cfg.adb_tcp_port);
	args[0] = (char *)(on ? "tcpip" : "usb");
	args[1] = on ? port : NULL;
	args[2] = NULL;
}

/* Fire-and-forget helper; double fork so we never have to reap it. */
static void spawn_detached(const char *file, char *const argv[])
{
	pid_t pid = fork();
	if (pid == 0) {
		if (fork() == 0) {
			int null = open("/dev/null", O_RDWR);
			if (null >= 0) { dup2(null, 0); dup2(null, 1); dup2(null, 2); }
			setpgid(0, 0);
			execvp(file, argv);
			_exit(127);
		}
		_exit(0);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
}

static void notify_user(const char *title, const char *body)
{
	char *argv[] = { (char *)"notify-send", (char *)"-a", (char *)"tetherbar",
			 (char *)"-h",
			 (char *)"string:x-canonical-private-synchronous:tetherbar",
			 (char *)title, (char *)body, NULL };
	if (cfg.notify)
		spawn_detached("notify-send", argv);
}

/* -------------------------------------------------- adb host:track-devices */

static int adb_fd = -1;
static int adb_hdr_done;
static long long adb_retry_at;
static int adb_backoff_ms = 1000;
static long long adb_server_started_at;
static char adb_buf[8192];
static size_t adb_blen;

static void adb_close(void)
{
	if (adb_fd >= 0)
		close(adb_fd);
	adb_fd = -1;
	adb_hdr_done = 0;
	adb_blen = 0;
}

static void adb_start_server(void)
{
	char *argv[] = { cfg.adb, (char *)"start-server", NULL };
	long long t = now_ms();
	if (adb_server_started_at && t - adb_server_started_at < 20000)
		return;                 /* don't hammer */
	adb_server_started_at = t;
	spawn_detached(cfg.adb, argv);
	logmsg("spawned `%s start-server`", cfg.adb);
}

static int adb_connect(void)
{
	struct sockaddr_in sa;
	const char *req = "host:track-devices";
	char hdr[8];
	int fd, one = 1;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	memset(&sa, 0, sizeof sa);
	sa.sin_family = AF_INET;
	sa.sin_port = htons(5037);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
		close(fd);
		adb_start_server();
		return -1;
	}
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
	snprintf(hdr, sizeof hdr, "%04zx", strlen(req));
	if (write(fd, hdr, 4) != 4 || write(fd, req, strlen(req)) != (ssize_t)strlen(req)) {
		close(fd);
		return -1;
	}
	fcntl(fd, F_SETFL, O_NONBLOCK);
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	logmsg("adb track-devices connected");
	return fd;
}

/* --------------------------------------------------------- state machine */

static int tray_mode;                    /* async machinery only runs in the tray */
static int ch_on[CH_N] = { -1, -1 };     /* -1 unknown, 0 off, 1 on */
static int busy_ch = -1;                 /* channel mid-transition */
static char last_err[256];
static long long err_until;              /* show the error state until this time */
static long long next_poll_at;
static int fast_polls;
static int pend_ch = -1, pend_want;      /* queued action */
static int expect_ch = -1, expect_want;
static int expect_retried;           /* one automatic re-request per action */
static long long expect_until;
static int adbw_port = -1;               /* wireless debugging: -1 ?, 0 off, else port */
static char adbw_ip[48];                 /* phone's Wi-Fi address */
static int pend_adbw = -1;               /* queued wireless-debugging switch */
static int adbw_expect = -1;             /* awaited state; survives the adbd restart */
static long long adbw_until;

#define ERR_SHOW_MS 12000

static void redraw(void);
static void tip_update(void);
static void icon_refresh(void) { redraw(); }

static void set_error(const char *msg)
{
	strlcpy_(last_err, msg, sizeof last_err);
	err_until = now_ms() + ERR_SHOW_MS;
}

/* Let a transient failure fade back to the phone's real state. */
static int err_expire(void)
{
	if (!*last_err || now_ms() < err_until)
		return 0;
	last_err[0] = '\0';
	return 1;
}

static void schedule_poll(int fast)
{
	if (fast) {
		fast_polls = 8;
		next_poll_at = now_ms() + cfg.fast_poll_ms;
	} else {
		int slow = dev_usb || cfg.poll_ms > WIFI_POLL_MS ? cfg.poll_ms : WIFI_POLL_MS;
		next_poll_at = now_ms() + (fast_polls > 0 ? cfg.fast_poll_ms : slow);
		if (fast_polls > 0)
			fast_polls--;
	}
}

static void pump(void)
{
	char cmd[1024];

	if (job_running() || !*dev_serial)
		return;

	if (pend_ch >= 0) {
		int ch = pend_ch, want = pend_want;
		cmd_for(ch, want, cmd, sizeof cmd);
		pend_ch = -1;
		if (ch != expect_ch || want != expect_want)
			expect_retried = 0;
		expect_ch = ch;
		expect_want = want;
		expect_until = now_ms() + 12000;
		busy_ch = ch;
		icon_refresh();
		job_start(JOB_ACT, ch, want, cmd);
		return;
	}
	if (pend_adbw >= 0) {
		char port[8], *args[3];
		adbw_args(pend_adbw, port, args);
		adbw_expect = pend_adbw;
		adbw_until = now_ms() + 15000;
		pend_adbw = -1;
		icon_refresh();
		job_spawn(JOB_ADBW, -1, adbw_expect, args);
		return;
	}
	if (now_ms() >= next_poll_at) {
		status_cmd(cmd, sizeof cmd);
		job_start(JOB_STATUS, -1, 0, cmd);
	}
}

static void request(int ch, int want)
{
	if (!*dev_serial || ch < 0 || ch >= CH_N)
		return;
	last_err[0] = '\0';
	pend_ch = ch;
	pend_want = want;
	pump();
}

static void toggle_ch(int ch)
{
	if (!*dev_serial || busy_ch >= 0 || (ch == CH_USB && !dev_usb))
		return;
	request(ch, ch_on[ch] == 1 ? 0 : 1);
}

static int adbw_busy(void) { return adbw_expect >= 0 && now_ms() <= adbw_until; }

static void toggle_adbw(void)
{
	if (!*dev_serial || !dev_usb || busy_ch >= 0 || adbw_busy())
		return;
	last_err[0] = '\0';
	pend_adbw = adbw_port > 0 ? 0 : 1;
	pump();
}

/* "192.168.1.23:5555", or a fallback when the phone has no Wi-Fi address. */
static void adbw_addr(char *dst, size_t n)
{
	if (*adbw_ip)
		snprintf(dst, n, "%s:%d", adbw_ip, adbw_port);
	else
		snprintf(dst, n, "port %d, no Wi-Fi address", adbw_port);
}

static void clip_set(const char *text);
static int is_tcp_serial(const char *s, size_t n);
static void ar_devices(const char *payload);
static void phone_remember(const char *serial);
static void phone_set_addr(const char *serial, const char *addr);
static void ar_trigger(int fresh);
static int ar_wifi_dev(char *dst, size_t n, char *phone, size_t pn);
static void on_device_reselect(void);

static void adbw_update(const char *out)
{
	char port[16];

	if (kv_str(out, "ADB_TCP", port, sizeof port) < 0)
		return;
	adbw_port = atoi(port) > 0 ? atoi(port) : 0;
	kv_str(out, "ADB_IP", adbw_ip, sizeof adbw_ip);
	if (*dev_phone) {
		/* where the phone listens, for reconnecting once it is unplugged */
		char addr[80] = "";
		if (adbw_port > 0 && *adbw_ip)
			adbw_addr(addr, sizeof addr);
		phone_set_addr(dev_phone, addr);
	}
	if (adbw_expect < 0)
		return;
	if ((adbw_port > 0) == adbw_expect) {
		char addr[80], msg[160];
		adbw_addr(addr, sizeof addr);
		if (adbw_expect && *adbw_ip) {
			char line[96];
			snprintf(line, sizeof line, "adb connect %s", addr);
			clip_set(line);
			snprintf(msg, sizeof msg, "Wireless debugging on — copied:\n%s", line);
		} else if (adbw_expect)
			snprintf(msg, sizeof msg, "Wireless debugging on (%s)", addr);
		else
			snprintf(msg, sizeof msg, "Wireless debugging off");
		notify_user("ADB", msg);
		adbw_expect = -1;
		fast_polls = 0;
	} else if (now_ms() > adbw_until) {
		set_error("wireless debugging: adbd did not switch");
		notify_user("ADB", last_err);
		adbw_expect = -1;
	}
}

static void job_finish(int exit_status)
{
	int type = job.type, ch = job.ch, want = job.want;
	char out[sizeof job.out];

	memcpy(out, job.out, sizeof out);
	job_reset();

	if (strstr(out, "device not found") || strstr(out, "no devices") ||
	    strstr(out, "device offline")) {
		dev_serial[0] = '\0';
		dev_usb = 0;
		busy_ch = -1;
		expect_ch = -1;
		ch_on[CH_WIFI] = ch_on[CH_USB] = -1;
		adbw_port = -1;
		icon_refresh();
		if (adbw_expect >= 0)
			schedule_poll(1);
		return;
	}

	if (type == JOB_ADBW) {
		/* adb prints "restarting in TCP mode port: 5555" / "restarting in
		 * USB mode"; anything starting "error:" is a refusal. */
		if (exit_status != 0 || strstr(out, "error")) {
			char m[200], l[160];
			first_line(out, l, sizeof l);
			snprintf(m, sizeof m, "wireless debugging: %s",
				 *l ? l : "adb failed");
			set_error(m);
			notify_user("ADB", last_err);
			adbw_expect = -1;
		}
		icon_refresh();
		schedule_poll(1);
		return;
	}

	if (type == JOB_STATUS) {
		int w = kv_flag(out, "WIFI"), u = kv_flag(out, "USB");
		adbw_update(out);
		if (w >= 0 || u >= 0) {
			if (w >= 0) ch_on[CH_WIFI] = w;
			if (u >= 0) ch_on[CH_USB] = u;
			if (expect_ch >= 0) {
				if (ch_on[expect_ch] == expect_want) {
					char msg[128];
					snprintf(msg, sizeof msg, "%s %s", ch_label[expect_ch],
						 expect_want ? "enabled" : "disabled");
					notify_user("Tethering", msg);
					expect_ch = -1;
					busy_ch = -1;
					fast_polls = 0;
				} else if (now_ms() > expect_until && !expect_retried) {
					/* Accepted but nothing happened: seen when a Wi-Fi start
					 * races the STA teardown. One re-request fixes it. */
					logmsg("%s did not come up, retrying once", ch_label[expect_ch]);
					expect_retried = 1;
					pend_ch = expect_ch;
					pend_want = expect_want;
					pump();
					return;
				} else if (now_ms() > expect_until) {
					if (!*last_err) {
						char m[160];
						snprintf(m, sizeof m,
							 "%s: command had no effect",
							 ch_label[expect_ch]);
						set_error(m);
					}
					notify_user("Tethering failed", last_err);
					expect_ch = -1;
					busy_ch = -1;
					fast_polls = 0;
				}
			}
		} else if (*out) {
			char m[200];
			first_line(out, m, sizeof m);
			set_error(m);
		}
		icon_refresh();
		schedule_poll(0);
		return;
	}

	/* JOB_ACT */
	{
		char m[200];
		if (!action_failed(out, exit_status, m, sizeof m))
			goto accepted;
		set_error(m);
		logmsg("action failed: %s", last_err);
		notify_user("Tethering failed", last_err);
		expect_ch = -1;
		busy_ch = -1;
		icon_refresh();
		schedule_poll(0);
		return;
	}
accepted:
	(void)ch; (void)want;
	schedule_poll(1);       /* accepted — confirm by polling quickly */
}

static void job_pump_io(void)
{
	ssize_t n;
	int st = 0;

	if (!job_running())
		return;
	for (;;) {
		if (job.olen + 1 >= sizeof job.out) {
			job.olen = sizeof job.out - 1;
			break;
		}
		n = read(job.fd, job.out + job.olen, sizeof job.out - 1 - job.olen);
		if (n > 0) {
			job.olen += (size_t)n;
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return;
		break;
	}
	job.out[job.olen] = '\0';
	waitpid(job.pid, &st, 0);
	job_finish(WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

static void job_check_timeout(void)
{
	int st = 0;
	if (!job_running() || now_ms() < job.deadline)
		return;
	logmsg("job timed out, killing pid %d", (int)job.pid);
	kill(-job.pid, SIGKILL);
	waitpid(job.pid, &st, 0);
	job_reset();
	if (*dev_serial && !dev_usb)
		ar_trigger(1);          /* a Wi-Fi link that hangs: check it */
	set_error("adb timed out");
	expect_ch = -1;
	busy_ch = -1;
	icon_refresh();
	schedule_poll(0);
}

/* Parse one host:track-devices payload: "serial\tstate\n" per line. */
static char devlist_last[4096];        /* last host:track-devices payload */

static void on_device_list(const char *payload)
{
	char found[128] = "", phone[64] = "";
	const char *p = payload;
	int usb;

	if (payload != devlist_last)
		strlcpy_(devlist_last, payload, sizeof devlist_last);
	ar_devices(payload);
	while (*p) {
		const char *e = strchr(p, '\n');
		size_t len = e ? (size_t)(e - p) : strlen(p);
		const char *tab = memchr(p, '\t', len);
		if (tab) {
			size_t slen = (size_t)(tab - p);
			const char *st = tab + 1;
			size_t stlen = len - slen - 1;
			/* USB serials never contain ':' — that marks a TCP device. */
			if (slen && slen < sizeof found && !is_tcp_serial(p, slen) &&
			    stlen >= 6 && !strncmp(st, "device", 6)) {
				memcpy(found, p, slen);
				found[slen] = '\0';
				break;
			}
		}
		if (!e)
			break;
		p = e + 1;
	}
	usb = *found != '\0';
	if (usb)
		strlcpy_(phone, found, sizeof phone);
	else if (tray_mode)
		ar_wifi_dev(found, sizeof found, phone, sizeof phone);  /* unplugged */

	if (!strcmp(found, dev_serial) && usb == dev_usb)
		return;

	strlcpy_(dev_serial, found, sizeof dev_serial);
	strlcpy_(dev_phone, phone, sizeof dev_phone);
	dev_usb = usb;
	last_err[0] = '\0';
	expect_ch = -1;
	pend_ch = -1;
	busy_ch = -1;
	fast_polls = 0;
	ch_on[CH_WIFI] = ch_on[CH_USB] = -1;
	adbw_port = -1;
	pend_adbw = -1;
	if (adbw_expect >= 0 && now_ms() > adbw_until)
		adbw_expect = -1;
	if (job_running()) {
		kill(-job.pid, SIGKILL);
		waitpid(job.pid, NULL, 0);
		job_reset();
	}
	if (*dev_serial) {
		logmsg("device attached: %s%s", dev_serial, usb ? "" : " (Wi-Fi)");
		if (usb)
			phone_remember(dev_serial);
		next_poll_at = 0;
		if (tray_mode)
			pump();
	} else {
		logmsg("device detached");
	}
	if (tray_mode && !usb)
		ar_trigger(1);              /* unplugged: time to reach it over Wi-Fi */
	icon_refresh();
}

/* Pick the device again from the last list, e.g. once a Wi-Fi address is
 * known to belong to a phone. */
static void on_device_reselect(void)
{
	on_device_list(devlist_last);
}

static void adb_pump_io(void)
{
	ssize_t n;

	if (adb_fd < 0)
		return;
	for (;;) {
		if (adb_blen + 1 >= sizeof adb_buf)
			adb_blen = 0;
		n = read(adb_fd, adb_buf + adb_blen, sizeof adb_buf - 1 - adb_blen);
		if (n > 0) {
			adb_blen += (size_t)n;
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		logmsg("adb connection lost");
		adb_close();
		adb_retry_at = now_ms() + adb_backoff_ms;
		on_device_list("");
		return;
	}
	for (;;) {
		size_t need;
		char lenhex[5];
		if (!adb_hdr_done) {
			if (adb_blen < 4)
				return;
			if (strncmp(adb_buf, "OKAY", 4)) {
				logmsg("adb refused track-devices");
				adb_close();
				adb_retry_at = now_ms() + 5000;
				return;
			}
			memmove(adb_buf, adb_buf + 4, adb_blen - 4);
			adb_blen -= 4;
			adb_hdr_done = 1;
			adb_backoff_ms = 1000;
			continue;
		}
		if (adb_blen < 4)
			return;
		memcpy(lenhex, adb_buf, 4);
		lenhex[4] = '\0';
		need = (size_t)strtoul(lenhex, NULL, 16);
		if (adb_blen < 4 + need)
			return;
		{
			char payload[4096];
			size_t cp = need < sizeof payload - 1 ? need : sizeof payload - 1;
			memcpy(payload, adb_buf + 4, cp);
			payload[cp] = '\0';
			on_device_list(payload);
		}
		memmove(adb_buf, adb_buf + 4 + need, adb_blen - 4 - need);
		adb_blen -= 4 + need;
	}
}

static void adb_maybe_reconnect(void)
{
	if (adb_fd >= 0 || now_ms() < adb_retry_at)
		return;
	adb_fd = adb_connect();
	if (adb_fd < 0) {
		adb_backoff_ms = adb_backoff_ms < 15000 ? adb_backoff_ms * 2 : 15000;
		adb_retry_at = now_ms() + adb_backoff_ms;
	}
}

/* ------------------------------------------------ wireless auto-reconnect */

/*
 * Keeps adb connected to the phone over Wi-Fi whenever it listens on TCP
 * (classic `adb tcpip`, or Android's Wireless debugging), so a laptop
 * suspend, a Wi-Fi change or a phone that left and came back needs no cable.
 *
 * The adb server gives up on a TCP device after a few failed reconnects and
 * never looks for it again, and nothing else runs `adb connect`. So:
 *  - Phones are known by their USB serial, recorded when tetherbar sees one
 *    over USB, together with the last Wi-Fi address that worked (state file).
 *  - The adb server's own mDNS browser (host:mdns:services) lists each phone
 *    as "adb-<serial>-<random>", so its current address is found without
 *    knowing its IP: _adb._tcp for `adb tcpip`, _adb-tls-connect._tcp for
 *    Wireless debugging. Without an mDNS entry the last address is tried a
 *    few times.
 *  - After a resume or a change of the laptop's addresses, existing Wi-Fi
 *    connections are probed with `adb shell true`: a TCP connection to a
 *    phone that went away stays "device" for many minutes, and every command
 *    to it hangs, and so is one whose phone mDNS now lists on another IP.
 *    Entries that fail the probe or stay offline are disconnected.
 *  - Nothing new is connected while the phone is on USB, so a plain `adb`
 *    does not suddenly see two devices.
 * At most one helper adb process runs at a time. Scans are a local socket
 * request to the adb server; none run while no phone is known.
 */

#define PH_MAX 8
#define TD_MAX 16
#define AR_FAST_MS 5000             /* scan interval after a trigger */
#define AR_FAST_FOR_MS 120000       /* ... for this long */
#define AR_SLOW_MS 30000            /* phone known but not connected */
#define AR_IDLE_MS 60000            /* all known phones connected */
#define AR_FALLBACK_TRIES 3         /* last-address attempts per trigger */
#define AR_PROBE_MS 6000
#define AR_CONNECT_MS 15000
#define AR_OFFLINE_MS 10000         /* "offline" longer than this is stale */

struct phone {
	char serial[64];
	char addr[64];              /* last Wi-Fi address that worked, or "" */
	int fallback_fails;
	int probe;                  /* check its live connection on next scan */
	unsigned turn;              /* rotates through the addresses to try */
};

struct tcpdev {
	char serial[128];           /* "ip:port" or an mDNS instance name */
	int online;
	long long since;            /* when it entered this state */
};

static struct phone phones[PH_MAX];
static int phone_n;
static char phones_path[512];
static struct tcpdev tcpdevs[TD_MAX];
static int tcpdev_n;
static int tcpdevs_known;           /* a device list arrived since (re)connect */

static long long ar_next_at = -1;   /* next scan, -1 none */
static long long ar_fast_until;
static long long ar_net_at;         /* debounced network change, 0 none */
static long long ar_gap_ms = -1;    /* CLOCK_BOOTTIME - CLOCK_MONOTONIC */
static int nl_fd = -1;

enum { AUX_NONE = 0, AUX_PROBE, AUX_CONNECT };
static struct {
	int type;
	pid_t pid;
	long long deadline;
	char addr[128];
	int phone;                  /* AUX_CONNECT: index into phones */
	int fallback;               /* AUX_CONNECT: to the last address */
} aux;

/* mDNS-connected transports are named "adb-SERIAL-xyz._adb-tls-connect._tcp". */
static int is_tcp_serial(const char *s, size_t n)
{
	return memchr(s, ':', n) || memmem(s, n, "._tcp", 5);
}

/* Non-empty, only [A-Za-z0-9] and `extra`, never starting with '-'. Keeps
 * anything read from the state file or the network out of adb's options. */
static int token_ok(const char *s, const char *extra)
{
	const char *p;
	if (!*s || *s == '-')
		return 0;
	for (p = s; *p; p++)
		if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
		      (*p >= '0' && *p <= '9') || strchr(extra, *p)))
			return 0;
	return 1;
}

#define SERIAL_CHARS "._-"
#define ADDR_CHARS ".:[]%"

static void phones_path_init(void)
{
	const char *xdg = getenv("XDG_STATE_HOME");
	const char *home = getenv("HOME");
	if (xdg && *xdg)
		snprintf(phones_path, sizeof phones_path, "%s/tetherbar/phones", xdg);
	else
		snprintf(phones_path, sizeof phones_path, "%s/.local/state/tetherbar/phones",
			 home ? home : ".");
}

static void phones_load(void)
{
	FILE *f;
	char line[256];

	phones_path_init();
	f = fopen(phones_path, "r");
	if (!f)
		return;
	while (phone_n < PH_MAX && fgets(line, sizeof line, f)) {
		char serial[64] = "", addr[64] = "";
		if (sscanf(line, "%63s %63s", serial, addr) < 1 ||
		    !token_ok(serial, SERIAL_CHARS))
			continue;
		if (!token_ok(addr, ADDR_CHARS))
			addr[0] = '\0';
		strlcpy_(phones[phone_n].serial, serial, sizeof phones[0].serial);
		strlcpy_(phones[phone_n].addr, addr, sizeof phones[0].addr);
		phone_n++;
	}
	fclose(f);
	logmsg("%d known phone(s) for Wi-Fi reconnect", phone_n);
}

/* mkdir -p for the state file's directory. */
static void mkdirs_for(const char *path)
{
	char d[512];
	char *p;
	strlcpy_(d, path, sizeof d);
	for (p = d + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		mkdir(d, 0700);
		*p = '/';
	}
}

static void phones_save(void)
{
	char tmp[540];
	FILE *f;
	int i;

	if (!*phones_path)
		return;
	mkdirs_for(phones_path);
	snprintf(tmp, sizeof tmp, "%s.tmp", phones_path);
	f = fopen(tmp, "w");
	if (!f) {
		logmsg("cannot write %s: %s", tmp, strerror(errno));
		return;
	}
	for (i = 0; i < phone_n; i++)
		fprintf(f, "%s %s\n", phones[i].serial, *phones[i].addr ? phones[i].addr : "-");
	if (fclose(f) != 0 || rename(tmp, phones_path) != 0) {
		logmsg("cannot write %s: %s", phones_path, strerror(errno));
		unlink(tmp);
	}
}

static int phone_find(const char *serial)
{
	int i;
	for (i = 0; i < phone_n; i++)
		if (!strcmp(phones[i].serial, serial))
			return i;
	return -1;
}

/* A phone seen over USB: remember it. */
static void phone_remember(const char *serial)
{
	if (!tray_mode || !token_ok(serial, SERIAL_CHARS) || phone_find(serial) >= 0)
		return;
	if (phone_n == PH_MAX) {         /* forget the oldest */
		memmove(phones, phones + 1, sizeof phones[0] * (PH_MAX - 1));
		phone_n--;
	}
	memset(&phones[phone_n], 0, sizeof phones[0]);
	strlcpy_(phones[phone_n].serial, serial, sizeof phones[0].serial);
	phone_n++;
	phones_save();
	logmsg("remembering %s for Wi-Fi reconnect", serial);
}

/* Record (or with "" clear) the Wi-Fi address a phone answers on. */
static void phone_set_addr(const char *serial, const char *addr)
{
	int i = phone_find(serial);
	if (i < 0 || (*addr && !token_ok(addr, ADDR_CHARS)) || !strcmp(phones[i].addr, addr))
		return;
	strlcpy_(phones[i].addr, addr, sizeof phones[0].addr);
	phones_save();
}

static void ar_schedule(long long at)
{
	if (ar_next_at < 0 || at < ar_next_at)
		ar_next_at = at;
}

/*
 * Look again now, and often for a while. `fresh` (start, unplug, resume,
 * network change) also re-arms the last-address tries and probes live
 * connections; a mere change in adb's device list does not.
 */
static void ar_trigger(int fresh)
{
	int i;
	long long t = now_ms();
	ar_fast_until = t + AR_FAST_FOR_MS;
	for (i = 0; fresh && i < phone_n; i++) {
		phones[i].fallback_fails = 0;
		phones[i].probe = 1;
	}
	ar_schedule(t);
}

/* Called with every host:track-devices payload. */
static void ar_devices(const char *payload)
{
	struct tcpdev old[TD_MAX];
	int old_n = tcpdev_n, changed, i, j;
	const char *p = payload;
	long long t = now_ms();

	memcpy(old, tcpdevs, sizeof old);
	tcpdev_n = 0;
	tcpdevs_known = adb_hdr_done;       /* "" from a lost adb connection is no list */
	while (*p && tcpdev_n < TD_MAX) {
		const char *e = strchr(p, '\n');
		size_t len = e ? (size_t)(e - p) : strlen(p);
		const char *tab = memchr(p, '\t', len);
		if (tab) {
			size_t slen = (size_t)(tab - p);
			if (slen && slen < sizeof tcpdevs[0].serial && is_tcp_serial(p, slen)) {
				struct tcpdev *d = &tcpdevs[tcpdev_n++];
				memcpy(d->serial, p, slen);
				d->serial[slen] = '\0';
				d->online = len - slen - 1 >= 6 && !strncmp(tab + 1, "device", 6);
			}
		}
		if (!e)
			break;
		p = e + 1;
	}
	changed = old_n != tcpdev_n;
	for (i = 0; i < tcpdev_n; i++) {
		struct tcpdev *d = &tcpdevs[i];
		d->since = t;
		for (j = 0; j < old_n; j++)
			if (!strcmp(old[j].serial, d->serial) && old[j].online == d->online)
				d->since = old[j].since;
		changed |= d->since == t;
	}
	if (changed && tray_mode)
		ar_trigger(0);
}

/* One request to the adb server, blocking for at most ~1.5 s. Fills `buf`
 * with the reply's payload; returns 0 on OKAY. */
static int adb_query(const char *req, char *buf, size_t n)
{
	struct sockaddr_in sa;
	struct timeval tv = { 1, 500000 };
	char hdr[5];
	size_t got = 0, need = 0, len = strlen(req);
	int fd, ok = -1;

	buf[0] = '\0';
	fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	memset(&sa, 0, sizeof sa);
	sa.sin_family = AF_INET;
	sa.sin_port = htons(5037);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (len > 0xffff)
		goto out;
	snprintf(hdr, sizeof hdr, "%04x", (unsigned)len);
	if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0 ||
	    write(fd, hdr, 4) != 4 || write(fd, req, len) != (ssize_t)len)
		goto out;
	/* "OKAY" + 4 hex digits + payload */
	{
		char head[8];
		while (got < 8) {
			ssize_t r = read(fd, head + got, 8 - got);
			if (r <= 0)
				break;
			got += (size_t)r;
		}
		if (got < 4 || strncmp(head, "OKAY", 4))
			goto out;
		ok = 0;
		if (got < 8)
			goto out;
		memcpy(hdr, head + 4, 4);
		hdr[4] = '\0';
		need = strtoul(hdr, NULL, 16);
	}
	got = 0;
	while (got < need && got + 1 < n) {
		ssize_t r = read(fd, buf + got, (need < n - 1 ? need : n - 1) - got);
		if (r <= 0)
			break;
		got += (size_t)r;
	}
	buf[got] = '\0';
out:
	close(fd);
	return ok;
}

static void ar_disconnect(const char *addr)
{
	char req[160], reply[256];
	snprintf(req, sizeof req, "host:disconnect:%.127s", addr);
	adb_query(req, reply, sizeof reply);
	logmsg("disconnected stale %s (%s)", addr, reply);
}

/* Start `adb [-s addr] <cmd> [addr]` as the helper process. */
static void aux_spawn(int type, const char *addr, int phone, int fallback)
{
	pid_t pid;

	if (!token_ok(addr, ADDR_CHARS SERIAL_CHARS))
		return;
	pid = fork();
	if (pid < 0)
		return;
	if (pid == 0) {
		int null = open("/dev/null", O_RDWR);
		if (null >= 0) { dup2(null, 0); dup2(null, 1); dup2(null, 2); }
		setpgid(0, 0);
		if (type == AUX_PROBE) {
			char *argv[] = { cfg.adb, (char *)"-s", (char *)addr,
					 (char *)"shell", (char *)"true", NULL };
			execvp(cfg.adb, argv);
		} else {
			char *argv[] = { cfg.adb, (char *)"connect", (char *)addr, NULL };
			execvp(cfg.adb, argv);
		}
		_exit(127);
	}
	aux.type = type;
	aux.pid = pid;
	aux.phone = phone;
	aux.fallback = fallback;
	aux.deadline = now_ms() + (type == AUX_PROBE ? AR_PROBE_MS : AR_CONNECT_MS);
	strlcpy_(aux.addr, addr, sizeof aux.addr);
	logmsg("%s %s%s", type == AUX_PROBE ? "probing" : "adb connect", addr,
	       fallback ? " (last known address)" : "");
}

static int tcpdev_online(const char *serial)
{
	int i;
	for (i = 0; i < tcpdev_n; i++)
		if (tcpdevs[i].online && !strcmp(tcpdevs[i].serial, serial))
			return 1;
	return 0;
}

/* Reap the helper; returns 1 while it is still running. */
static int aux_check(void)
{
	int st = 0, ok;
	pid_t r;

	if (aux.type == AUX_NONE)
		return 0;
	r = waitpid(aux.pid, &st, WNOHANG);
	if (r == 0 && now_ms() < aux.deadline)
		return 1;
	if (r == 0) {
		kill(-aux.pid, SIGKILL);
		waitpid(aux.pid, &st, 0);
		st = -1;
	}
	ok = st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
	if (aux.type == AUX_PROBE) {
		if (!ok) {
			logmsg("%s does not answer", aux.addr);
			ar_disconnect(aux.addr);
		}
	} else if (aux.phone < phone_n) {
		/* track-devices usually reports the new device before adb exits. */
		if (tcpdev_online(aux.addr)) {
			logmsg("connected to %s over Wi-Fi", aux.addr);
			if (strchr(aux.addr, ':'))
				phone_set_addr(phones[aux.phone].serial, aux.addr);
			phones[aux.phone].fallback_fails = 0;
			if (!*dev_serial)
				on_device_reselect();
		} else {
			phones[aux.phone].fallback_fails += aux.fallback;
			aux.type = AUX_NONE;
			ar_schedule(now_ms() + (now_ms() < ar_fast_until ? AR_FAST_MS : AR_SLOW_MS));
			return 0;
		}
	}
	aux.type = AUX_NONE;
	ar_schedule(now_ms() + 300);
	return 0;
}

/* Does this adb transport belong to phone p? `seen` = its mDNS addresses. */
static int ar_belongs(const struct tcpdev *d, const struct phone *p,
		      char seen[][64], int nseen)
{
	char tag[80];
	int i;
	if (*p->addr && !strcmp(d->serial, p->addr))
		return 1;
	for (i = 0; i < nseen; i++)
		if (!strcmp(d->serial, seen[i]))
			return 1;
	snprintf(tag, sizeof tag, "adb-%.63s-", p->serial);
	return !strncmp(d->serial, tag, strlen(tag));
}

/* Same host in two "host:port" addresses? */
static int same_host(const char *a, const char *b)
{
	const char *ca = strrchr(a, ':'), *cb = strrchr(b, ':');
	return ca && cb && ca - a == cb - b && !strncmp(a, b, (size_t)(ca - a));
}

/* Returns 1 if it started the helper process (one step per call). */
static int ar_scan_phone(int pi, const char *mdns)
{
	struct phone *p = &phones[pi];
	char seen[4][64], tag[80];
	const char *cand[5], *pick, *l;
	int nseen = 0, ncand = 0, live = -1, settling = 0, i;
	size_t tl;
	long long t = now_ms();

	if (dev_usb && !strcmp(p->serial, dev_phone))
		return 0;                       /* on USB right now */

	/* "adb-SERIAL-xyz\t_adb._tcp\t192.168.1.23:5555\n" per line */
	snprintf(tag, sizeof tag, "adb-%.63s-", p->serial);
	tl = strlen(tag);
	for (l = mdns; *l; ) {
		const char *e = strchr(l, '\n');
		size_t len = e ? (size_t)(e - l) : strlen(l);
		char line[256], *svc, *addr;
		if (len < sizeof line && !strncmp(l, tag, tl)) {
			memcpy(line, l, len);
			line[len] = '\0';
			svc = strchr(line, '\t');
			addr = svc ? strchr(svc + 1, '\t') : NULL;
			if (addr) {
				*svc++ = '\0';
				*addr++ = '\0';
				if (token_ok(addr, ADDR_CHARS) && strlen(addr) < 64 && nseen < 4 &&
				    (!strncmp(svc, "_adb._tcp", 9) ||
				     !strncmp(svc, "_adb-tls-connect._tcp", 21)))
					strlcpy_(seen[nseen++], addr, 64);
			}
		}
		if (!e)
			break;
		l = e + 1;
	}

	for (i = 0; i < tcpdev_n; i++) {
		struct tcpdev *d = &tcpdevs[i];
		int moved = nseen > 0 && strchr(d->serial, ':') != NULL, j;
		if (!ar_belongs(d, p, seen, nseen))
			continue;
		for (j = 0; j < nseen; j++)
			moved &= !same_host(d->serial, seen[j]);
		if (!d->online && t - d->since < AR_OFFLINE_MS) {
			/* "offline" is also what connecting looks like */
			settling = 1;
			ar_schedule(d->since + AR_OFFLINE_MS + 100);
			continue;
		}
		if (!d->online) {
			ar_disconnect(d->serial);
			continue;
		}
		if (live < 0) {
			live = i;
			/* mDNS has it on another IP: gone, or a stale mDNS record? */
			p->probe |= moved;
		}
	}

	if (live >= 0) {
		if (strchr(tcpdevs[live].serial, ':'))
			phone_set_addr(p->serial, tcpdevs[live].serial);
		if (!*dev_serial)
			on_device_reselect();
		p->fallback_fails = 0;
		if (p->probe) {
			p->probe = 0;
			aux_spawn(AUX_PROBE, tcpdevs[live].serial, pi, 0);
			return aux.type != AUX_NONE;
		}
		return 0;
	}
	p->probe = 0;
	if (settling)
		return 0;

	/* adb's mDNS list keeps stale records whose port refuses connections,
	 * so take turns: each address it lists, then the last one that worked. */
	for (i = 0; i < nseen; i++)
		cand[ncand++] = seen[i];
	if (*p->addr && p->fallback_fails < AR_FALLBACK_TRIES) {
		int listed = 0;
		for (i = 0; i < nseen; i++)
			listed |= !strcmp(seen[i], p->addr);
		if (!listed)
			cand[ncand++] = p->addr;
	}
	if (!ncand)
		return 0;
	pick = cand[p->turn++ % (unsigned)ncand];
	aux_spawn(AUX_CONNECT, pick, pi, pick == p->addr);
	return aux.type != AUX_NONE;
}

/* Laptop addresses changed (Wi-Fi join, DHCP, resume): a netlink socket. */
static void nl_open(void)
{
	struct sockaddr_nl sa;
	if (!cfg.adb_autoconnect)
		return;
	nl_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (nl_fd < 0)
		return;
	memset(&sa, 0, sizeof sa);
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR;
	if (bind(nl_fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
		close(nl_fd);
		nl_fd = -1;
	}
}

static void nl_pump(void)
{
	char buf[8192];
	ssize_t n;

	while ((n = recv(nl_fd, buf, sizeof buf, 0)) > 0) {
		struct nlmsghdr *h;
		for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
			struct ifaddrmsg *ifa = NLMSG_DATA(h);
			if ((h->nlmsg_type != RTM_NEWADDR && h->nlmsg_type != RTM_DELADDR) ||
			    h->nlmsg_len < NLMSG_LENGTH(sizeof *ifa) ||
			    ifa->ifa_scope == RT_SCOPE_HOST || ifa->ifa_scope == RT_SCOPE_LINK)
				continue;
			/* let DHCP, routes and the phone's mDNS settle */
			ar_net_at = now_ms() + 3000;
		}
	}
}

/* Main-loop step. Returns how long the loop may sleep for our sake. */
static long long ar_tick(void)
{
	struct timespec b, m;
	long long t = now_ms(), gap, wait = 60000;
	char mdns[4096];
	int i, todo = 0;

	if (!cfg.adb_autoconnect || !phone_n)
		return wait;

	clock_gettime(CLOCK_BOOTTIME, &b);
	clock_gettime(CLOCK_MONOTONIC, &m);
	gap = (long long)(b.tv_sec - m.tv_sec) * 1000 + (b.tv_nsec - m.tv_nsec) / 1000000;
	if (ar_gap_ms >= 0 && gap - ar_gap_ms > 2000) {
		logmsg("resumed after %lld s", (gap - ar_gap_ms) / 1000);
		ar_trigger(1);
	}
	ar_gap_ms = gap;
	if (ar_net_at && t >= ar_net_at) {
		logmsg("network changed");
		ar_net_at = 0;
		ar_trigger(1);
	}

	if (aux_check())
		return 250;                     /* reaped by polling: see aux_spawn */
	if (adb_fd < 0 || !tcpdevs_known || ar_next_at < 0 || t < ar_next_at)
		goto sleep;

	ar_next_at = -1;
	adb_query("host:mdns:services", mdns, sizeof mdns);
	for (i = 0; i < phone_n; i++)
		if (ar_scan_phone(i, mdns))
			return 250;                 /* the rest after the helper */
	for (i = 0; i < phone_n; i++) {
		struct phone *p = &phones[i];
		int j, live = 0;
		if (dev_usb && !strcmp(p->serial, dev_phone))
			continue;
		for (j = 0; j < tcpdev_n; j++)
			live |= tcpdevs[j].online && ar_belongs(&tcpdevs[j], p, NULL, 0);
		todo |= !live;
	}
	ar_schedule(t + (!todo ? AR_IDLE_MS : t < ar_fast_until ? AR_FAST_MS : AR_SLOW_MS));
sleep:
	if (ar_next_at >= 0 && ar_next_at - t < wait)
		wait = ar_next_at - t;
	if (ar_net_at && ar_net_at - t < wait)
		wait = ar_net_at - t;
	return wait < 0 ? 0 : wait;
}

/* A known phone's live Wi-Fi connection: its adb serial and the phone's
 * USB serial. Returns 0 if there is none. */
static int ar_wifi_dev(char *dst, size_t n, char *phone, size_t pn)
{
	int i, j;
	for (i = 0; i < phone_n; i++)
		for (j = 0; j < tcpdev_n; j++)
			if (tcpdevs[j].online && ar_belongs(&tcpdevs[j], &phones[i], NULL, 0)) {
				strlcpy_(dst, tcpdevs[j].serial, n);
				strlcpy_(phone, phones[i].serial, pn);
				return 1;
			}
	return 0;
}

/* ------------------------------------------------------------------- X11 */

static Display *dpy;
static int screen;
static Window root;
static Window win = None, tray = None, menu_win = None, tip_win = None;
static Visual *vis;
static Colormap cmap;
static int depth, argb;
static int icon_w = 22, icon_h = 22;
static cairo_surface_t *surf;
static int running = 1;

static Atom a_tray_sel, a_tray_opcode, a_tray_visual, a_xembed_info, a_manager;
static Atom a_net_wm_wtype, a_net_wm_wtype_dock;

static void parse_color(const char *s, double *r, double *g, double *b)
{
	unsigned int v = 0;
	if (*s == '#')
		s++;
	sscanf(s, "%6x", &v);
	*r = ((v >> 16) & 0xff) / 255.0;
	*g = ((v >> 8) & 0xff) / 255.0;
	*b = (v & 0xff) / 255.0;
}

/*
 * Glyph geometry in unit space, scaled to whatever cell the tray hands us
 * (tray heights run 16–32px, so this is derived rather than tuned for one).
 * The broadcast arcs carry Wi-Fi hotspot state; a plug badge in the corner is
 * added when USB tethering is up. States differ in shape as well as colour so
 * they survive 16px and colour-blind viewers.
 */
#define G_DOT 0.13
#define G_R1  0.36
#define G_R2  0.60
#define G_LW  0.15
#define G_A1  (200.0 * M_PI / 180.0)
#define G_A2  (340.0 * M_PI / 180.0)

static void draw_plug(cairo_t *cr, int size, double r, double g, double b)
{
	double s = size * 0.44;
	double x0 = size - s, y0 = size - s;
	double lw = s * 0.16;
	int pass;

	/* Two passes: a dark halo first so the badge separates from the arcs. */
	for (pass = 0; pass < 2; pass++) {
		if (pass == 0)
			cairo_set_source_rgba(cr, 0, 0, 0, 0.45);
		else
			cairo_set_source_rgb(cr, r, g, b);
		cairo_set_line_width(cr, pass == 0 ? lw * 1.5 : lw);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);

		/* prongs */
		cairo_move_to(cr, x0 + s * 0.34, y0 + s * 0.16);
		cairo_line_to(cr, x0 + s * 0.34, y0 + s * 0.02);
		cairo_move_to(cr, x0 + s * 0.66, y0 + s * 0.16);
		cairo_line_to(cr, x0 + s * 0.66, y0 + s * 0.02);
		cairo_stroke(cr);
		/* cord */
		cairo_move_to(cr, x0 + s * 0.50, y0 + s * 0.66);
		cairo_line_to(cr, x0 + s * 0.50, y0 + s * 0.98);
		cairo_stroke(cr);
		/* body */
		cairo_rectangle(cr, x0 + s * 0.18, y0 + s * 0.18, s * 0.64, s * 0.48);
		if (pass == 0)
			cairo_stroke(cr);
		else
			cairo_fill(cr);
	}
}

static void draw_icon(cairo_t *cr, int size)
{
	double r, g, b, ur, ug, ub;
	int absent = !*dev_serial;
	int err = *last_err != '\0';
	int wifi_on = ch_on[CH_WIFI] == 1;
	int usb_on = ch_on[CH_USB] == 1;
	double faint = 0.45;
	double margin = size * 0.07;
	double avail = size - 2 * margin;
	double bw = 2 * (G_R2 * cos(20.0 * M_PI / 180.0) + G_LW / 2);
	double bh = (G_R2 + G_LW / 2) + G_DOT;
	double scale = avail / (bw > bh ? bw : bh);

	if (absent)            parse_color(cfg.col_absent, &r, &g, &b);
	else if (busy_ch >= 0) parse_color(cfg.col_busy, &r, &g, &b);
	else if (err)          parse_color(cfg.col_err, &r, &g, &b);
	else if (wifi_on)      parse_color(cfg.col_on, &r, &g, &b);
	else                   parse_color(cfg.col_off, &r, &g, &b);

	cairo_save(cr);
	cairo_translate(cr, size / 2.0,
			size / 2.0 + ((G_R2 + G_LW / 2) - G_DOT) / 2.0 * scale);
	cairo_scale(cr, scale, scale);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_width(cr, G_LW);

	cairo_set_source_rgb(cr, r, g, b);
	cairo_arc(cr, 0, 0, G_DOT, 0, 2 * M_PI);
	cairo_fill(cr);

	cairo_set_source_rgba(cr, r, g, b, (wifi_on || busy_ch >= 0) ? 1.0 : faint);
	cairo_arc(cr, 0, 0, G_R1, G_A1, G_A2);
	cairo_stroke(cr);

	cairo_set_source_rgba(cr, r, g, b, wifi_on ? 1.0 : faint);
	cairo_arc(cr, 0, 0, G_R2, G_A1, G_A2);
	cairo_stroke(cr);
	cairo_restore(cr);

	if (absent) {
		double m = size * 0.17;
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_set_line_width(cr, G_LW * scale * 0.85);
		cairo_set_source_rgb(cr, r, g, b);
		cairo_move_to(cr, m, m);
		cairo_line_to(cr, size - m, size - m);
		cairo_stroke(cr);
		return;
	}

	if (usb_on || busy_ch == CH_USB) {
		if (busy_ch == CH_USB)
			parse_color(cfg.col_busy, &ur, &ug, &ub);
		else
			parse_color(cfg.col_usb, &ur, &ug, &ub);
		draw_plug(cr, size, ur, ug, ub);
	}
}

static void redraw(void)
{
	cairo_t *cr;
	int size = icon_w < icon_h ? icon_w : icon_h;

	if (win == None || !surf)
		return;
	if (argb) {
		cr = cairo_create(surf);
		cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
		cairo_set_source_rgba(cr, 0, 0, 0, 0);
		cairo_paint(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	} else {
		/* ParentRelative background: let the bar paint through, then draw. */
		XClearWindow(dpy, win);
		cr = cairo_create(surf);
	}
	cairo_translate(cr, (icon_w - size) / 2.0, (icon_h - size) / 2.0);
	draw_icon(cr, size);
	cairo_destroy(cr);
	tip_update();
	XFlush(dpy);
}

static const char *onoff(int v) { return v < 0 ? "?" : v ? "on" : "off"; }

static void status_text(char *dst, size_t n)
{
	if (!*dev_serial && adbw_busy())
		snprintf(dst, n, "Wireless debugging: waiting for adbd to restart…");
	else if (!*dev_serial)
		snprintf(dst, n, "No phone connected");
	else if (busy_ch >= 0)
		snprintf(dst, n, "%s: switching…", ch_label[busy_ch]);
	else if (adbw_busy())
		snprintf(dst, n, "Wireless debugging: switching…");
	else if (*last_err)
		snprintf(dst, n, "Error: %s", last_err);
	else if (adbw_port > 0) {
		char addr[80];
		adbw_addr(addr, sizeof addr);
		snprintf(dst, n, "%s%s — Wi-Fi hotspot: %s, USB tethering: %s, adb: %s",
			 dev_phone, dev_usb ? "" : " (Wi-Fi)",
			 onoff(ch_on[CH_WIFI]), onoff(ch_on[CH_USB]), addr);
	} else
		snprintf(dst, n, "%s%s — Wi-Fi hotspot: %s, USB tethering: %s",
			 dev_phone, dev_usb ? "" : " (Wi-Fi)",
			 onoff(ch_on[CH_WIFI]), onoff(ch_on[CH_USB]));
}

/* ------------------------------------------------------------- tooltip */

/*
 * Hovering shows status_text() in one line. A left click pins a panel with
 * the details instead; it follows state changes while open and closes on
 * another click, or once the pointer has left both the icon and the panel.
 */
#define TIP_LINES 9
#define TIP_LINE_H 16
#define TIP_LEAVE_MS 600

static char tip_lines[TIP_LINES][320];
static int tip_n, tip_w, tip_h, tip_pinned;
static long long tip_close_at;          /* pinned panel: pointer left, 0 none */

static void tip_add(const char *fmt, ...)
{
	va_list ap;
	if (tip_n >= TIP_LINES)
		return;
	va_start(ap, fmt);
	vsnprintf(tip_lines[tip_n++], sizeof tip_lines[0], fmt, ap);
	va_end(ap);
}

static void detail_lines(void)
{
	char wdev[128] = "", wphone[64];
	int wifi_adb = dev_usb ? ar_wifi_dev(wdev, sizeof wdev, wphone, sizeof wphone)
			       : *dev_serial != '\0';

	if (!dev_usb && *dev_serial)
		strlcpy_(wdev, dev_serial, sizeof wdev);
	if (!*dev_serial) {
		tip_add("No phone connected");
	} else {
		tip_add("Phone %s, %s", dev_phone, dev_usb ? "on USB" : "over Wi-Fi");
		tip_add("%s:  %s", ch_label[CH_WIFI],
			busy_ch == CH_WIFI ? "switching…" : onoff(ch_on[CH_WIFI]));
		tip_add("%s:  %s", ch_label[CH_USB],
			busy_ch == CH_USB ? "switching…" : onoff(ch_on[CH_USB]));
		if (adbw_busy())
			tip_add("Wireless debugging:  switching…");
		else if (adbw_port > 0) {
			char addr[80];
			adbw_addr(addr, sizeof addr);
			tip_add("Wireless debugging:  on, %s", addr);
		} else
			tip_add("Wireless debugging:  %s", onoff(adbw_port));
	}

	if (wifi_adb)
		tip_add("adb over Wi-Fi:  %s%s", wdev,
			cfg.adb_autoconnect ? "" : " (auto-reconnect off)");
	else if (!cfg.adb_autoconnect)
		tip_add("adb over Wi-Fi:  not connected (auto-reconnect off)");
	else if (dev_usb)
		tip_add("adb over Wi-Fi:  not connected (waits while on USB)");
	else
		tip_add("adb over Wi-Fi:  not connected, looking for it");

	if (*last_err)
		tip_add("Error:  %s", last_err);
	if (*dev_serial && !dev_usb)
		tip_add("Right click: switch  ·  USB tethering and Wireless debugging need the cable");
	else
		tip_add("Right click: switch  ·  Middle click: refresh");
}

static void tip_build(void)
{
	tip_n = 0;
	if (tip_pinned)
		detail_lines();
	else {
		status_text(tip_lines[0], sizeof tip_lines[0]);
		tip_n = 1;
	}
}

static void tip_draw(void)
{
	cairo_surface_t *s;
	cairo_t *cr;
	int i;

	if (tip_win == None)
		return;
	s = cairo_xlib_surface_create(dpy, tip_win, DefaultVisual(dpy, screen), tip_w, tip_h);
	cr = cairo_create(s);
	cairo_set_source_rgb(cr, 0.14, 0.16, 0.19);
	cairo_paint(cr);
	cairo_set_source_rgb(cr, 0.32, 0.35, 0.39);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, 0.5, 0.5, tip_w - 1, tip_h - 1);
	cairo_stroke(cr);
	cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL,
			       CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, 11);
	for (i = 0; i < tip_n; i++) {
		int hint = tip_pinned && i == tip_n - 1;
		if (hint)
			cairo_set_source_rgb(cr, 0.55, 0.58, 0.62);
		else
			cairo_set_source_rgb(cr, 0.90, 0.90, 0.90);
		cairo_move_to(cr, 8, 15 + i * TIP_LINE_H + (hint ? 4 : 0));
		cairo_show_text(cr, tip_lines[i]);
	}
	cairo_destroy(cr);
	cairo_surface_destroy(s);
	XFlush(dpy);
}

static void tip_destroy(void)
{
	if (tip_win != None) {
		XDestroyWindow(dpy, tip_win);
		tip_win = None;
	}
}

static void tip_hide(void)
{
	tip_destroy();
	tip_pinned = 0;
	tip_close_at = 0;
}

/* (Re)create the window for the current lines. */
static void tip_map(void)
{
	cairo_surface_t *s;
	cairo_t *cr;
	XSetWindowAttributes at;
	Window child;
	int rx, ry, i;

	tip_destroy();
	s = cairo_xlib_surface_create(dpy, root, DefaultVisual(dpy, screen), 1, 1);
	cr = cairo_create(s);
	cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL,
			       CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, 11);
	tip_w = 0;
	for (i = 0; i < tip_n; i++) {
		cairo_text_extents_t ext;
		cairo_text_extents(cr, tip_lines[i], &ext);
		if ((int)ext.width + 16 > tip_w)
			tip_w = (int)ext.width + 16;
	}
	tip_h = 22 + (tip_n - 1) * TIP_LINE_H + (tip_pinned ? 4 : 0);
	cairo_destroy(cr);
	cairo_surface_destroy(s);

	XTranslateCoordinates(dpy, win, root, 0, 0, &rx, &ry, &child);
	if (ry < DisplayHeight(dpy, screen) / 2)
		ry += icon_h + 4;
	else
		ry -= tip_h + 4;
	if (rx + tip_w > DisplayWidth(dpy, screen))
		rx = DisplayWidth(dpy, screen) - tip_w - 2;
	if (rx < 0)
		rx = 0;

	at.override_redirect = True;
	at.save_under = True;
	at.background_pixel = BlackPixel(dpy, screen);
	tip_win = XCreateWindow(dpy, root, rx, ry, tip_w, tip_h, 0, CopyFromParent,
				InputOutput, CopyFromParent,
				CWOverrideRedirect | CWSaveUnder | CWBackPixel, &at);
	XSelectInput(dpy, tip_win, ExposureMask | ButtonPressMask |
		     EnterWindowMask | LeaveWindowMask);
	XMapRaised(dpy, tip_win);
	tip_draw();
}

static void tip_show(void)
{
	tip_build();
	tip_map();
}

/* State changed: keep an open tooltip or panel current. */
static void tip_update(void)
{
	char old[TIP_LINES][320];
	int old_n = tip_n;

	if (tip_win == None)
		return;
	memcpy(old, tip_lines, sizeof old);
	tip_build();
	if (tip_n != old_n || memcmp(old, tip_lines, sizeof old))
		tip_map();
}

static void tip_toggle_pinned(void)
{
	if (tip_pinned) {
		tip_hide();
		return;
	}
	tip_pinned = 1;
	tip_close_at = 0;
	tip_show();
	next_poll_at = 0;               /* fresh state while it is open */
	fast_polls = 0;
	pump();
}

/* ---------------------------------------------------------------- menu */

enum { MA_NONE = 0, MA_WIFI, MA_USB, MA_ADBW, MA_COPY, MA_REFRESH, MA_ADB, MA_QUIT };

struct mitem {
	char label[96];
	int action;
	int enabled;
};

static struct mitem mitems[10];
static int mitem_n, menu_w, menu_h, menu_sel = -1;
static long long menu_opened_at;
#define MI_H 22
#define MI_PAD 6

static void menu_add(const char *label, int action, int enabled)
{
	if (mitem_n >= (int)(sizeof mitems / sizeof mitems[0]))
		return;
	strlcpy_(mitems[mitem_n].label, label, sizeof mitems[0].label);
	mitems[mitem_n].action = action;
	mitems[mitem_n].enabled = enabled;
	mitem_n++;
}

static void menu_build(void)
{
	char t[160];
	int have = *dev_serial != '\0', idle = busy_ch < 0;

	mitem_n = 0;
	status_text(t, sizeof t);
	menu_add(t, MA_NONE, 0);
	snprintf(t, sizeof t, "%s  [%s]", ch_label[CH_WIFI], onoff(ch_on[CH_WIFI]));
	menu_add(t, MA_WIFI, have && idle);
	snprintf(t, sizeof t, "%s  [%s]%s", ch_label[CH_USB], onoff(ch_on[CH_USB]),
		 have && !dev_usb ? "  needs USB" : "");
	menu_add(t, MA_USB, have && idle && dev_usb);
	if (adbw_port > 0) {
		char addr[80];
		adbw_addr(addr, sizeof addr);
		snprintf(t, sizeof t, "Wireless debugging  [%s]", addr);
	} else {
		snprintf(t, sizeof t, "Wireless debugging  [%s]",
			 adbw_busy() ? "…" : onoff(adbw_port));
	}
	if (have && !dev_usb)
		strncat(t, "  needs USB", sizeof t - strlen(t) - 1);
	menu_add(t, MA_ADBW, have && idle && dev_usb && !adbw_busy());
	if (adbw_port > 0 && *adbw_ip)
		menu_add("Copy \"adb connect\" command", MA_COPY, 1);
	menu_add("Refresh status", MA_REFRESH, have);
	menu_add("Restart adb server", MA_ADB, 1);
	menu_add("Quit", MA_QUIT, 1);
}

static void menu_draw(void)
{
	cairo_surface_t *s;
	cairo_t *cr;
	int i;

	if (menu_win == None)
		return;
	s = cairo_xlib_surface_create(dpy, menu_win, DefaultVisual(dpy, screen),
				      menu_w, menu_h);
	cr = cairo_create(s);
	cairo_set_source_rgb(cr, 0.16, 0.18, 0.21);
	cairo_paint(cr);
	cairo_set_source_rgb(cr, 0.30, 0.33, 0.37);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, 0.5, 0.5, menu_w - 1, menu_h - 1);
	cairo_stroke(cr);
	cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL,
			       CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, 11.5);

	for (i = 0; i < mitem_n; i++) {
		int y = MI_PAD + i * MI_H;
		if (i == menu_sel && mitems[i].enabled) {
			cairo_set_source_rgb(cr, 0.20, 0.42, 0.66);
			cairo_rectangle(cr, 1, y, menu_w - 2, MI_H);
			cairo_fill(cr);
		}
		if (i == 0)
			cairo_set_source_rgb(cr, 0.62, 0.66, 0.70);
		else if (!mitems[i].enabled)
			cairo_set_source_rgb(cr, 0.45, 0.48, 0.52);
		else
			cairo_set_source_rgb(cr, 0.90, 0.91, 0.92);
		cairo_move_to(cr, 10, y + MI_H - 7);
		cairo_show_text(cr, mitems[i].label);
		if (i == 0) {
			cairo_set_source_rgb(cr, 0.30, 0.33, 0.37);
			cairo_move_to(cr, 1, y + MI_H - 0.5);
			cairo_line_to(cr, menu_w - 1, y + MI_H - 0.5);
			cairo_stroke(cr);
		}
	}
	cairo_destroy(cr);
	cairo_surface_destroy(s);
	XFlush(dpy);
}

static void menu_close(void)
{
	if (menu_win == None)
		return;
	XUngrabPointer(dpy, CurrentTime);
	XUngrabKeyboard(dpy, CurrentTime);
	XDestroyWindow(dpy, menu_win);
	menu_win = None;
	menu_sel = -1;
}

static void adb_restart(void)
{
	char *argv[] = { cfg.adb, (char *)"kill-server", NULL };
	spawn_detached(cfg.adb, argv);
	adb_close();
	on_device_list("");
	adb_server_started_at = 0;
	adb_backoff_ms = 1000;
	adb_retry_at = now_ms() + 1200;
}

static void menu_activate(int idx)
{
	if (idx < 0 || idx >= mitem_n || !mitems[idx].enabled)
		return;
	switch (mitems[idx].action) {
	case MA_WIFI:    toggle_ch(CH_WIFI); break;
	case MA_USB:     toggle_ch(CH_USB); break;
	case MA_ADBW:    toggle_adbw(); break;
	case MA_COPY: {
		char addr[80], line[96];
		adbw_addr(addr, sizeof addr);
		snprintf(line, sizeof line, "adb connect %s", addr);
		clip_set(line);
		break;
	}
	case MA_REFRESH: next_poll_at = 0; fast_polls = 0; pump(); break;
	case MA_ADB:     adb_restart(); break;
	case MA_QUIT:    running = 0; break;
	}
}

static void menu_open(void)
{
	cairo_surface_t *s;
	cairo_t *cr;
	XSetWindowAttributes at;
	Window child;
	int rx, ry, wx, wy, i;

	menu_close();
	tip_hide();
	menu_build();

	s = cairo_xlib_surface_create(dpy, root, DefaultVisual(dpy, screen), 1, 1);
	cr = cairo_create(s);
	cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL,
			       CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, 11.5);
	menu_w = 170;
	for (i = 0; i < mitem_n; i++) {
		cairo_text_extents_t ext;
		cairo_text_extents(cr, mitems[i].label, &ext);
		if ((int)ext.width + 24 > menu_w)
			menu_w = (int)ext.width + 24;
	}
	cairo_destroy(cr);
	cairo_surface_destroy(s);
	menu_h = mitem_n * MI_H + 2 * MI_PAD;

	XTranslateCoordinates(dpy, win, root, 0, 0, &wx, &wy, &child);
	rx = wx;
	ry = wy < DisplayHeight(dpy, screen) / 2 ? wy + icon_h + 2 : wy - menu_h - 2;
	if (rx + menu_w > DisplayWidth(dpy, screen))
		rx = DisplayWidth(dpy, screen) - menu_w - 2;
	if (rx < 0) rx = 0;
	if (ry < 0) ry = 0;

	at.override_redirect = True;
	at.save_under = True;
	at.background_pixel = BlackPixel(dpy, screen);
	menu_win = XCreateWindow(dpy, root, rx, ry, menu_w, menu_h, 0, CopyFromParent,
				 InputOutput, CopyFromParent,
				 CWOverrideRedirect | CWSaveUnder | CWBackPixel, &at);
	XSelectInput(dpy, menu_win, ExposureMask);
	XMapRaised(dpy, menu_win);
	XGrabPointer(dpy, menu_win, False,
		     ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
		     GrabModeAsync, GrabModeAsync, None, None, CurrentTime);
	XGrabKeyboard(dpy, menu_win, False, GrabModeAsync, GrabModeAsync, CurrentTime);
	menu_opened_at = now_ms();
	menu_sel = -1;
	menu_draw();
}

static int menu_index_at(int x, int y)
{
	int i;
	if (x < 0 || x >= menu_w || y < MI_PAD)
		return -1;
	i = (y - MI_PAD) / MI_H;
	if (i < 0 || i >= mitem_n)
		return -1;
	return i;
}

/* ------------------------------------------------------------- docking */

static void surface_drop(void)
{
	if (surf) {
		cairo_surface_destroy(surf);
		surf = NULL;
	}
}

static void undock(void)
{
	surface_drop();
	if (win != None) {
		XDestroyWindow(dpy, win);
		win = None;
	}
}

static Visual *tray_visual(Window t, int *out_depth)
{
	Atom type;
	int fmt, cnt;
	unsigned long n, after;
	unsigned char *data = NULL;
	VisualID vid;
	XVisualInfo tmpl, *vi;
	Visual *v = NULL;

	if (XGetWindowProperty(dpy, t, a_tray_visual, 0, 1, False, XA_VISUALID,
			       &type, &fmt, &n, &after, &data) != Success || !data)
		return NULL;
	if (n < 1) {
		XFree(data);
		return NULL;
	}
	vid = (VisualID)((unsigned long *)data)[0];
	XFree(data);

	memset(&tmpl, 0, sizeof tmpl);
	tmpl.visualid = vid;
	tmpl.screen = screen;
	vi = XGetVisualInfo(dpy, VisualIDMask | VisualScreenMask, &tmpl, &cnt);
	if (vi && cnt > 0) {
		v = vi[0].visual;
		*out_depth = vi[0].depth;
	}
	if (vi)
		XFree(vi);
	return v;
}

static void try_dock(void)
{
	XSetWindowAttributes at;
	unsigned long attr_mask;
	unsigned long xembed_info[2] = { 0, 1 };   /* version 0, XEMBED_MAPPED */
	XClassHint ch;
	XEvent ev;

	if (win != None)
		return;
	tray = XGetSelectionOwner(dpy, a_tray_sel);
	if (tray == None)
		return;

	vis = tray_visual(tray, &depth);
	if (vis && depth == 32) {
		argb = 1;
		cmap = XCreateColormap(dpy, root, vis, AllocNone);
		at.colormap = cmap;
		at.background_pixel = 0;
		at.border_pixel = 0;
		at.event_mask = ExposureMask | StructureNotifyMask | ButtonPressMask |
				EnterWindowMask | LeaveWindowMask;
		attr_mask = CWColormap | CWBackPixel | CWBorderPixel | CWEventMask;
	} else {
		argb = 0;
		vis = DefaultVisual(dpy, screen);
		depth = DefaultDepth(dpy, screen);
		cmap = DefaultColormap(dpy, screen);
		at.background_pixmap = ParentRelative;
		at.event_mask = ExposureMask | StructureNotifyMask | ButtonPressMask |
				EnterWindowMask | LeaveWindowMask;
		attr_mask = CWBackPixmap | CWEventMask;
	}

	win = XCreateWindow(dpy, root, 0, 0, icon_w, icon_h, 0, depth, InputOutput,
			    vis, attr_mask, &at);
	XStoreName(dpy, win, "tetherbar");
	ch.res_name = (char *)"tetherbar";
	ch.res_class = (char *)"Tetherbar";
	XSetClassHint(dpy, win, &ch);
	XChangeProperty(dpy, win, a_xembed_info, a_xembed_info, 32, PropModeReplace,
			(unsigned char *)xembed_info, 2);
	XChangeProperty(dpy, win, a_net_wm_wtype, XA_ATOM, 32, PropModeReplace,
			(unsigned char *)&a_net_wm_wtype_dock, 1);

	memset(&ev, 0, sizeof ev);
	ev.xclient.type = ClientMessage;
	ev.xclient.window = tray;
	ev.xclient.message_type = a_tray_opcode;
	ev.xclient.format = 32;
	ev.xclient.data.l[0] = CurrentTime;
	ev.xclient.data.l[1] = 0;                  /* SYSTEM_TRAY_REQUEST_DOCK */
	ev.xclient.data.l[2] = (long)win;
	XSendEvent(dpy, tray, False, NoEventMask, &ev);
	XSync(dpy, False);

	surf = cairo_xlib_surface_create(dpy, win, vis, icon_w, icon_h);
	logmsg("docked into tray 0x%lx (argb=%d)", (unsigned long)tray, argb);
	redraw();
}

/* ------------------------------------------------------------ clipboard */

static Window clip_win = None;
static char clip_text[128];
static Atom a_clipboard, a_utf8, a_targets;

/* Own CLIPBOARD and PRIMARY with `text`; served from SelectionRequest. */
static void clip_set(const char *text)
{
	if (!dpy)
		return;
	if (clip_win == None) {
		clip_win = XCreateSimpleWindow(dpy, root, -10, -10, 1, 1, 0, 0, 0);
		a_clipboard = XInternAtom(dpy, "CLIPBOARD", False);
		a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
		a_targets = XInternAtom(dpy, "TARGETS", False);
	}
	strlcpy_(clip_text, text, sizeof clip_text);
	XSetSelectionOwner(dpy, a_clipboard, clip_win, CurrentTime);
	XSetSelectionOwner(dpy, XA_PRIMARY, clip_win, CurrentTime);
	XFlush(dpy);
	logmsg("clipboard: %s", clip_text);
}

static void clip_serve(XSelectionRequestEvent *rq)
{
	XEvent re;

	memset(&re, 0, sizeof re);
	re.xselection.type = SelectionNotify;
	re.xselection.requestor = rq->requestor;
	re.xselection.selection = rq->selection;
	re.xselection.target = rq->target;
	re.xselection.time = rq->time;
	re.xselection.property = rq->property != None ? rq->property : rq->target;

	if (rq->target == a_targets) {
		Atom t[3] = { a_targets, a_utf8, XA_STRING };
		XChangeProperty(dpy, rq->requestor, re.xselection.property, XA_ATOM, 32,
				PropModeReplace, (unsigned char *)t, 3);
	} else if (rq->target == a_utf8 || rq->target == XA_STRING) {
		XChangeProperty(dpy, rq->requestor, re.xselection.property, rq->target, 8,
				PropModeReplace, (unsigned char *)clip_text,
				(int)strlen(clip_text));
	} else {
		re.xselection.property = None;
	}
	XSendEvent(dpy, rq->requestor, False, 0, &re);
	XFlush(dpy);
}

/* --------------------------------------------------------------- events */

static long long redock_at;

static void handle_event(XEvent *ev)
{
	if (menu_win != None) {
		switch (ev->type) {
		case Expose:
			if (ev->xexpose.window == menu_win) {
				menu_draw();
				return;
			}
			break;
		case MotionNotify: {
			int i = menu_index_at(ev->xmotion.x, ev->xmotion.y);
			if (i != menu_sel) {
				menu_sel = i;
				menu_draw();
			}
			return;
		}
		case ButtonPress:
			if (ev->xbutton.x < 0 || ev->xbutton.y < 0 ||
			    ev->xbutton.x >= menu_w || ev->xbutton.y >= menu_h)
				menu_close();
			return;
		case ButtonRelease: {
			int i;
			if (now_ms() - menu_opened_at < 300)
				return;      /* the release that opened the menu */
			i = menu_index_at(ev->xbutton.x, ev->xbutton.y);
			menu_close();
			menu_activate(i);
			return;
		}
		case KeyPress: {
			KeySym ks = XLookupKeysym(&ev->xkey, 0);
			if (ks == XK_Escape) {
				menu_close();
			} else if (ks == XK_Return || ks == XK_KP_Enter) {
				int i = menu_sel;
				menu_close();
				menu_activate(i);
			} else if (ks == XK_Down || ks == XK_Up) {
				int step = ks == XK_Down ? 1 : -1, guard = 0, i = menu_sel;
				do {
					i += step;
					if (i < 1) i = mitem_n - 1;
					if (i >= mitem_n) i = 1;
				} while (!mitems[i].enabled && ++guard < mitem_n);
				menu_sel = i;
				menu_draw();
			}
			return;
		}
		default:
			break;
		}
	}

	switch (ev->type) {
	case Expose:
		if (ev->xexpose.window == win)
			redraw();
		else if (ev->xexpose.window == tip_win && !ev->xexpose.count)
			tip_draw();
		break;
	case ConfigureNotify:
		if (ev->xconfigure.window == win) {
			if (ev->xconfigure.width != icon_w || ev->xconfigure.height != icon_h) {
				icon_w = ev->xconfigure.width;
				icon_h = ev->xconfigure.height;
				if (surf)
					cairo_xlib_surface_set_size(surf, icon_w, icon_h);
			}
			redraw();
		}
		break;
	case ReparentNotify:
		if (ev->xreparent.window == win)
			redraw();
		break;
	case DestroyNotify:
		if (ev->xdestroywindow.window == win) {
			logmsg("tray icon window destroyed (tray restarting?)");
			surface_drop();
			win = None;
			redock_at = now_ms() + 1000;
		}
		break;
	case ButtonPress:
		logmsg("ButtonPress %u win=0x%lx", ev->xbutton.button,
		       (unsigned long)ev->xbutton.window);
		if (ev->xbutton.window == tip_win && tip_win != None) {
			tip_hide();         /* click on the panel closes it */
			break;
		}
		if (ev->xbutton.window != win)
			break;
		if (ev->xbutton.button == Button1)
			tip_toggle_pinned();
		else if (ev->xbutton.button == Button2) {
			next_poll_at = 0;
			pump();
		} else if (ev->xbutton.button == Button3) {
			tip_hide();
			menu_open();
		}
		break;
	case EnterNotify:
		logmsg("EnterNotify win=0x%lx (ours=0x%lx)",
		       (unsigned long)ev->xcrossing.window, (unsigned long)win);
		if (tip_pinned && (ev->xcrossing.window == win || ev->xcrossing.window == tip_win))
			tip_close_at = 0;
		else if (ev->xcrossing.window == win)
			tip_show();
		break;
	case LeaveNotify:
		logmsg("LeaveNotify win=0x%lx", (unsigned long)ev->xcrossing.window);
		if (tip_pinned && (ev->xcrossing.window == win || ev->xcrossing.window == tip_win))
			tip_close_at = now_ms() + TIP_LEAVE_MS;
		else if (ev->xcrossing.window == win)
			tip_hide();
		break;
	case SelectionRequest:
		if (ev->xselectionrequest.owner == clip_win && clip_win != None)
			clip_serve(&ev->xselectionrequest);
		break;
	case ClientMessage:
		if (ev->xclient.message_type == a_manager &&
		    (Atom)ev->xclient.data.l[1] == a_tray_sel) {
			logmsg("tray manager appeared");
			undock();
			redock_at = now_ms() + 200;
		}
		break;
	default:
		break;
	}
}

/* ----------------------------------------------------------- CLI helpers */

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
	nanosleep(&ts, NULL);
}

/* One-shot adb host service (e.g. "host:devices"), blocking. */
static int adb_host_query(const char *service, char *out, size_t n)
{
	if (adb_query(service, out, n) == 0)
		return 0;
	adb_server_started_at = 0;      /* not running yet: start it, try again */
	adb_start_server();
	msleep(1500);
	return adb_query(service, out, n);
}

static int cli_find_device(void)
{
	char list[4096];
	if (adb_host_query("host:devices", list, sizeof list) < 0)
		return -1;
	dev_serial[0] = '\0';
	on_device_list(list);
	return *dev_serial ? 0 : -1;
}

static int run_adb_shell(const char *remote, char *out, size_t n)
{
	int pfd[2], st = 0;
	pid_t pid;
	size_t got = 0;
	ssize_t r;

	out[0] = '\0';
	if (pipe(pfd) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[0]);
		close(pfd[1]);
		execlp(cfg.adb, cfg.adb, "-s", dev_serial, "shell", remote, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	while (got + 1 < n && (r = read(pfd[0], out + got, n - 1 - got)) > 0)
		got += (size_t)r;
	out[got] = '\0';
	close(pfd[0]);
	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int cli_poll_state(int *wifi, int *usb)
{
	char cmd[1024], out[2048];
	status_cmd(cmd, sizeof cmd);
	if (run_adb_shell(cmd, out, sizeof out) < 0)
		return -1;
	*wifi = kv_flag(out, "WIFI");
	*usb = kv_flag(out, "USB");
	adbw_update(out);
	return (*wifi < 0 && *usb < 0) ? -1 : 0;
}

static int cmd_status(void)
{
	int w, u;
	if (cli_find_device() < 0) {
		printf("absent\n");
		return 2;
	}
	if (cli_poll_state(&w, &u) < 0) {
		printf("unknown\n");
		return 3;
	}
	printf("wifi=%s usb=%s", onoff(w), onoff(u));
	if (adbw_port > 0) {
		char addr[80];
		adbw_addr(addr, sizeof addr);
		printf(" adb=%s", *adbw_ip ? addr : "on");
	} else if (adbw_port == 0) {
		printf(" adb=off");
	}
	printf("\n");
	return 0;
}

/* Put `text` on CLIPBOARD and PRIMARY via xclip, which keeps serving it after
 * we exit. Returns 0 if both took it. */
static int clip_xclip(const char *text)
{
	static const char *sel[] = { "clipboard", "primary" };
	char cmd[128];
	int i, rc = 0;

	if (!getenv("DISPLAY"))
		return -1;
	for (i = 0; i < 2; i++) {
		FILE *f;
		snprintf(cmd, sizeof cmd, "xclip -selection %s -i >/dev/null 2>&1", sel[i]);
		f = popen(cmd, "w");
		if (!f)
			return -1;
		fputs(text, f);
		if (pclose(f) != 0)
			rc = -1;
	}
	return rc;
}

/* --adb-wifi: want 1 on, 0 off, -1 toggle. Prints the address to connect to. */
static int cmd_adbw(int want)
{
	char port[8], *args[3], out[1024], addr[80];
	int w, u, tries, pfd[2], st = 0;
	pid_t pid;
	ssize_t r;
	size_t got = 0;

	if (cli_find_device() < 0) {
		fprintf(stderr, "no phone connected over USB\n");
		return 2;
	}
	if (cli_poll_state(&w, &u) < 0 || adbw_port < 0) {
		fprintf(stderr, "could not read adbd state\n");
		return 3;
	}
	if (want < 0)
		want = adbw_port > 0 ? 0 : 1;
	if ((adbw_port > 0) == want) {
		if (want) {
			char line[96];
			adbw_addr(addr, sizeof addr);
			printf("adb already on Wi-Fi: %s\n", addr);
			if (*adbw_ip) {
				snprintf(line, sizeof line, "adb connect %s", addr);
				printf("connect with:  %s%s\n", line,
				       clip_xclip(line) == 0 ? "   (copied to clipboard)" : "");
			}
		} else {
			printf("adb already USB-only\n");
		}
		return 0;
	}

	adbw_args(want, port, args);
	if (pipe(pfd) < 0)
		return 1;
	pid = fork();
	if (pid < 0)
		return 1;
	if (pid == 0) {
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[0]);
		close(pfd[1]);
		execlp(cfg.adb, cfg.adb, "-s", dev_serial, args[0], args[1], (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	while (got + 1 < sizeof out && (r = read(pfd[0], out + got, sizeof out - 1 - got)) > 0)
		got += (size_t)r;
	out[got] = '\0';
	close(pfd[0]);
	waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0 || strstr(out, "error")) {
		fprintf(stderr, "adb %s: %s", args[0], *out ? out : "failed\n");
		return 1;
	}

	/* adbd restarts: wait for the phone to come back and report the port. */
	for (tries = 0; tries < 15; tries++) {
		msleep(1000);
		if (cli_find_device() < 0 || cli_poll_state(&w, &u) < 0)
			continue;
		if ((adbw_port > 0) == want) {
			if (!want) {
				printf("adb USB-only\n");
			} else if (*adbw_ip) {
				char line[96];
				adbw_addr(addr, sizeof addr);
				snprintf(line, sizeof line, "adb connect %s", addr);
				printf("adb on Wi-Fi: %s\n", addr);
				printf("connect with:  %s%s\n", line,
				       clip_xclip(line) == 0 ? "   (copied to clipboard)" : "");
			} else {
				printf("adb listening on port %d, but the phone has no Wi-Fi "
				       "address\n", adbw_port);
			}
			return 0;
		}
	}
	fprintf(stderr, "adbd did not come back in the expected mode\n");
	return 1;
}

static int cmd_set(int ch, int want)   /* want -1 = toggle */
{
	char cmd[768], out[2048];
	int w, u, cur, tries;

	if (cli_find_device() < 0) {
		fprintf(stderr, "no phone connected over USB\n");
		return 2;
	}
	if (cli_poll_state(&w, &u) < 0) {
		fprintf(stderr, "could not read tethering state\n");
		return 3;
	}
	cur = ch == CH_WIFI ? w : u;
	if (want < 0)
		want = cur == 1 ? 0 : 1;
	if (cur == want) {
		printf("%s already %s\n", ch_name[ch], want ? "on" : "off");
		return 0;
	}
	cmd_for(ch, want, cmd, sizeof cmd);
	{
		char e[200];
		int rc = run_adb_shell(cmd, out, sizeof out);
		if (action_failed(out, rc, e, sizeof e)) {
			fprintf(stderr, "%s: %s\n", ch_name[ch], e);
			return 1;
		}
	}
	for (tries = 0; tries < 10; tries++) {
		msleep(700);
		if (cli_poll_state(&w, &u) == 0 && (ch == CH_WIFI ? w : u) == want) {
			printf("%s %s\n", ch_name[ch], want ? "on" : "off");
			return 0;
		}
	}
	fprintf(stderr, "%s: command accepted but state did not change\n", ch_name[ch]);
	return 1;
}

static int cmd_probe(void)
{
	char cmd[768], out[2048];
	int w, u, ch, tries, ok[CH_N] = { 0, 0 };

	if (cli_find_device() < 0) {
		fprintf(stderr, "no phone connected over USB (check `adb devices`)\n");
		return 2;
	}
	printf("device: %s\n", dev_serial);
	printf("Probing both channels; each is switched on and then back off.\n\n");

	for (ch = 0; ch < CH_N; ch++) {
		printf("  %-14s ", ch_label[ch]);
		fflush(stdout);
		if (cli_poll_state(&w, &u) < 0) {
			printf("cannot read state\n");
			continue;
		}
		if ((ch == CH_WIFI ? w : u) == 1) {
			printf("already on — works\n");
			ok[ch] = 1;
			continue;
		}
		cmd_for(ch, 1, cmd, sizeof cmd);
		{
			char e[200];
			int rc = run_adb_shell(cmd, out, sizeof out);
			if (action_failed(out, rc, e, sizeof e)) {
				printf("rejected: %s\n", e);
				continue;
			}
		}
		for (tries = 0; tries < 8; tries++) {
			msleep(700);
			if (cli_poll_state(&w, &u) == 0 && (ch == CH_WIFI ? w : u) == 1) {
				ok[ch] = 1;
				break;
			}
		}
		if (ok[ch]) {
			printf("works\n");
			cmd_for(ch, 0, cmd, sizeof cmd);
			run_adb_shell(cmd, out, sizeof out);
		} else {
			printf("no effect\n");
			cmd_for(ch, 0, cmd, sizeof cmd);
			run_adb_shell(cmd, out, sizeof out);
		}
	}

	printf("\n");
	if (!ok[CH_WIFI] && !ok[CH_USB]) {
		printf("Neither channel could be started.\n"
		       "Is the companion app installed and granted? Run companion/install.sh\n"
		       "with the phone attached; it also prints the phone's own refusal reason.\n"
		       "Config: %s\n", cfg_path);
		return 1;
	}
	if (ok[CH_USB] && !ok[CH_WIFI])
		printf("Only USB tethering works here — keep `primary = usb`.\n");
	else if (ok[CH_WIFI] && !ok[CH_USB])
		printf("Only the Wi-Fi hotspot works here — set `primary = wifi` in %s\n",
		       cfg_path);
	else
		printf("Both channels work.\n");
	return 0;
}

/* Visual states cycled by --demo. */
struct demo_frame { const char *serial; int wifi, usb, busy; const char *err; };
static const struct demo_frame demo_frames[] = {
	{ "",       -1, -1, -1, "" },              /* no phone */
	{ "DEMO123", 0,  0, -1, "" },              /* idle, both off */
	{ "DEMO123", 1,  0, -1, "" },              /* wifi hotspot on */
	{ "DEMO123", 0,  1, -1, "" },              /* usb tethering on */
	{ "DEMO123", 1,  1, -1, "" },              /* both on */
	{ "DEMO123", 0,  0, CH_USB, "" },          /* switching */
	{ "DEMO123", 0,  0, -1, "start-softap denied" },
};
#define DEMO_N ((int)(sizeof demo_frames / sizeof demo_frames[0]))

static int cmd_render(const char *path, int size)
{
	cairo_surface_t *s;
	cairo_t *cr;
	int i;

	s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size * DEMO_N, size);
	cr = cairo_create(s);
	cairo_set_source_rgb(cr, 0.17, 0.19, 0.22);      /* typical bar colour */
	cairo_paint(cr);
	for (i = 0; i < DEMO_N; i++) {
		const struct demo_frame *f = &demo_frames[i];
		strlcpy_(dev_serial, f->serial, sizeof dev_serial);
		strlcpy_(dev_phone, f->serial, sizeof dev_phone);
		dev_usb = 1;
		ch_on[CH_WIFI] = f->wifi;
		ch_on[CH_USB] = f->usb;
		busy_ch = f->busy;
		strlcpy_(last_err, f->err, sizeof last_err);
		cairo_save(cr);
		cairo_translate(cr, i * size, 0);
		draw_icon(cr, size);
		cairo_restore(cr);
	}
	cairo_destroy(cr);
	if (cairo_surface_write_to_png(s, path) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(s);
		fprintf(stderr, "could not write %s\n", path);
		return 1;
	}
	cairo_surface_destroy(s);
	printf("wrote %s (%d states at %dpx)\n", path, DEMO_N, size);
	return 0;
}

/* ----------------------------------------------------------------- main */

static void on_signal(int sig) { (void)sig; running = 0; }

static void usage(void)
{
	printf(
"tetherbar " VERSION " — tray control for an Android phone over adb (USB or Wi-Fi)\n"
"\n"
"Usage: tetherbar [options]\n"
"\n"
"  (no options)       run the tray icon\n"
"  --probe            test which channels this phone allows over adb\n"
"  --status           print \"wifi=X usb=Y\" (or absent/unknown) and exit\n"
"  --on   [wifi|usb]  switch a channel on and exit\n"
"  --off  [wifi|usb]  switch a channel off and exit\n"
"  --toggle [wifi|usb]  flip a channel and exit (good for an i3 keybinding)\n"
"  --adb-wifi [on|off|toggle]  adb over Wi-Fi (adb tcpip); prints ip:port\n"
"  --demo             cycle the icon through every state (no phone needed)\n"
"  --render F [PX]    write a PNG sheet of every icon state (default 22px)\n"
"  --config PATH      use an alternative config file\n"
"  -v, --verbose      log to stderr\n"
"  -V, --version      print version\n"
"  -h, --help         this text\n"
"\n"
"Without a channel argument, --on/--off/--toggle act on the `primary` channel\n"
"from the config file (default: usb).\n"
"\n"
"Tray icon: left click shows a status panel, middle click refreshes,\n"
"right click opens a menu with both channels and wireless debugging.\n");
}


int main(int argc, char **argv)
{
	int i, xfd, lock_fd;
	char lockpath[512];
	const char *rt;
	int mode_probe = 0, mode_status = 0, mode_want = -2, mode_ch = -1, demo = 0;
	int mode_adbw = -2;
	const char *render_path = NULL;
	int render_size = 22;
	long long demo_at = 0;
	int demo_i = 0;

	cfg_default_path();

	for (i = 1; i < argc; i++) {
		const char *a = argv[i];
		int is_set = !strcmp(a, "--on") || !strcmp(a, "--off") || !strcmp(a, "--toggle");
		if (!strcmp(a, "--config") && i + 1 < argc)
			strlcpy_(cfg_path, argv[++i], sizeof cfg_path);
		else if (!strcmp(a, "-v") || !strcmp(a, "--verbose"))
			verbose = 1;
		else if (!strcmp(a, "--probe"))
			mode_probe = 1;
		else if (!strcmp(a, "--status"))
			mode_status = 1;
		else if (!strcmp(a, "--demo"))
			demo = 1;
		else if (!strcmp(a, "--adb-wifi")) {
			mode_adbw = 1;
			if (i + 1 < argc && argv[i + 1][0] != '-') {
				const char *c = argv[++i];
				if (!strcmp(c, "on")) mode_adbw = 1;
				else if (!strcmp(c, "off")) mode_adbw = 0;
				else if (!strcmp(c, "toggle")) mode_adbw = -1;
				else die("unknown --adb-wifi argument: %s (use on, off or toggle)", c);
			}
		}
		else if (!strcmp(a, "--render") && i + 1 < argc) {
			render_path = argv[++i];
			if (i + 1 < argc && argv[i + 1][0] != '-')
				render_size = atoi(argv[++i]);
		}
		else if (is_set) {
			mode_want = !strcmp(a, "--on") ? 1 : !strcmp(a, "--off") ? 0 : -1;
			if (i + 1 < argc && argv[i + 1][0] != '-') {
				const char *c = argv[++i];
				if (!strcmp(c, "wifi")) mode_ch = CH_WIFI;
				else if (!strcmp(c, "usb")) mode_ch = CH_USB;
				else die("unknown channel: %s (use wifi or usb)", c);
			}
		} else if (!strcmp(a, "-V") || !strcmp(a, "--version")) {
			printf("tetherbar " VERSION "\n");
			return 0;
		} else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
			usage();
			return 0;
		} else {
			fprintf(stderr, "unknown option: %s\n", a);
			usage();
			return 64;
		}
	}

	cfg_load();
	if (mode_ch < 0)
		mode_ch = cfg.primary;

	if (render_path)
		return cmd_render(render_path, render_size > 0 ? render_size : 22);
	if (mode_probe)
		return cmd_probe();
	if (mode_status)
		return cmd_status();
	if (mode_adbw != -2)
		return cmd_adbw(mode_adbw);
	if (mode_want != -2)
		return cmd_set(mode_ch, mode_want);

	/* --- tray mode --- */
	tray_mode = 1;
	rt = getenv("XDG_RUNTIME_DIR");
	snprintf(lockpath, sizeof lockpath, "%s/tetherbar.lock",
		 rt && *rt ? rt : "/tmp");
	lock_fd = open(lockpath, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	if (lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) < 0)
		die("already running (lock %s)", lockpath);

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);

	dpy = XOpenDisplay(NULL);
	if (!dpy)
		die("cannot open display (is DISPLAY set?)");
	screen = DefaultScreen(dpy);
	root = RootWindow(dpy, screen);
	xfd = ConnectionNumber(dpy);
	fcntl(xfd, F_SETFD, FD_CLOEXEC);

	{
		char sel[64];
		snprintf(sel, sizeof sel, "_NET_SYSTEM_TRAY_S%d", screen);
		a_tray_sel = XInternAtom(dpy, sel, False);
	}
	a_tray_opcode = XInternAtom(dpy, "_NET_SYSTEM_TRAY_OPCODE", False);
	a_tray_visual = XInternAtom(dpy, "_NET_SYSTEM_TRAY_VISUAL", False);
	a_xembed_info = XInternAtom(dpy, "_XEMBED_INFO", False);
	a_manager = XInternAtom(dpy, "MANAGER", False);
	a_net_wm_wtype = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
	a_net_wm_wtype_dock = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);

	phones_load();
	nl_open();
	ar_trigger(1);

	/* MANAGER announcements arrive as ClientMessages on the root window. */
	XSelectInput(dpy, root, StructureNotifyMask);

	try_dock();
	if (win == None) {
		logmsg("no tray manager yet — waiting");
		redock_at = now_ms() + 2000;
	}

	while (running) {
		fd_set rfds;
		struct timeval tv;
		int maxfd = xfd;
		long long t = now_ms(), wait_ms = 60000, d;

		while (XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			handle_event(&ev);
		}
		if (!running)
			break;

		if (demo) {
			if (t >= demo_at) {
				const struct demo_frame *f = &demo_frames[demo_i % DEMO_N];
				strlcpy_(dev_serial, f->serial, sizeof dev_serial);
				strlcpy_(dev_phone, f->serial, sizeof dev_phone);
				dev_usb = 1;
				ch_on[CH_WIFI] = f->wifi;
				ch_on[CH_USB] = f->usb;
				busy_ch = f->busy;
				strlcpy_(last_err, f->err, sizeof last_err);
				demo_i++;
				demo_at = t + 1500;
				redraw();
			}
			d = demo_at - t;
			if (d < wait_ms) wait_ms = d;
		} else {
			adb_maybe_reconnect();
			if (err_expire())
				icon_refresh();
			pump();
			d = ar_tick();
			if (d < wait_ms) wait_ms = d;
		}
		if (*last_err) {
			d = err_until - t;
			if (d < wait_ms) wait_ms = d;
		}
		if (tip_close_at) {
			if (t >= tip_close_at)
				tip_hide();
			else if (tip_close_at - t < wait_ms)
				wait_ms = tip_close_at - t;
		}

		if (win == None && redock_at) {
			if (t >= redock_at) {
				try_dock();
				redock_at = win == None ? t + 3000 : 0;
			}
			d = redock_at ? redock_at - t : wait_ms;
			if (d < wait_ms) wait_ms = d;
		}
		if (job_running()) {
			d = job.deadline - t;
			if (d < wait_ms) wait_ms = d;
		} else if (*dev_serial && !demo) {
			d = next_poll_at - t;
			if (d < wait_ms) wait_ms = d;
		}
		if (adb_fd < 0 && !demo) {
			d = adb_retry_at - t;
			if (d < wait_ms) wait_ms = d;
		}
		if (wait_ms < 0)
			wait_ms = 0;

		FD_ZERO(&rfds);
		FD_SET(xfd, &rfds);
		if (adb_fd >= 0) {
			FD_SET(adb_fd, &rfds);
			if (adb_fd > maxfd) maxfd = adb_fd;
		}
		if (job_running() && job.fd >= 0) {
			FD_SET(job.fd, &rfds);
			if (job.fd > maxfd) maxfd = job.fd;
		}
		if (nl_fd >= 0) {
			FD_SET(nl_fd, &rfds);
			if (nl_fd > maxfd) maxfd = nl_fd;
		}
		tv.tv_sec = wait_ms / 1000;
		tv.tv_usec = (wait_ms % 1000) * 1000;
		XFlush(dpy);
		if (select(maxfd + 1, &rfds, NULL, NULL, &tv) < 0 && errno != EINTR)
			break;

		if (adb_fd >= 0 && FD_ISSET(adb_fd, &rfds))
			adb_pump_io();
		if (job_running() && job.fd >= 0 && FD_ISSET(job.fd, &rfds))
			job_pump_io();
		if (nl_fd >= 0 && FD_ISSET(nl_fd, &rfds))
			nl_pump();
		job_check_timeout();
	}

	menu_close();
	tip_hide();
	undock();
	if (job_running()) {
		kill(-job.pid, SIGKILL);
		waitpid(job.pid, NULL, 0);
	}
	if (aux.type != AUX_NONE) {
		kill(-aux.pid, SIGKILL);
		waitpid(aux.pid, NULL, 0);
	}
	adb_close();
	XCloseDisplay(dpy);
	return 0;
}
