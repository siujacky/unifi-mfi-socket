/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * mfi-ctl.c - Open-source GPL CLI for Ubiquiti mFi OpenWrt firmware
 */

#define _POSIX_C_SOURCE 200809L

#include "mfi_common.h"

static const char *g_proc_root = "/proc";
static const char *g_kv_json = MFI_KV_JSON;
static const char *g_sock = MFI_SOCK;
static bool g_direct;		/* bypass mfid: diagnostics and unit tests only */
static bool g_cgi;		/* emit CGI headers + JSON for /cgi-bin/mfi-api */

static const char * const g_m2m_outputs[MFI_MAX_DIGITAL_OUT] = {
	"output11", "output21", "output12", "output22",
	"output13", "outputpower1", "outputpower2", "outputpower3"
};

static const char * const g_m2m_inputs[MFI_MAX_DIGITAL_IN] = {
	"input11", "input21", "input12", "input22", "input13"
};

static int detect_num_outlets(void)
{
	char path[512];
	int i, count = 0;

	for (i = 1; i <= MFI_MAX_OUTLETS; i++) {
		snprintf(path, sizeof(path), "%s/power/relay%d", g_proc_root, i);
		if (access(path, R_OK) == 0)
			count = i;
	}
	return count;
}

static int detect_num_analog(void)
{
	char path[512];
	int i, count = 0;

	for (i = 1; i <= MFI_MAX_ANALOG; i++) {
		snprintf(path, sizeof(path), "%s/analog/ai%d", g_proc_root, i);
		if (access(path, R_OK) == 0)
			count = i;
	}
	return count;
}

static void get_board_model(char *buf, size_t sz)
{
	if (mfi_read_str("/tmp/sysinfo/model", buf, sz) == 0)
		return;
	snprintf(buf, sz, "Ubiquiti mFi (OpenWrt GPL)");
}

static void cgi_header(int code)
{
	const char *txt = code == 400 ? "Bad Request" : code == 403 ? "Forbidden" :
			  code == 404 ? "Not Found" : code == 409 ? "Conflict" :
			  code == 502 ? "Bad Gateway" : code == 503 ? "Service Unavailable" : "OK";

	if (g_cgi)
		printf("Status: %d %s\r\nContent-Type: application/json; charset=utf-8\r\n"
		       "Cache-Control: no-store\r\n\r\n", code, txt);
}

/*
 * Status from the KV store. Never touches the hardware: mfid pre-renders the JSON,
 * we only prepend how old it is so clients can tell live data from a dead poller.
 */
static int cmd_status_kv(void)
{
	static char buf[8192];
	FILE *fp = fopen(g_kv_json, "r");
	unsigned long long up = 0;
	unsigned int interval = 2;
	uint64_t now, age;
	const char *p;
	bool stale;
	size_t n = 0;

	if (fp) {
		n = fread(buf, 1, sizeof(buf) - 1, fp);
		fclose(fp);
	}
	buf[n] = '\0';
	p = strstr(buf, "\"uptime_ms\":");
	if (buf[0] != '{' || !p || sscanf(p, "\"uptime_ms\":%llu,\"interval\":%u", &up, &interval) != 2) {
		cgi_header(503);
		printf("{\"status\":\"unavailable\",\"stale\":true,\"ok\":false,"
		       "\"error\":\"No hardware data yet (mfid is not running or still starting)\","
		       "\"sensors\":[]}\n");
		return 2;
	}
	now = mfi_mono_ms();
	age = now > up ? now - up : 0;
	stale = age > mfi_stale_after_ms(interval);
	cgi_header(200);
	printf("{\"status\":\"%s\",\"stale\":%s,\"age_ms\":%llu,%s",
	       stale ? "stale" : "success", stale ? "true" : "false",
	       (unsigned long long)age, buf + 1);
	return 0;
}

