/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * mfid.c - Open-source GPL telemetry, calibration, safety & watchdog daemon for Ubiquiti mFi
 *
 * Hardened against review findings:
 *  - Over-current checked FIRST (raw current + strip total) before any other read;
 *    latches tripped outlet OFF + locked until user explicitly unlocks
 *  - Asynchronous non-blocking ping watchdog (fork+execvp, waitpid WNOHANG, 5s timeout,
 *    cooldown suppression, trip cap, exit 127 config error check)
 *  - Crash/restart-safe power cycling (/var/run/mfid.cycling marker + clean-exit restore)
 *  - Monotonic clock timers (immune to NTP jumps) & hourly flash flush (60x less flash wear)
 *  - Power-on defaults applied once per boot after driver procfs appears
 *
 * mfid is the single owner of the hardware (see mfi_common.h). It publishes every reading
 * to the KV store and executes every change itself, received over MFI_SOCK.
 */

#define _POSIX_C_SOURCE 200809L

#include "mfi_common.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/select.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#define MFI_MAX_AMPS_HARD_MIN	1.0
#define MFI_MAX_AMPS_HARD_MAX	20.0
#define MFI_ENERGY_FLUSH_SEC	3600
#define MFI_WD_PING_TIMEOUT_SEC	5
#define MFI_WD_MAX_CONSEC_TRIPS	5
#define MFI_WD_CYCLE_MS		5000
#define MFI_USER_CYCLE_MS	2000
#define MFI_INTERVAL_MAX_SEC	30	/* over-current protection must keep running */

static volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_poke = 0;
static const char *g_proc_root = "/proc";
static const char *g_data_dir = "/etc/mfi/energy";
static const char *g_power_on_file = "/etc/mfi/outlet_defaults.conf";
static const char *g_relay_state_file = "/etc/mfi/outlet_state.dat";
static const char *g_boot_sentinel = "/var/run/mfid.boot_applied";
static const char *g_lock_file = "/etc/mfi/outlet_lock.dat";	/* N=1 locked, N=2 tripped */
static const char *g_cycle_marker = "/var/run/mfid.cycling";
static const char *g_led_dir = "/sys/class/leds";
static const char *g_locate_flag = "/var/run/mfi-locate";
static const char *g_wd_status_file = "/var/run/mfi-watchdog.status";
static const char *g_cache_json_file = MFI_KV_JSON;
static const char *g_cache_kv_file = MFI_KV_FILE;
static const char *g_sock_path = MFI_SOCK;
static const char *g_sys_cache_file = "/var/run/mfi-sys.kv";

static int g_interval_sec = 2;
static double g_max_amps = 16.0;
static bool g_led_enabled = true;

/* Ping watchdog configuration */
static bool g_wd_enabled = false;
static char g_wd_target[128] = "";
static int g_wd_outlet = 1;
static int g_wd_interval = 30;
static int g_wd_fails = 3;
static int g_wd_cooldown = 300;
static int g_wd_grace = 120;

/* Power cycles in progress (user request or watchdog): outlet is OFF until until_ms */
static struct {
	bool active;
	uint64_t until_ms;
} g_cycle[MFI_MAX_OUTLETS];

/* Outlet was shut off by over-current protection and not unlocked since */
static bool g_tripped[MFI_MAX_OUTLETS];

/* Monthly energy: value on flash plus pulses not flushed yet */
static char g_month[16];
static double g_month_wh[MFI_MAX_OUTLETS];
static double g_pending_wh[MFI_MAX_OUTLETS];

static sigset_t g_orig_mask;

static void on_signal(int sig)
{
	if (sig == SIGUSR1)
		g_poke = 1;
	else
		g_running = 0;
}

static uint64_t mono_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec;
}

static uint64_t sys_uptime_sec(void)
{
	FILE *fp = fopen("/proc/uptime", "r");
	double up = 0.0;

	if (fp) {
		if (fscanf(fp, "%lf", &up) != 1)
			up = 0.0;
		fclose(fp);
	}
	return up > 0.0 ? (uint64_t)up : 0ULL;
}

static bool valid_wd_target(const char *s)
{
	size_t i, len;

	if (!s || !s[0] || s[0] == '-')
		return false;
	len = strlen(s);
	if (len > 120)
		return false;
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		if (!(isalnum(c) || c == '.' || c == '-' || c == ':' || c == '_'))
			return false;
	}
	return true;
}

static void fprint_json_esc(FILE *fp, const char *s)
{
	const unsigned char *u = (const unsigned char *)(s ? s : "");

	fputc('"', fp);
	while (*u) {
		if (*u == '"' || *u == '\\')
			fprintf(fp, "\\%c", *u);
		else if (*u >= 0x20 && *u < 0x7f)
			fputc(*u, fp);
		u++;
	}
	fputc('"', fp);
}

static void apply_led_stealth(void)
{
	char path[320];

	if (access(g_locate_flag, F_OK) == 0)
		return;

	snprintf(path, sizeof(path), "%s/blue:status/trigger", g_led_dir);
	mfi_write_str(path, "none\n");
	snprintf(path, sizeof(path), "%s/blue:status/brightness", g_led_dir);
	mfi_write_str(path, g_led_enabled ? "1\n" : "0\n");

	snprintf(path, sizeof(path), "%s/amber:status/trigger", g_led_dir);
	mfi_write_str(path, "none\n");
	snprintf(path, sizeof(path), "%s/amber:status/brightness", g_led_dir);
	mfi_write_str(path, "0\n");
}

/* --- Outlet primitives (the only code that writes relays and locks) --- */

static int outlet_read(const char *attr, int port, int *val)
{
	char path[320];

	snprintf(path, sizeof(path), "%s/power/%s%d", g_proc_root, attr, port);
	return mfi_read_int(path, val);
}

static int outlet_write(const char *attr, int port, const char *val)
{
	char path[320];

	snprintf(path, sizeof(path), "%s/power/%s%d", g_proc_root, attr, port);
	if (access(path, W_OK) != 0)
		return -ENOENT;
	return mfi_write_str(path, val);
}

static void save_cycle_marker(void)
{
	char buf[64] = "";
	size_t len = 0;
	int i;

	for (i = 0; i < MFI_MAX_OUTLETS; i++)
		if (g_cycle[i].active)
			len += (size_t)snprintf(buf + len, sizeof(buf) - len, "%d\n", i + 1);
	if (len)
		mfi_write_str(g_cycle_marker, buf);
	else
		unlink(g_cycle_marker);
}

static int cycle_start(int port, unsigned int off_ms)
{
	int rc;

	/* Marker first: if we crash while the outlet is OFF, the next start turns it back ON */
	g_cycle[port - 1].active = true;
	g_cycle[port - 1].until_ms = mfi_mono_ms() + off_ms;
	save_cycle_marker();
	rc = outlet_write("relay", port, "0\n");
	if (rc) {
		g_cycle[port - 1].active = false;
		save_cycle_marker();
	}
	return rc;
}

static void cycle_cancel(int port)
{
	if (!g_cycle[port - 1].active)
		return;
	g_cycle[port - 1].active = false;
	save_cycle_marker();
}