static int cmd_status(bool json)
{
	char model[128], path[128], sbuf[64];
	int n_out = detect_num_outlets();
	int n_ai = detect_num_analog();
	int i;

	get_board_model(model, sizeof(model));

	if (json) {
		printf("{\"model\":\"%s\",\"status\":\"success\",\"sensors\":[", model);
		for (i = 1; i <= n_out; i++) {
			int relay = 0, enabled = 1, locked = 0, dim_val = -1;
			double v = 0, cur = 0, pwr = 0, pf = 0, wh = 0;
			char dim_mode[32] = "";

			snprintf(path, sizeof(path), "%s/power/relay%d", g_proc_root, i);
			mfi_read_int(path, &relay);
			snprintf(path, sizeof(path), "%s/power/enabled%d", g_proc_root, i);
			mfi_read_int(path, &enabled);
			snprintf(path, sizeof(path), "%s/power/lock%d", g_proc_root, i);
			mfi_read_int(path, &locked);
			snprintf(path, sizeof(path), "%s/power/v_rms%d", g_proc_root, i);
			mfi_read_double(path, &v);
			snprintf(path, sizeof(path), "%s/power/i_rms%d", g_proc_root, i);
			mfi_read_double(path, &cur);
			snprintf(path, sizeof(path), "%s/power/active_pwr%d", g_proc_root, i);
			mfi_read_double(path, &pwr);
			snprintf(path, sizeof(path), "%s/power/pf%d", g_proc_root, i);
			mfi_read_double(path, &pf);
			snprintf(path, sizeof(path), "%s/power/energy_sum%d", g_proc_root, i);
			mfi_read_double(path, &wh);

			snprintf(path, sizeof(path), "%s/power/dimmer_value%d", g_proc_root, i);
			mfi_read_int(path, &dim_val);
			snprintf(path, sizeof(path), "%s/power/dimmer_mode%d", g_proc_root, i);
			mfi_read_str(path, dim_mode, sizeof(dim_mode));

			printf("%s{\"port\":%d,\"output\":%d,\"relay\":%d,\"enabled\":%d,"
			       "\"lock\":%d,\"voltage\":%.3f,\"current\":%.4f,"
			       "\"power\":%.3f,\"powerfactor\":%.4f,\"energy\":%.3f",
			       i > 1 ? "," : "", i, relay, relay, enabled, locked,
			       v, cur, pwr, pf, wh);
			if (dim_val >= 0)
				printf(",\"dimmer_level\":%d,\"dimmer_mode\":\"%s\"",
				       dim_val, dim_mode[0] ? dim_mode : "switch");
			printf("}");
		}
		printf("]");

		if (n_ai > 0) {
			printf(",\"analog\":[");
			for (i = 1; i <= n_ai; i++) {
				double v = 0;
				int gain = 1, rate = 16;
				snprintf(path, sizeof(path), "%s/analog/ai%d", g_proc_root, i);
				mfi_read_double(path, &v);
				snprintf(path, sizeof(path), "%s/analog/gain%d", g_proc_root, i);
				mfi_read_int(path, &gain);
				snprintf(path, sizeof(path), "%s/analog/rate%d", g_proc_root, i);
				mfi_read_int(path, &rate);
				printf("%s{\"ch\":%d,\"volts\":%.6f,\"gain\":%d,\"rate\":%d}",
				       i > 1 ? "," : "", i, v, gain, rate);
			}
			printf("]");
		}

		snprintf(path, sizeof(path), "%s/gpio/sr_val", g_proc_root);
		if (access(path, R_OK) == 0) {
			printf(",\"mport_outputs\":{");
			for (i = 0; i < MFI_MAX_DIGITAL_OUT; i++) {
				int volts = 0;
				snprintf(path, sizeof(path), "%s/gpio/%s",
					 g_proc_root, g_m2m_outputs[i]);
				mfi_read_int(path, &volts);
				printf("%s\"%s\":%d", i ? "," : "", g_m2m_outputs[i], volts);
			}
			printf("},\"mport_inputs\":{");
			for (i = 0; i < MFI_MAX_DIGITAL_IN; i++) {
				int val = 0, cnt = 0;
				snprintf(path, sizeof(path), "%s/gpio/%s",
					 g_proc_root, g_m2m_inputs[i]);
				mfi_read_int(path, &val);
				snprintf(path, sizeof(path), "%s/gpio/counter%d",
					 g_proc_root, i + 1);
				mfi_read_int(path, &cnt);
				printf("%s\"%s\":{\"state\":%d,\"counter\":%d}",
				       i ? "," : "", g_m2m_inputs[i], val, cnt);
			}
			printf("}");
		}

		snprintf(path, sizeof(path), "%s/gpio/m2s_uartModePort", g_proc_root);
		if (mfi_read_str(path, sbuf, sizeof(sbuf)) == 0) {
			char term[16] = "false";
			snprintf(path, sizeof(path), "%s/gpio/m2s_termination", g_proc_root);
			mfi_read_str(path, term, sizeof(term));
			printf(",\"serial\":{\"mode\":\"%s\",\"termination\":\"%s\"}",
			       sbuf, term);
		}

		printf("}\n");
		return 0;
	}

	printf("Board: %s\n", model);
	if (n_out > 0) {
		printf("Outlets (%d):\n", n_out);
		for (i = 1; i <= n_out; i++) {
			int relay = 0, locked = 0;
			double v = 0, cur = 0, pwr = 0, pf = 0, wh = 0;
			snprintf(path, sizeof(path), "%s/power/relay%d", g_proc_root, i);
			mfi_read_int(path, &relay);
			snprintf(path, sizeof(path), "%s/power/lock%d", g_proc_root, i);
			mfi_read_int(path, &locked);
			snprintf(path, sizeof(path), "%s/power/v_rms%d", g_proc_root, i);
			mfi_read_double(path, &v);
			snprintf(path, sizeof(path), "%s/power/i_rms%d", g_proc_root, i);
			mfi_read_double(path, &cur);
			snprintf(path, sizeof(path), "%s/power/active_pwr%d", g_proc_root, i);
			mfi_read_double(path, &pwr);
			snprintf(path, sizeof(path), "%s/power/pf%d", g_proc_root, i);
			mfi_read_double(path, &pf);
			snprintf(path, sizeof(path), "%s/power/energy_sum%d", g_proc_root, i);
			mfi_read_double(path, &wh);
			printf("  #%d: %s%s  %6.2f V  %6.3f A  %7.2f W  PF=%.2f  %.2f Wh\n",
			       i, relay ? "ON " : "OFF", locked ? " [LOCK]" : "",
			       v, cur, pwr, pf, wh);
		}
	}
	if (n_ai > 0) {
		printf("Analog Inputs (%d):\n", n_ai);
		for (i = 1; i <= n_ai; i++) {
			double v = 0;
			snprintf(path, sizeof(path), "%s/analog/ai%d", g_proc_root, i);
			mfi_read_double(path, &v);
			printf("  AI%d: %.6f V\n", i, v);
		}
	}
	return 0;
}