static void cycle_finish(int port)
{
	if (!g_cycle[port - 1].active)
		return;
	if (outlet_write("relay", port, "1\n") != 0)
		fprintf(stderr, "mfid: could not turn outlet %d back ON after power cycle\n", port);
	cycle_cancel(port);
}

/* Returns true if a cycle ended, so the KV store needs a refresh */
static bool tick_cycles(uint64_t now)
{
	bool changed = false;
	int i;

	for (i = 0; i < MFI_MAX_OUTLETS; i++) {
		if (g_cycle[i].active && now >= g_cycle[i].until_ms) {
			cycle_finish(i + 1);
			changed = true;
		}
	}
	return changed;
}

static void recover_interrupted_cycle(void)
{
	FILE *fp = fopen(g_cycle_marker, "r");
	int outlet;

	if (!fp)
		return;
	while (fscanf(fp, "%d", &outlet) == 1) {
		if (outlet < 1 || outlet > MFI_MAX_OUTLETS)
			continue;
		fprintf(stderr, "mfid: recovering outlet %d left OFF by interrupted cycle\n", outlet);
		outlet_write("relay", outlet, "1\n");
	}
	fclose(fp);
	unlink(g_cycle_marker);
}

static void load_kv_states(const char *filepath, int states[MFI_MAX_OUTLETS])
{
	FILE *fp = fopen(filepath, "r");
	char line[64];

	if (!fp)
		return;
	while (fgets(line, sizeof(line), fp)) {
		int idx = 0, val = 0;
		if (sscanf(line, "%d=%d", &idx, &val) == 2 &&
		    idx >= 1 && idx <= MFI_MAX_OUTLETS) {
			states[idx - 1] = val ? 1 : 0;
		}
	}
	fclose(fp);
}

static void save_relay_states(const int states[MFI_MAX_OUTLETS], int count)
{
	char tmp_path[300];
	FILE *fp;
	int i;

	if (count <= 0)
		return;

	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_relay_state_file);
	fp = fopen(tmp_path, "w");
	if (!fp)
		return;
	for (i = 0; i < count && i < MFI_MAX_OUTLETS; i++) {
		if (states[i] >= 0)
			fprintf(fp, "%d=%d\n", i + 1, states[i] ? 1 : 0);
	}
	if (fclose(fp) == 0)
		rename(tmp_path, g_relay_state_file);
}

/*
 * Locks survive a reboot: an outlet that tripped on over-current, or that the user locked,
 * must not come back ON just because the strip restarted. Written only when a lock changes.
 */
static void save_lock_states(void)
{
	char tmp_path[300];
	FILE *fp;
	int i, locked;

	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_lock_file);
	fp = fopen(tmp_path, "w");
	if (!fp)
		return;
	for (i = 0; i < MFI_MAX_OUTLETS; i++) {
		locked = 0;
		if (g_tripped[i])
			fprintf(fp, "%d=2\n", i + 1);
		else if (outlet_read("lock", i + 1, &locked) == 0 && locked)
			fprintf(fp, "%d=1\n", i + 1);
	}
	if (fclose(fp) == 0)
		rename(tmp_path, g_lock_file);
}

static void load_lock_states(bool latch_hardware)
{
	FILE *fp = fopen(g_lock_file, "r");
	char line[64];

	if (!fp)
		return;
	while (fgets(line, sizeof(line), fp)) {
		int idx = 0, val = 0;

		if (sscanf(line, "%d=%d", &idx, &val) != 2 || idx < 1 || idx > MFI_MAX_OUTLETS || val < 1)
			continue;
		if (val == 2)
			g_tripped[idx - 1] = true;
		if (latch_hardware) {
			if (val == 2) {		/* tripped: OFF first, then lock */
				outlet_write("lock", idx, "0\n");
				outlet_write("relay", idx, "0\n");
			}
			outlet_write("lock", idx, "1\n");
			fprintf(stderr, "mfid: outlet %d is %s from before the restart\n", idx,
				val == 2 ? "tripped and locked" : "locked");
		}
	}
	fclose(fp);
}

static void apply_power_on_defaults_once(void)
{
	FILE *fp;
	char line[64], path[512];
	int last_states[MFI_MAX_OUTLETS];
	int i;

	if (access(g_boot_sentinel, F_OK) == 0)
		return;

	/* Wait until power driver procfs is actually mounted before stamping sentinel */
	snprintf(path, sizeof(path), "%s/power/relay1", g_proc_root);
	if (access(path, R_OK) != 0)
		return;

	mfi_write_str(g_boot_sentinel, "1\n");
	load_lock_states(true);		/* before any power-on default can switch an outlet ON */

	for (i = 0; i < MFI_MAX_OUTLETS; i++)
		last_states[i] = 0;
	load_kv_states(g_relay_state_file, last_states);

	fp = fopen(g_power_on_file, "r");
	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp)) {
		int idx = 0;
		char mode[16] = "";
		int target = -1;

		if (sscanf(line, "%d=%15s", &idx, mode) != 2)
			continue;
		if (idx < 1 || idx > MFI_MAX_OUTLETS)
			continue;
		if (strcmp(mode, "on") == 0)
			target = 1;
		else if (strcmp(mode, "off") == 0)
			target = 0;
		else if (strcmp(mode, "last") == 0)
			target = last_states[idx - 1];

		if (target >= 0) {
			int locked = 0;

			/* A locked or tripped outlet keeps its state, whatever the default says */
			if (outlet_read("lock", idx, &locked) == 0 && locked)
				continue;
			snprintf(path, sizeof(path), "%s/power/relay%d", g_proc_root, idx);
			if (access(path, W_OK) == 0)
				mfi_write_str(path, target ? "1\n" : "0\n");
		}
	}
	fclose(fp);
}

static void month_file(char *path, size_t sz, int port)
{
	snprintf(path, sz, "%s/%s-port%d.wh", g_data_dir, g_month, port);
}

static int flush_energy(int port)
{
	char path[400], tmp_path[410], buf[64];
	double total = g_month_wh[port - 1] + g_pending_wh[port - 1];

	if (g_pending_wh[port - 1] <= 0.0 || !g_month[0])
		return 0;
	mkdir(g_data_dir, 0755);
	month_file(path, sizeof(path), port);
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
	snprintf(buf, sizeof(buf), "%.4f\n", total);
	if (mfi_write_str(tmp_path, buf) != 0 || rename(tmp_path, path) != 0)
		return -1;
	g_month_wh[port - 1] = total;
	g_pending_wh[port - 1] = 0.0;
	return 0;
}

/* Switch to the current calendar month (UTC), closing the previous one first */
static void roll_month(void)
{
	char ym[16], path[400];
	time_t now = time(NULL);
	struct tm tm_now;
	int i;

	gmtime_r(&now, &tm_now);
	strftime(ym, sizeof(ym), "%Y-%m", &tm_now);
	if (!strcmp(ym, g_month))
		return;
	for (i = 1; i <= MFI_MAX_OUTLETS; i++)
		(void)flush_energy(i);
	snprintf(g_month, sizeof(g_month), "%s", ym);
	for (i = 1; i <= MFI_MAX_OUTLETS; i++) {
		g_month_wh[i - 1] = 0.0;
		month_file(path, sizeof(path), i);
		mfi_read_double(path, &g_month_wh[i - 1]);
	}
}

static void emergency_shutoff(int port, double amps, const char *reason)
{
	fprintf(stderr, "mfid: outlet %d %s (%.2f A > %.2f A), forcing latched shutoff\n",
		port, reason, amps, g_max_amps);
	/* A pending power cycle must never turn a tripped outlet back ON */
	cycle_cancel(port);
	/* Bypass lock to turn OFF, then latch lock=1 so remote/cron cannot re-energize blindly */
	outlet_write("lock", port, "0\n");
	if (outlet_write("relay", port, "0\n") != 0)
		fprintf(stderr, "mfid: CRITICAL: outlet %d did not accept OFF, retrying next poll\n", port);
	outlet_write("lock", port, "1\n");
	if (!g_tripped[port - 1]) {
		g_tripped[port - 1] = true;
		save_lock_states();
	}
}

/* Non-blocking async ping launcher (no shell, zero injection risk) */
static pid_t start_ping_async(const char *target)
{
	pid_t pid;

	if (!valid_wd_target(target))
		return -1;

	pid = fork();
	if (pid == 0) {
		int nullfd = open("/dev/null", O_RDWR);
		char *argv_ping[7];

		sigprocmask(SIG_SETMASK, &g_orig_mask, NULL);

		if (nullfd >= 0) {
			dup2(nullfd, STDIN_FILENO);
			dup2(nullfd, STDOUT_FILENO);
			dup2(nullfd, STDERR_FILENO);
			if (nullfd > 2)
				close(nullfd);
		}
		argv_ping[0] = "ping";
		argv_ping[1] = "-c";
		argv_ping[2] = "1";
		argv_ping[3] = "-W";
		argv_ping[4] = "3";
		argv_ping[5] = (char *)target;
		argv_ping[6] = NULL;
		execvp("ping", argv_ping);
		_exit(127);
	}
	return pid;
}

struct wd_state {
	int consecutive_fails;
	uint32_t trip_count;
	uint32_t consec_trips;
	uint64_t last_ping_mono;
	uint64_t last_trip_mono;
	time_t last_ok_epoch;
	time_t last_trip_epoch;
	pid_t ping_pid;
	uint64_t ping_start_mono;
	bool cycling;
};

static void write_wd_status(const struct wd_state *wd, const char *state_str)
{
	char tmp_path[300];
	FILE *fp;

	if (!g_wd_status_file[0])
		return;
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_wd_status_file);
	fp = fopen(tmp_path, "w");
	if (!fp)
		return;

	fprintf(fp, "{\"enabled\":%s,\"target\":", g_wd_enabled ? "true" : "false");
	fprint_json_esc(fp, g_wd_target);
	fprintf(fp,
		",\"outlet\":%d,\"interval\":%d,\"max_fails\":%d,\"cooldown\":%d,"
		"\"state\":\"%s\",\"consecutive_fails\":%d,\"trip_count\":%u,"
		"\"last_ok\":%lu,\"last_trip\":%lu}\n",
		g_wd_outlet, g_wd_interval, g_wd_fails, g_wd_cooldown,
		state_str, wd->consecutive_fails, wd->trip_count,
		(unsigned long)wd->last_ok_epoch, (unsigned long)wd->last_trip_epoch);

	if (fclose(fp) == 0)
		rename(tmp_path, g_wd_status_file);
}

static void handle_ping_result(struct wd_state *wd, int status, uint64_t now)
{
	int cur_relay = 0, cur_lock = 0;

	if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
		wd->consecutive_fails = 0;
		wd->consec_trips = 0;
		wd->last_ok_epoch = time(NULL);
		write_wd_status(wd, "ok");
		return;
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
		fprintf(stderr, "mfid: watchdog ping binary missing (rc=127), not tripping\n");
		write_wd_status(wd, "config_err");
		return;
	}

	/* Ignore failures during cooldown so slow-booting routers aren't double-tripped */
	if (wd->last_trip_mono != 0 && (now - wd->last_trip_mono) < (uint64_t)g_wd_cooldown) {
		write_wd_status(wd, "cooldown");
		return;
	}

	/* Cap consecutive trips without recovery so an ISP outage doesn't cycle forever */
	if (wd->consec_trips >= MFI_WD_MAX_CONSEC_TRIPS) {
		write_wd_status(wd, "capped");
		return;
	}

	wd->consecutive_fails++;
	fprintf(stderr, "mfid: watchdog ping %s failed (%d/%d)\n",
		g_wd_target, wd->consecutive_fails, g_wd_fails);

	if (wd->consecutive_fails >= g_wd_fails) {
		/* Never energize an outlet the user intentionally switched OFF */
		if (outlet_read("relay", g_wd_outlet, &cur_relay) == 0 && cur_relay == 0) {
			wd->consecutive_fails = 0;
			write_wd_status(wd, "outlet_off");
			return;
		}
		if (outlet_read("lock", g_wd_outlet, &cur_lock) == 0 && cur_lock) {
			wd->consecutive_fails = 0;
			write_wd_status(wd, "outlet_locked");
			return;
		}
		fprintf(stderr, "mfid: watchdog tripping outlet %d (OFF 5s -> ON)\n",
			g_wd_outlet);
		if (cycle_start(g_wd_outlet, MFI_WD_CYCLE_MS) != 0) {
			write_wd_status(wd, "hw_error");
			return;
		}
		wd->cycling = true;
		wd->consecutive_fails = 0;
		wd->trip_count++;
		wd->consec_trips++;
		wd->last_trip_mono = now;
		wd->last_trip_epoch = time(NULL);
		write_wd_status(wd, "cycling");
		return;
	}

	write_wd_status(wd, "failing");
}

static void tick_watchdog(struct wd_state *wd, bool sync_once)
{
	uint64_t now = mono_sec();

	if (!g_wd_enabled || !valid_wd_target(g_wd_target)) {
		write_wd_status(wd, "disabled");
		return;
	}

	/* The main loop ends the power cycle; only report the transition here */
	if (wd->cycling) {
		if (!g_cycle[g_wd_outlet - 1].active) {
			wd->cycling = false;
			write_wd_status(wd, "cooldown");
		}
		return;
	}

	/* Reap or time out an in-flight async ping */
	if (wd->ping_pid > 0) {
		int st = 0;
		pid_t r = waitpid(wd->ping_pid, &st, sync_once ? 0 : WNOHANG);
		if (r == wd->ping_pid) {
			wd->ping_pid = -1;
			handle_ping_result(wd, st, now);
			return;
		}
		if (r == 0 && (now - wd->ping_start_mono) >= MFI_WD_PING_TIMEOUT_SEC) {
			kill(wd->ping_pid, SIGKILL);
			waitpid(wd->ping_pid, &st, 0);
			wd->ping_pid = -1;
			handle_ping_result(wd, 1 << 8, now);
			return;
		}
		return;
	}

	/* Boot grace period */
	if (g_wd_grace > 0 && sys_uptime_sec() < (uint64_t)g_wd_grace) {
		write_wd_status(wd, "grace");
		return;
	}

	if (wd->last_ping_mono != 0 && (now - wd->last_ping_mono) < (uint64_t)g_wd_interval)
		return;

	wd->last_ping_mono = now;
	wd->ping_pid = start_ping_async(g_wd_target);
	wd->ping_start_mono = now;

	if (sync_once && wd->ping_pid > 0) {
		int st = 0;
		while (waitpid(wd->ping_pid, &st, 0) < 0 && errno == EINTR)
			;
		wd->ping_pid = -1;
		handle_ping_result(wd, st, now);
	}
}