static int fail(int code, const char *msg)
{
	if (g_cgi) {
		cgi_header(code);
		printf("{\"ok\":false,\"error\":\"%s\"}\n", msg);
	} else {
		fprintf(stderr, "mfi-ctl: %s\n", msg);
	}
	return 1;
}

/*
 * Direct hardware write. Only used when mfid is not running, so that cron schedules and
 * a person at the shell can still switch an outlet. The lock is honoured here as well.
 */
static int direct_set_outlet(const char *which, const char *state)
{
	char path[512];
	int cur = 0, locked = 0, val, i, rc = 0;
	int first = atoi(which), last = first;

	if (!strcmp(which, "all")) {
		first = 1;
		last = detect_num_outlets();
	}
	if (first < 1 || last < first || last > MFI_MAX_OUTLETS)
		return fail(400, "Invalid outlet");
	for (i = first; i <= last; i++) {
		snprintf(path, sizeof(path), "%s/power/lock%d", g_proc_root, i);
		mfi_read_int(path, &locked);
		snprintf(path, sizeof(path), "%s/power/relay%d", g_proc_root, i);
		if (mfi_read_int(path, &cur) != 0)
			return fail(404, "No such outlet on this device");
		if (!strcmp(state, "on") || !strcmp(state, "1"))
			val = 1;
		else if (!strcmp(state, "off") || !strcmp(state, "0"))
			val = 0;
		else if (!strcmp(state, "toggle"))
			val = !cur;
		else
			return fail(400, "Invalid state (use on, off or toggle)");
		if (locked && val != (cur != 0)) {
			rc = fail(409, "Outlet is locked");
			continue;
		}
		if (mfi_write_str(path, val ? "1\n" : "0\n") != 0)
			rc = fail(502, "Hardware write failed");
	}
	return rc;
}