struct cached_outlet {
	bool present;
	int relay;
	int enabled;
	int locked;
	double voltage;
	double current;
	double power;
	double pf;
	double energy_wh;
	int dim_level;
	char dim_mode[16];
};

static const char *const g_m2m_outputs[MFI_MAX_DIGITAL_OUT] = {
	"output11", "output21", "output12", "output22",
	"output13", "outputpower1", "outputpower2", "outputpower3"
};
static const char *const g_m2m_inputs[MFI_MAX_DIGITAL_IN] = {
	"input11", "input21", "input12", "input22", "input13"
};

/* mPort / mPort Serial readings */
struct cached_io {
	int n_analog;
	struct { double volts; int gain, rate; } ai[MFI_MAX_ANALOG];
	bool has_mport;
	int out_volts[MFI_MAX_DIGITAL_OUT];
	int in_state[MFI_MAX_DIGITAL_IN], in_count[MFI_MAX_DIGITAL_IN];
	bool has_serial;
	char serial_mode[16], serial_term[16];
};

static void read_io(struct cached_io *io)
{
	char path[320];
	int i;

	memset(io, 0, sizeof(*io));
	for (i = 1; i <= MFI_MAX_ANALOG; i++) {
		snprintf(path, sizeof(path), "%s/analog/ai%d", g_proc_root, i);
		if (mfi_read_double(path, &io->ai[i - 1].volts) != 0)
			break;
		io->ai[i - 1].gain = 1;
		io->ai[i - 1].rate = 16;
		snprintf(path, sizeof(path), "%s/analog/gain%d", g_proc_root, i);
		mfi_read_int(path, &io->ai[i - 1].gain);
		snprintf(path, sizeof(path), "%s/analog/rate%d", g_proc_root, i);
		mfi_read_int(path, &io->ai[i - 1].rate);
		io->n_analog = i;
	}
	snprintf(path, sizeof(path), "%s/gpio/sr_val", g_proc_root);
	io->has_mport = (access(path, R_OK) == 0);
	for (i = 0; io->has_mport && i < MFI_MAX_DIGITAL_OUT; i++) {
		snprintf(path, sizeof(path), "%s/gpio/%s", g_proc_root, g_m2m_outputs[i]);
		mfi_read_int(path, &io->out_volts[i]);
	}
	for (i = 0; io->has_mport && i < MFI_MAX_DIGITAL_IN; i++) {
		snprintf(path, sizeof(path), "%s/gpio/%s", g_proc_root, g_m2m_inputs[i]);
		mfi_read_int(path, &io->in_state[i]);
		snprintf(path, sizeof(path), "%s/gpio/counter%d", g_proc_root, i + 1);
		mfi_read_int(path, &io->in_count[i]);
	}
	snprintf(path, sizeof(path), "%s/gpio/m2s_uartModePort", g_proc_root);
	io->has_serial = (mfi_read_str(path, io->serial_mode, sizeof(io->serial_mode)) == 0);
	if (io->has_serial) {
		snprintf(path, sizeof(path), "%s/gpio/m2s_termination", g_proc_root);
		if (mfi_read_str(path, io->serial_term, sizeof(io->serial_term)) != 0)
			snprintf(io->serial_term, sizeof(io->serial_term), "false");
	}
}

static void write_shared_caches(const struct cached_outlet co[MFI_MAX_OUTLETS], int n_out,
				const struct cached_io *io)
{
	char model[128] = "Ubiquiti mFi (OpenWrt GPL)";
	char hostname[64] = "OpenWrt";
	unsigned long long up_ms = mfi_mono_ms();
	char tmp_path[300];
	FILE *fp;
	time_t now = time(NULL);
	double tot_pwr = 0.0, tot_cur = 0.0;
	int i, first = 1;

	mfi_read_str("/tmp/sysinfo/model", model, sizeof(model));
	mfi_read_str("/proc/sys/kernel/hostname", hostname, sizeof(hostname));

	/* 1. Pre-rendered JSON for the Web UI / REST API (mfi-ctl adds status and age) */
	if (g_cache_json_file[0]) {
		snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_cache_json_file);
		fp = fopen(tmp_path, "w");
		if (fp) {
			fprintf(fp, "{\"model\":");
			fprint_json_esc(fp, model);
			fprintf(fp, ",\"hostname\":");
			fprint_json_esc(fp, hostname);
			fprintf(fp, ",\"updated\":%lu,\"uptime_ms\":%llu,\"interval\":%d,\"sensors\":[",
				(unsigned long)now, up_ms, g_interval_sec);
			for (i = 0; i < n_out && i < MFI_MAX_OUTLETS; i++) {
				if (!co[i].present)
					continue;
				fprintf(fp, "%s{\"port\":%d,\"output\":%d,\"relay\":%d,\"enabled\":%d,"
					"\"lock\":%d,\"voltage\":%.3f,\"current\":%.4f,"
					"\"power\":%.3f,\"powerfactor\":%.4f,\"energy\":%.3f,"
					"\"monthly_wh\":%.3f,\"tripped\":%s,\"cycling\":%s",
					first ? "" : ",", i + 1, co[i].relay, co[i].relay,
					co[i].enabled, co[i].locked,
					co[i].voltage, co[i].current, co[i].power,
					co[i].pf, co[i].energy_wh,
					g_month_wh[i] + g_pending_wh[i],
					g_tripped[i] ? "true" : "false",
					g_cycle[i].active ? "true" : "false");
				if (co[i].dim_level >= 0) {
					fprintf(fp, ",\"dimmer_level\":%d,\"dimmer_mode\":",
						co[i].dim_level);
					fprint_json_esc(fp, co[i].dim_mode[0] ? co[i].dim_mode : "switch");
				}
				fputc('}', fp);
				first = 0;
				tot_pwr += co[i].power;
				tot_cur += co[i].current;
			}
			fputc(']', fp);
			for (i = 0; i < io->n_analog; i++)
				fprintf(fp, "%s{\"ch\":%d,\"volts\":%.6f,\"gain\":%d,\"rate\":%d}%s",
					i ? "," : ",\"analog\":[", i + 1, io->ai[i].volts,
					io->ai[i].gain, io->ai[i].rate, i + 1 == io->n_analog ? "]" : "");
			for (i = 0; io->has_mport && i < MFI_MAX_DIGITAL_OUT; i++)
				fprintf(fp, "%s\"%s\":%d", i ? "," : ",\"mport_outputs\":{",
					g_m2m_outputs[i], io->out_volts[i]);
			for (i = 0; io->has_mport && i < MFI_MAX_DIGITAL_IN; i++)
				fprintf(fp, "%s\"%s\":{\"state\":%d,\"counter\":%d}%s",
					i ? "," : "},\"mport_inputs\":{", g_m2m_inputs[i],
					io->in_state[i], io->in_count[i],
					i + 1 == MFI_MAX_DIGITAL_IN ? "}" : "");
			if (io->has_serial)
				fprintf(fp, ",\"serial\":{\"mode\":\"%s\",\"termination\":\"%s\"}",
					io->serial_mode, io->serial_term);
			fprintf(fp, "}\n");
			if (fclose(fp) == 0)
				rename(tmp_path, g_cache_json_file);
		}
	}

	/* 2. Atomic shared KV cache for mfi-mcalite (UniFi) & local scripts */
	if (g_cache_kv_file[0]) {
		snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_cache_kv_file);
		fp = fopen(tmp_path, "w");
		if (fp) {
			fprintf(fp, "updated=%lu\nuptime_ms=%llu\ninterval=%d\ncount=%d\n"
				"total.power=%.3f\ntotal.current=%.4f\n",
				(unsigned long)now, up_ms, g_interval_sec, n_out, tot_pwr, tot_cur);
			for (i = 0; i < n_out && i < MFI_MAX_OUTLETS; i++) {
				if (!co[i].present)
					continue;
				fprintf(fp,
					"outlet.%d.relay=%d\n"
					"outlet.%d.lock=%d\n"
					"outlet.%d.voltage=%.3f\n"
					"outlet.%d.current=%.4f\n"
					"outlet.%d.power=%.3f\n"
					"outlet.%d.pf=%.4f\n"
					"outlet.%d.energy=%.3f\n"
					"outlet.%d.monthly_wh=%.4f\n"
					"outlet.%d.tripped=%d\n",
					i + 1, co[i].relay,
					i + 1, co[i].locked,
					i + 1, co[i].voltage,
					i + 1, co[i].current,
					i + 1, co[i].power,
					i + 1, co[i].pf,
					i + 1, co[i].energy_wh,
					i + 1, g_month_wh[i] + g_pending_wh[i],
					i + 1, g_tripped[i] ? 1 : 0);
			}
			for (i = 0; i < io->n_analog; i++)
				fprintf(fp, "analog.%d.volts=%.6f\n", i + 1, io->ai[i].volts);
			for (i = 0; io->has_mport && i < MFI_MAX_DIGITAL_OUT; i++)
				fprintf(fp, "mport.%s=%d\n", g_m2m_outputs[i], io->out_volts[i]);
			for (i = 0; io->has_mport && i < MFI_MAX_DIGITAL_IN; i++)
				fprintf(fp, "mport.%s=%d\nmport.%s.counter=%d\n", g_m2m_inputs[i],
					io->in_state[i], g_m2m_inputs[i], io->in_count[i]);
			if (io->has_serial)
				fprintf(fp, "serial.mode=%s\nserial.termination=%s\n",
					io->serial_mode, io->serial_term);
			if (fclose(fp) == 0)
				rename(tmp_path, g_cache_kv_file);
		}
	}

	/* 3. Atomic shared System Health KV cache (0 forks, <1ms C reads) */
	if (g_sys_cache_file[0]) {
		char board[64] = "unknown", load[48] = "0 0 0";
		char ic_ver[512] = "", line[128];	/* 8 outlets x 43 chars */
		unsigned long mem_tot = 0, mem_avail = 0;
		int spi_err = 0;
		FILE *sfp;
		size_t ic_len = 0;

		mfi_read_str("/tmp/sysinfo/board_name", board, sizeof(board));
		if ((sfp = fopen("/proc/loadavg", "r")) != NULL) {
			char a[16] = "0", b[16] = "0", c[16] = "0";
			if (fscanf(sfp, "%15s %15s %15s", a, b, c) == 3)
				snprintf(load, sizeof(load), "%s %s %s", a, b, c);
			fclose(sfp);
		}
		if ((sfp = fopen("/proc/meminfo", "r")) != NULL) {
			while (fgets(line, sizeof(line), sfp)) {
				unsigned long v = 0;
				if (sscanf(line, "MemTotal: %lu kB", &v) == 1)
					mem_tot = v;
				else if (sscanf(line, "MemAvailable: %lu kB", &v) == 1)
					mem_avail = v;
			}
			fclose(sfp);
		}
		snprintf(tmp_path, sizeof(tmp_path), "%s/power/spi_err_counter", g_proc_root);
		mfi_read_int(tmp_path, &spi_err);
		snprintf(tmp_path, sizeof(tmp_path), "%s/power/meter_ic_ver", g_proc_root);
		if ((sfp = fopen(tmp_path, "r")) != NULL) {
			while (fgets(line, sizeof(line), sfp) && ic_len + 4 < sizeof(ic_ver)) {
				size_t l = strlen(line);
				while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r'))
					line[--l] = '\0';
				if (!l)
					continue;
				ic_len += (size_t)snprintf(ic_ver + ic_len, sizeof(ic_ver) - ic_len,
							   "%s%s", ic_len ? " | " : "", line);
			}
			fclose(sfp);
		}

		snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_sys_cache_file);
		fp = fopen(tmp_path, "w");
		if (fp) {
			fprintf(fp,
				"updated=%lu\n"
				"hostname=%s\n"
				"model=%s\n"
				"board=%s\n"
				"uptime_sec=%llu\n"
				"load=%s\n"
				"mem_total_kb=%lu\n"
				"mem_avail_kb=%lu\n"
				"spi_err_counter=%d\n"
				"meter_ic_ver=%s\n",
				(unsigned long)now, hostname, model, board,
				(unsigned long long)sys_uptime_sec(),
				load, mem_tot, mem_avail, spi_err, ic_ver);
			if (fclose(fp) == 0)
				rename(tmp_path, g_sys_cache_file);
		}
	}
}

struct poll_state {
	uint64_t prev_cf[MFI_MAX_OUTLETS];
	bool have_prev[MFI_MAX_OUTLETS];
	int last_relay[MFI_MAX_OUTLETS];	/* as saved on flash */
};