/* Forward argv as one command line to mfid, which owns all validation */
static int cmd_forward(int argc, char **argv)
{
	char cmd[160] = "", msg[160];
	size_t len = 0;
	int i, rc;

	for (i = 0; i < argc; i++) {
		int n = snprintf(cmd + len, sizeof(cmd) - len, "%s%s", i ? " " : "", argv[i]);
		if (n < 0 || (size_t)n >= sizeof(cmd) - len || strpbrk(argv[i], " \t\r\n"))
			return fail(400, "Invalid argument");
		len += (size_t)n;
	}
	rc = g_direct ? -ENOENT : mfid_request(g_sock, cmd, msg, sizeof(msg));
	if (rc == 0)
		return g_cgi ? cmd_status_kv() : 0;
	if (rc > 0)
		return fail(rc, msg);
	if (!g_cgi && argc == 3 && !strcmp(argv[0], "set-outlet") && rc != -ETIMEDOUT)
		return direct_set_outlet(argv[1], argv[2]);
	return fail(503, rc == -ETIMEDOUT ? "Polling daemon (mfid) did not answer in time"
					  : "Polling daemon (mfid) is not running");
}

static int cmd_calibrate_raw(int argc, char **argv)
{
	uint64_t rv, ri, rp, cf;
	struct mfi_power_metrics m;

	if (argc < 4) {
		fprintf(stderr, "Usage: mfi-ctl calibrate-raw <raw_v> <raw_i> <raw_p> <cf>\n");
		return 1;
	}
	rv = strtoull(argv[0], NULL, 0);
	ri = strtoull(argv[1], NULL, 0);
	rp = strtoull(argv[2], NULL, 0);
	cf = strtoull(argv[3], NULL, 0);
	mfi_scale_pl7223(rv, ri, rp, cf, &m);
	printf("{\"valid\":%s,\"voltage\":%.4f,\"current\":%.4f,\"power\":%.4f,"
	       "\"powerfactor\":%.4f,\"energy_wh\":%.4f}\n",
	       m.valid ? "true" : "false", m.v_rms, m.i_rms, m.active_pwr,
	       m.pf, m.energy_wh);
	return 0;
}

static void usage(void)
{
	fprintf(stderr,
		"Usage: mfi-ctl [--direct] [--proc-root DIR] <command> [args...]\n"
		"Read:\n"
		"  status --json        State from the mfid KV store (no hardware access)\n"
		"  status               Human-readable, read straight from the hardware\n"
		"Change (executed by mfid; returns once the KV store is up to date):\n"
		"  set-outlet <1..8|all> <on|off|toggle>\n"
		"  set-lock <1..8> <on|off>\n"
		"  cycle <1..8>\n"
		"  clear-energy <1..8>\n"
		"  set-dimmer <1> <0..100> [switch|dimmer]\n"
		"  set-output <output11|...|outputpower3> <0|5|12|24>\n"
		"  set-serial <RS232|RS485> [true|false]\n"
		"  refresh\n"
		"Other:\n"
		"  calibrate-raw <raw_v> <raw_i> <raw_p> <cf_count>\n"
		"Options: --direct (bypass mfid), --sock PATH, --kv-json PATH, --cgi\n");
}

int main(int argc, char **argv)
{
	static const char *const fwd[] = {
		"set-outlet", "set-lock", "cycle", "clear-energy", "set-dimmer",
		"set-output", "set-serial", "refresh", NULL
	};
	int argi = 1, i;

	for (; argi < argc && !strncmp(argv[argi], "--", 2); argi++) {
		if (!strcmp(argv[argi], "--proc-root") && argi + 1 < argc) {
			g_proc_root = argv[++argi];
			g_direct = true;
		} else if (!strcmp(argv[argi], "--sock") && argi + 1 < argc) {
			g_sock = argv[++argi];
		} else if (!strcmp(argv[argi], "--kv-json") && argi + 1 < argc) {
			g_kv_json = argv[++argi];
		} else if (!strcmp(argv[argi], "--direct")) {
			g_direct = true;
		} else if (!strcmp(argv[argi], "--cgi")) {
			g_cgi = true;
		} else {
			usage();
			return 1;
		}
	}
	if (argi >= argc) {
		usage();
		return 1;
	}

	if (!strcmp(argv[argi], "status")) {
		bool json = (argi + 1 < argc && !strcmp(argv[argi + 1], "--json"));
		return (json && !g_direct) ? cmd_status_kv() : cmd_status(json);
	}
	if (!strcmp(argv[argi], "calibrate-raw"))
		return cmd_calibrate_raw(argc - (argi + 1), &argv[argi + 1]);
	for (i = 0; fwd[i]; i++) {
		if (!strcmp(argv[argi], fwd[i]))
			return cmd_forward(argc - argi, &argv[argi]);
	}

	usage();
	return 1;
}