/* Read all hardware once, run over-current protection, publish the KV store */
static void poll_once(struct poll_state *ps, bool flush_now)
{
	char path[512];
	int i, max_outlet = 0;
	bool relay_changed = false;
	double total_amps = 0.0;
	double max_outlet_amps = 0.0;
	int max_amps_port = 0;
	struct cached_outlet co[MFI_MAX_OUTLETS];
	struct cached_io io;

	roll_month();
	memset(co, 0, sizeof(co));
	for (i = 0; i < MFI_MAX_OUTLETS; i++) {
		co[i].enabled = 1;
		co[i].dim_level = -1;
	}

	for (i = 1; i <= MFI_MAX_OUTLETS; i++) {
		uint64_t rv = 0, ri = 0, rp = 0, cf = 0;
		int cur_relay = -1, cur_en = 1, cur_lock = 0, cur_dim = -1;
		double raw_amps;
		struct mfi_power_metrics m;
		bool cf_ok;

		snprintf(path, sizeof(path), "%s/power/relay%d", g_proc_root, i);
		if (mfi_read_int(path, &cur_relay) == 0) {
			cur_relay = cur_relay ? 1 : 0;
			max_outlet = i;
			co[i - 1].present = true;
			co[i - 1].relay = cur_relay;
			snprintf(path, sizeof(path), "%s/power/enabled%d", g_proc_root, i);
			if (mfi_read_int(path, &cur_en) == 0)
				co[i - 1].enabled = cur_en ? 1 : 0;
			snprintf(path, sizeof(path), "%s/power/lock%d", g_proc_root, i);
			if (mfi_read_int(path, &cur_lock) == 0)
				co[i - 1].locked = cur_lock ? 1 : 0;
			snprintf(path, sizeof(path), "%s/power/dimmer_value%d", g_proc_root, i);
			if (mfi_read_int(path, &cur_dim) == 0) {
				co[i - 1].dim_level = cur_dim;
				snprintf(path, sizeof(path), "%s/power/dimmer_mode%d", g_proc_root, i);
				mfi_read_str(path, co[i - 1].dim_mode, sizeof(co[i - 1].dim_mode));
			}
			/* Never persist the temporary OFF state of a power cycle */
			if (!g_cycle[i - 1].active && ps->last_relay[i - 1] != cur_relay) {
				ps->last_relay[i - 1] = cur_relay;
				relay_changed = true;
			}
		}

		/* Read raw current FIRST so over-current trips even if voltage/power read fails */
		snprintf(path, sizeof(path), "%s/power/raw_i_rms%d", g_proc_root, i);
		if (mfi_read_u64(path, &ri) != 0)
			continue;

		raw_amps = (double)(ri & 0xffffffffffffULL) * PL7223_I_SCALE;
		if (raw_amps > g_max_amps || raw_amps > PL7223_I_MAX) {
			emergency_shutoff(i, raw_amps, "over-current");
			co[i - 1].relay = 0;
			co[i - 1].locked = 1;
			continue;
		}
		if (raw_amps >= PL7223_I_MIN) {
			total_amps += raw_amps;
			if (raw_amps > max_outlet_amps) {
				max_outlet_amps = raw_amps;
				max_amps_port = i;
			}
		}

		snprintf(path, sizeof(path), "%s/power/raw_v_rms%d", g_proc_root, i);
		if (mfi_read_u64(path, &rv) != 0)
			continue;
		snprintf(path, sizeof(path), "%s/power/raw_active_pwr%d", g_proc_root, i);
		if (mfi_read_u64(path, &rp) != 0)
			continue;
		snprintf(path, sizeof(path), "%s/power/cf_count%d", g_proc_root, i);
		cf_ok = (mfi_read_u64(path, &cf) == 0);

		mfi_scale_pl7223(rv, ri, rp, cf_ok ? cf : ps->prev_cf[i - 1], &m);
		if (!m.valid)
			continue;

		co[i - 1].voltage = m.v_rms;
		co[i - 1].current = m.i_rms;
		co[i - 1].power = m.active_pwr;
		co[i - 1].pf = m.pf;
		co[i - 1].energy_wh = m.energy_wh;

		if (cf_ok) {
			if (ps->have_prev[i - 1] && cf > ps->prev_cf[i - 1])
				g_pending_wh[i - 1] += (double)(cf - ps->prev_cf[i - 1]) *
						       PL7223_WH_PER_PULSE;
			ps->prev_cf[i - 1] = cf;
			ps->have_prev[i - 1] = true;
		}
		if (flush_now)
			(void)flush_energy(i);
	}

	/* Whole-strip branch-circuit protection: trip highest-load outlet if sum exceeds g_max_amps */
	if (total_amps > g_max_amps && max_amps_port >= 1) {
		emergency_shutoff(max_amps_port, total_amps, "strip-total over-current");
		co[max_amps_port - 1].relay = 0;
		co[max_amps_port - 1].locked = 1;
	}

	read_io(&io);
	write_shared_caches(co, max_outlet, &io);

	if (max_outlet > 0 && relay_changed)
		save_relay_states(ps->last_relay, max_outlet);
}

/* --- Command channel: every hardware change requested by API, CLI, cron or UniFi --- */

static int parse_on_off(const char *s)
{
	if (!strcmp(s, "on") || !strcmp(s, "1"))
		return 1;
	if (!strcmp(s, "off") || !strcmp(s, "0"))
		return 0;
	return -1;
}

static int switch_outlet(int port, const char *state)
{
	int cur = 0, locked = 0, want = parse_on_off(state);

	if (outlet_read("relay", port, &cur) != 0)
		return -EIO;
	cur = cur ? 1 : 0;
	if (want < 0)
		want = !cur;	/* toggle */
	outlet_read("lock", port, &locked);
	if (locked && want != cur)
		return -EPERM;
	cycle_cancel(port);	/* an explicit command overrides a running power cycle */
	return outlet_write("relay", port, want ? "1\n" : "0\n");
}

static bool known_mport_output(const char *name)
{
	int i;

	for (i = 0; i < MFI_MAX_DIGITAL_OUT; i++)
		if (!strcmp(name, g_m2m_outputs[i]))
			return true;
	return false;
}

/* Execute one command. Fills reply; returns true if the hardware state may have changed. */
static bool exec_command(char *line, char *reply, size_t sz)
{
	char *argv[4] = { "", "", "", "" }, *save = NULL, *tok;
	char path[320];
	int argc = 0, port = 0, val = 0, i, rc;

#define REFUSE(code, ...) do { \
		int hl = snprintf(reply, sz, "err %d ", code); \
		snprintf(reply + hl, sz - (size_t)hl, __VA_ARGS__); \
		return false; \
	} while (0)

	for (tok = strtok_r(line, " \r\n", &save); tok; tok = strtok_r(NULL, " \r\n", &save)) {
		if (argc == 4)
			REFUSE(400, "Too many arguments");
		argv[argc++] = tok;
	}
	snprintf(reply, sz, "ok");

	if (!strcmp(argv[0], "refresh") && argc == 1)
		return true;

	if (!strcmp(argv[0], "set-output") && argc == 3) {
		if (!known_mport_output(argv[1]) ||
		    (strcmp(argv[2], "0") && strcmp(argv[2], "5") &&
		     strcmp(argv[2], "12") && strcmp(argv[2], "24")))
			REFUSE(400, "Invalid mPort output or voltage (0, 5, 12 or 24)");
		snprintf(path, sizeof(path), "%s/gpio/%s", g_proc_root, argv[1]);
		if (access(path, W_OK) != 0)
			REFUSE(404, "This device has no mPort outputs");
		if (mfi_write_str(path, argv[2]) != 0)
			REFUSE(400, "%s does not support %s V", argv[1], argv[2]);
		return true;
	}

	if (!strcmp(argv[0], "set-serial") && (argc == 2 || argc == 3)) {
		if ((strcmp(argv[1], "RS232") && strcmp(argv[1], "RS485")) ||
		    (argc == 3 && strcmp(argv[2], "true") && strcmp(argv[2], "false")))
			REFUSE(400, "Invalid serial mode or termination");
		snprintf(path, sizeof(path), "%s/gpio/m2s_uartModePort", g_proc_root);
		if (access(path, W_OK) != 0)
			REFUSE(404, "This device has no serial port control");
		rc = mfi_write_str(path, argv[1]);
		if (!rc && argc == 3) {
			snprintf(path, sizeof(path), "%s/gpio/m2s_termination", g_proc_root);
			rc = mfi_write_str(path, argv[2]);
		}
		if (rc)
			REFUSE(502, "Hardware write failed");
		return true;
	}

	if (!strcmp(argv[0], "set-outlet") && argc == 3 && !strcmp(argv[1], "all")) {
		char skipped[40] = "";
		size_t len = 0;
		bool hw_fail = false;
		int count = 0;

		if (parse_on_off(argv[2]) < 0)
			REFUSE(400, "Invalid state (use on or off)");
		for (i = 1; i <= MFI_MAX_OUTLETS; i++) {
			if (outlet_read("relay", i, &val) != 0)
				continue;
			count++;
			rc = switch_outlet(i, argv[2]);
			if (rc == -EPERM)
				len += (size_t)snprintf(skipped + len, sizeof(skipped) - len,
							"%s%d", len ? ", " : "", i);
			else if (rc)
				hw_fail = true;
		}
		if (!count)
			REFUSE(404, "This device has no outlets");
		if (hw_fail)
			snprintf(reply, sz, "err 502 Hardware write failed on at least one outlet");
		else if (len)
			snprintf(reply, sz, "err 409 Locked outlets were skipped: %s", skipped);
		return true;
	}

	/* Everything below takes an outlet number as first argument */
	if (argc < 2 || strlen(argv[1]) != 1 || argv[1][0] < '1' ||
	    argv[1][0] > '0' + MFI_MAX_OUTLETS)
		REFUSE(400, "Unknown command or invalid outlet");
	port = argv[1][0] - '0';
	if (outlet_read("relay", port, &val) != 0)
		REFUSE(404, "This device has no outlet %d", port);

	if (!strcmp(argv[0], "set-outlet") && argc == 3) {
		if (parse_on_off(argv[2]) < 0 && strcmp(argv[2], "toggle"))
			REFUSE(400, "Invalid state (use on, off or toggle)");
		rc = switch_outlet(port, argv[2]);
		if (rc == -EPERM)
			REFUSE(409, g_tripped[port - 1] ?
			       "Outlet %d was shut off by over-current protection; unlock it first" :
			       "Outlet %d is locked", port);
		if (rc)
			REFUSE(502, "Hardware write failed");
		return true;
	}
	if (!strcmp(argv[0], "set-lock") && argc == 3) {
		int on = parse_on_off(argv[2]);

		if (on < 0)
			REFUSE(400, "Invalid lock state (use on or off)");
		if (on && g_cycle[port - 1].active)
			REFUSE(409, "Outlet %d is being power-cycled", port);
		if (outlet_write("lock", port, on ? "1\n" : "0\n") != 0)
			REFUSE(502, "Hardware write failed");
		if (!on)
			g_tripped[port - 1] = false;
		save_lock_states();
		return true;
	}
	if (!strcmp(argv[0], "cycle") && argc == 2) {
		int locked = 0;

		outlet_read("lock", port, &locked);
		if (locked)
			REFUSE(409, "Outlet %d is locked", port);
		if (g_cycle[port - 1].active)
			REFUSE(409, "Outlet %d is already being power-cycled", port);
		if (!val)
			REFUSE(409, "Outlet %d is off, nothing to power-cycle", port);
		if (cycle_start(port, MFI_USER_CYCLE_MS) != 0)
			REFUSE(502, "Hardware write failed");
		return true;
	}
	if (!strcmp(argv[0], "clear-energy") && argc == 2) {
		rc = outlet_write("clear_ae", port, "1\n");
		if (rc)
			REFUSE(rc == -ENOENT ? 404 : 502, "Could not reset the energy counter");
		return true;
	}
	if (!strcmp(argv[0], "set-dimmer") && (argc == 3 || argc == 4)) {
		char *end = NULL;
		long level = strtol(argv[2], &end, 10);

		if (end == argv[2] || *end || level < 0 || level > 100 ||
		    (argc == 4 && strcmp(argv[3], "dimmer") && strcmp(argv[3], "switch")))
			REFUSE(400, "Invalid dimmer level (0..100) or mode");
		if (outlet_read("dimmer_value", port, &val) != 0)
			REFUSE(404, "Outlet %d has no dimmer", port);
		rc = (argc == 4) ? outlet_write("dimmer_mode", port, argv[3]) : 0;
		if (!rc)
			rc = outlet_write("dimmer_value", port, argv[2]);
		if (rc)
			REFUSE(502, "Hardware write failed");
		return true;
	}
	REFUSE(400, "Unknown command");
#undef REFUSE
}

static int open_command_socket(void)
{
	struct sockaddr_un sa;
	mode_t old;
	int fd, rc;

	if (!g_sock_path[0])
		return -1;
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	fcntl(fd, F_SETFL, O_NONBLOCK);
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", g_sock_path);
	unlink(g_sock_path);
	old = umask(0177);	/* root only */
	rc = bind(fd, (struct sockaddr *)&sa, sizeof(sa));
	umask(old);
	if (rc < 0 || listen(fd, 8) < 0) {
		fprintf(stderr, "mfid: command socket %s: %s\n", g_sock_path, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

static void serve_command(int lfd, struct poll_state *ps)
{
	struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };	/* never stall protection */
	char line[192], reply[192];
	size_t got = 0;
	int fd = accept(lfd, NULL, NULL);

	if (fd < 0)
		return;
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	fcntl(fd, F_SETFL, 0);
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	while (got < sizeof(line) - 1) {
		ssize_t n = recv(fd, line + got, sizeof(line) - 1 - got, 0);
		if (n <= 0)
			break;
		got += (size_t)n;
		if (memchr(line, '\n', got))
			break;
	}
	line[got] = '\0';
	if (!strchr(line, '\n')) {
		close(fd);
		return;
	}
	/* Publish first, acknowledge second: the caller may read the KV store right away */
	if (exec_command(line, reply, sizeof(reply)))
		poll_once(ps, false);
	(void)send(fd, reply, strlen(reply), MSG_NOSIGNAL);
	close(fd);
}

static void wait_for_work(int lfd, struct poll_state *ps, uint64_t until_ms)
{
	uint64_t now = mfi_mono_ms();
	struct timespec ts = { 0, 0 };
	fd_set rfds;
	int i;

	for (i = 0; i < MFI_MAX_OUTLETS; i++)
		if (g_cycle[i].active && g_cycle[i].until_ms < until_ms)
			until_ms = g_cycle[i].until_ms;
	if (until_ms > now) {
		ts.tv_sec = (time_t)((until_ms - now) / 1000);
		ts.tv_nsec = (long)((until_ms - now) % 1000) * 1000000L;
	}
	FD_ZERO(&rfds);
	if (lfd >= 0)
		FD_SET(lfd, &rfds);
	/* Signals are only delivered inside pselect, so a wake-up can never be lost */
	if (pselect(lfd + 1, &rfds, NULL, NULL, &ts, &g_orig_mask) > 0 &&
	    lfd >= 0 && FD_ISSET(lfd, &rfds))
		serve_command(lfd, ps);
}

int main(int argc, char **argv)
{
	static struct poll_state ps;
	struct sigaction sa;
	sigset_t block;
	struct wd_state wd;
	bool run_once = false;
	uint64_t last_flush_mono = mono_sec(), next_poll_ms = 0;
	int i, lfd = -1;

	memset(&wd, 0, sizeof(wd));
	wd.ping_pid = -1;
	for (i = 0; i < MFI_MAX_OUTLETS; i++)
		ps.last_relay[i] = -1;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--proc-root") && i + 1 < argc) {
			g_proc_root = argv[++i];
		} else if (!strcmp(argv[i], "--data-dir") && i + 1 < argc) {
			g_data_dir = argv[++i];
		} else if (!strcmp(argv[i], "--power-on-file") && i + 1 < argc) {
			g_power_on_file = argv[++i];
		} else if (!strcmp(argv[i], "--state-file") && i + 1 < argc) {
			g_relay_state_file = argv[++i];
		} else if (!strcmp(argv[i], "--lock-file") && i + 1 < argc) {
			g_lock_file = argv[++i];
		} else if (!strcmp(argv[i], "--boot-sentinel") && i + 1 < argc) {
			g_boot_sentinel = argv[++i];
		} else if (!strcmp(argv[i], "--led-dir") && i + 1 < argc) {
			g_led_dir = argv[++i];
		} else if (!strcmp(argv[i], "--led-enabled") && i + 1 < argc) {
			g_led_enabled = (atoi(argv[++i]) != 0);
		} else if (!strcmp(argv[i], "--interval") && i + 1 < argc) {
			g_interval_sec = atoi(argv[++i]);
			if (g_interval_sec < 1)
				g_interval_sec = 1;
			if (g_interval_sec > MFI_INTERVAL_MAX_SEC)
				g_interval_sec = MFI_INTERVAL_MAX_SEC;
		} else if (!strcmp(argv[i], "--max-amps") && i + 1 < argc) {
			g_max_amps = atof(argv[++i]);
			if (g_max_amps < MFI_MAX_AMPS_HARD_MIN)
				g_max_amps = MFI_MAX_AMPS_HARD_MIN;
			if (g_max_amps > MFI_MAX_AMPS_HARD_MAX)
				g_max_amps = MFI_MAX_AMPS_HARD_MAX;
		} else if (!strcmp(argv[i], "--wd-enabled") && i + 1 < argc) {
			g_wd_enabled = (atoi(argv[++i]) != 0);
		} else if (!strcmp(argv[i], "--wd-target") && i + 1 < argc) {
			snprintf(g_wd_target, sizeof(g_wd_target), "%s", argv[++i]);
		} else if (!strcmp(argv[i], "--wd-outlet") && i + 1 < argc) {
			g_wd_outlet = atoi(argv[++i]);
			if (g_wd_outlet < 1 || g_wd_outlet > MFI_MAX_OUTLETS)
				g_wd_outlet = 1;
		} else if (!strcmp(argv[i], "--wd-interval") && i + 1 < argc) {
			g_wd_interval = atoi(argv[++i]);
			if (g_wd_interval < 5)
				g_wd_interval = 5;
		} else if (!strcmp(argv[i], "--wd-fails") && i + 1 < argc) {
			g_wd_fails = atoi(argv[++i]);
			if (g_wd_fails < 1)
				g_wd_fails = 1;
		} else if (!strcmp(argv[i], "--wd-cooldown") && i + 1 < argc) {
			g_wd_cooldown = atoi(argv[++i]);
			if (g_wd_cooldown < 10)
				g_wd_cooldown = 10;
		} else if (!strcmp(argv[i], "--wd-grace") && i + 1 < argc) {
			g_wd_grace = atoi(argv[++i]);
			if (g_wd_grace < 0)
				g_wd_grace = 0;
		} else if (!strcmp(argv[i], "--wd-status-file") && i + 1 < argc) {
			g_wd_status_file = argv[++i];
		} else if (!strcmp(argv[i], "--cache-json") && i + 1 < argc) {
			g_cache_json_file = argv[++i];
		} else if (!strcmp(argv[i], "--cache-kv") && i + 1 < argc) {
			g_cache_kv_file = argv[++i];
		} else if (!strcmp(argv[i], "--sys-cache") && i + 1 < argc) {
			g_sys_cache_file = argv[++i];
		} else if (!strcmp(argv[i], "--sock") && i + 1 < argc) {
			g_sock_path = argv[++i];
		} else if (!strcmp(argv[i], "--cycle-marker") && i + 1 < argc) {
			g_cycle_marker = argv[++i];
		} else if (!strcmp(argv[i], "--once")) {
			run_once = true;
		}
	}

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sigemptyset(&block);
	sigaddset(&block, SIGINT);
	sigaddset(&block, SIGTERM);
	sigaddset(&block, SIGUSR1);
	sigprocmask(SIG_BLOCK, &block, &g_orig_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);

	recover_interrupted_cycle();
	load_lock_states(false);	/* trip flags, also after a mere daemon restart */
	apply_power_on_defaults_once();
	load_kv_states(g_relay_state_file, ps.last_relay);
	apply_led_stealth();
	write_wd_status(&wd, g_wd_enabled ? "init" : "disabled");

	if (run_once) {
		poll_once(&ps, true);
		tick_watchdog(&wd, true);
		while (g_cycle[g_wd_outlet - 1].active)
			cycle_finish(g_wd_outlet);
		return 0;
	}
	lfd = open_command_socket();

	while (g_running) {
		uint64_t now = mfi_mono_ms();
		bool due = now >= next_poll_ms;

		if (tick_cycles(now) || due || g_poke) {
			uint64_t now_s = mono_sec();
			bool flush_now = now_s - last_flush_mono >= MFI_ENERGY_FLUSH_SEC;

			g_poke = 0;
			apply_power_on_defaults_once();
			poll_once(&ps, flush_now);
			if (flush_now)
				last_flush_mono = now_s;
			if (due) {
				tick_watchdog(&wd, false);
				next_poll_ms = now + (uint64_t)g_interval_sec * 1000ULL;
			}
		}
		wait_for_work(lfd, &ps, next_poll_ms);
	}

	if (lfd >= 0) {
		close(lfd);
		unlink(g_sock_path);
	}
	if (wd.ping_pid > 0) {
		kill(wd.ping_pid, SIGKILL);
		waitpid(wd.ping_pid, NULL, 0);
	}
	/* Clean exit: never leave a power-cycled outlet stranded OFF, never lose energy */
	for (i = 1; i <= MFI_MAX_OUTLETS; i++) {
		cycle_finish(i);
		(void)flush_energy(i);
	}
	return 0;
}
