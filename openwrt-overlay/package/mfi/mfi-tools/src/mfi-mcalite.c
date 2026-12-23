/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * mfi-mcalite.c - Clean-room GPL UniFi mcalite (UP6-compatible) daemon for mFi
 *
 * Speaks the UniFi Network Server HTTP /inform (TNBU + AES-128-GCM) and
 * RFC 5389 STUN push-wakeup protocol, mapping UniFi outlet_table and relayctl
 * commands onto the outlets. Readings come from the mfid KV store and commands go
 * through mfid's socket; this process never touches the hardware itself (a custom
 * --proc-dir, used by the tests, is the only exception).
 */

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "mfi_common.h"
#include "unifi_proto.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_HTTP_BUF		16384
#define MAX_JSON_BUF		8192
#define STUN_REFRESH_SEC	30
#define HTTP_TIMEOUT_SEC	10

struct relay_cycle {
	bool active;
	bool continuous;
	bool currently_off;
	uint32_t period_ms;
	uint64_t next_ms;
};

struct mcalite_ctx {
	/* Runtime config */
	char proc_dir[256];
	char state_file[256];
	char status_file[256];
	char names_file[256];
	char led_dir[256];
	char iface[32];
	char model[32];
	char model_display[64];
	bool has_metering;
	bool allow_sys_actions;
	bool verbose;
	bool once_mode;
	int interval_sec;
	bool informed_once;
	bool local_change;	/* relays switched by someone else: report as outlet_overrides */
	bool force_disabled_overrides;	/* push unpopulated PDU ports (1-4, 13-20) back to disabled */
	int hw_outlets;		/* detected physical outlet count (1..UNIFI_MAX_OUTLETS) */
	int follow8;		/* 1..7: outlet 8 does what UniFi does to this outlet; 0: off */
	int poll_sec;		/* configured interval: the longest wait without STUN */

	/* Adopted / persisted state */
	bool adopted;
	uint8_t authkey[16];
	char cfgversion[32];
	char inform_url[160];
	char default_inform_url[160];
	char saved_default_url[160];
	char stun_url[160];
	char hostname[64];
	bool led_enabled;
	bool outlet_enabled;

	/* Live network / STUN state */
	uint8_t mac[6];
	bool mac_override;
	char ip[32];
	char inform_ip[32];
	int stun_fd;
	char stun_host[128];
	uint16_t stun_port_remote;
	uint32_t stun_server_ip;
	uint8_t stun_txid[12];
	char stun_mapped_ip[32];
	uint16_t stun_mapped_port;
	uint64_t stun_last_send_mono;
	uint64_t last_inform_mono;
	bool mac_pinned;

	/* Status / notifications */
	bool locating;
	bool notif_pending;
	char notif_reason[32];
	int last_http_rc;
	int last_error_code;
	char last_error[48];
	uint32_t blocked_upgrades;
	char last_blocked_url[256];
	int fail_count;
	bool need_save;
	bool need_immediate_inform;

	/* Per-outlet power cycle timers */
	struct relay_cycle cycles[UNIFI_MAX_OUTLETS];

	/* Internet check, as the PDU firmware does it: ping a host, report the result */
	/* Screen settings of a PDU, applied to the one status LED this strip has (on/off only) */
	int lcm_brightness;		/* 0..100; 0 = LED off */
	int night_begin;		/* minutes after midnight, -1 = no night mode */
	int night_end;
	int led_applied;		/* -1 not yet, else what was last written */

	char inet_host[128];
	pid_t inet_pid;
	uint64_t inet_start_ms;
	uint64_t inet_next_ms;
	int inet_state;			/* -1 not known yet, 0 lost, 1 reachable */
	int inet_fails;

	/* Relay states last reported to the controller (bit 0 = outlet 1) */
	unsigned int informed_relays;
	uint64_t last_kv_check_mono;
};

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_poke = 0;

static void handle_sig(int sig)
{
	if (sig == SIGUSR1)
		g_poke = 1;
	else
		g_stop = 1;
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int fill_random(uint8_t *buf, size_t len)
{
	int fd = open("/dev/urandom", O_RDONLY);
	size_t got = 0;

	if (fd < 0)
		return -1;
	while (got < len) {
		ssize_t r = read(fd, buf + got, len - got);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (r == 0)
			break;
		got += (size_t)r;
	}
	close(fd);
	return (got == len) ? 0 : -1;
}

static uint64_t mono_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec;
}

/* --- Hardware / OS readers --- */

static int get_iface_info(const char *ifname, uint8_t mac[6], char ip[32])
{
	struct ifreq ifr;
	int fd, rc = -1;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);

	if (ioctl(fd, SIOCGIFHWADDR, &ifr) == 0) {
		memcpy(mac, ifr.ifr_hwaddr.sa_data, 6);
		rc = 0;
	}
	if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
		struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
		snprintf(ip, 32, "%s", inet_ntoa(sin->sin_addr));
	}

	close(fd);
	return rc;
}

/*
 * The address this device really uses to reach the controller (what stock firmware reports).
 * An interface's primary address can be the 192.168.1.1 / 10.10.10.10 fallback alias.
 * connect() on a UDP socket only does the route lookup, nothing is sent.
 */
static bool route_source_ip(struct mcalite_ctx *c)
{
	char scheme[16], host[128], path[128], port_s[8];
	struct addrinfo hints, *res = NULL;
	struct sockaddr_in self;
	socklen_t len = sizeof(self);
	uint16_t port = 0;
	bool ok = false;
	int fd;

	if (unifi_parse_url(c->inform_url, scheme, sizeof(scheme),
			    host, sizeof(host), &port, path, sizeof(path)) != 0)
		return false;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	snprintf(port_s, sizeof(port_s), "%u", port);
	if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res)
		return false;
	snprintf(c->inform_ip, sizeof(c->inform_ip), "%s",
		 inet_ntoa(((struct sockaddr_in *)res->ai_addr)->sin_addr));
	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd >= 0) {
		if (connect(fd, res->ai_addr, res->ai_addrlen) == 0 &&
		    getsockname(fd, (struct sockaddr *)&self, &len) == 0 &&
		    self.sin_addr.s_addr != htonl(INADDR_ANY)) {
			snprintf(c->ip, sizeof(c->ip), "%s", inet_ntoa(self.sin_addr));
			ok = true;
		}
		close(fd);
	}
	freeaddrinfo(res);
	return ok;
}

static void refresh_net_info(struct mcalite_ctx *c)
{
	static const char *const candidates[] = { "br-lan", "eth0", "phy0-sta0", "wlan0", "eth1", NULL };
	uint8_t tmp_mac[6] = {0};
	char tmp_ip[32] = {0};
	int i;

	if (c->iface[0]) {
		if (get_iface_info(c->iface, tmp_mac, tmp_ip) == 0) {
			if (!c->mac_override && !c->mac_pinned) {
				memcpy(c->mac, tmp_mac, 6);
				c->mac_pinned = true;
			}
			if (tmp_ip[0])
				snprintf(c->ip, sizeof(c->ip), "%s", tmp_ip);
			return;
		}
	}

	/* Pin stable hardware MAC once (prefer br-lan/eth0) so switching Wi-Fi/LAN keeps UniFi adoption */
	if (!c->mac_override && !c->mac_pinned) {
		for (i = 0; candidates[i]; i++) {
			if (get_iface_info(candidates[i], tmp_mac, tmp_ip) == 0) {
				memcpy(c->mac, tmp_mac, 6);
				c->mac_pinned = true;
				break;
			}
		}
	}

	if (route_source_ip(c))
		return;

	for (i = 0; candidates[i]; i++) {
		tmp_ip[0] = '\0';
		if (get_iface_info(candidates[i], tmp_mac, tmp_ip) == 0 && tmp_ip[0]) {
			snprintf(c->ip, sizeof(c->ip), "%s", tmp_ip);
			return;
		}
	}

	if (!c->ip[0])
		snprintf(c->ip, sizeof(c->ip), "127.0.0.1");
}

static uint32_t read_uptime_sec(void)
{
	FILE *fp = fopen("/proc/uptime", "r");
	double up = 0.0;

	if (fp) {
		if (fscanf(fp, "%lf", &up) != 1)
			up = 0.0;
		fclose(fp);
	}
	return (uint32_t)up;
}

static void read_mem_stats(uint32_t *total_out, uint32_t *used_out)
{
	FILE *fp = fopen("/proc/meminfo", "r");
	unsigned long total_kb = 32768, avail_kb = 16384, free_kb = 16384;
	bool has_avail = false;
	char line[128];

	if (fp) {
		while (fgets(line, sizeof(line), fp)) {
			if (sscanf(line, "MemTotal: %lu kB", &total_kb) == 1)
				continue;
			if (sscanf(line, "MemAvailable: %lu kB", &avail_kb) == 1) {
				has_avail = true;
				continue;
			}
			if (sscanf(line, "MemFree: %lu kB", &free_kb) == 1)
				continue;
		}
		fclose(fp);
	}
	if (!has_avail)
		avail_kb = free_kb;
	if (avail_kb > total_kb)
		avail_kb = total_kb;

	*total_out = (uint32_t)(total_kb * 1024UL);
	*used_out = (uint32_t)((total_kb - avail_kb) * 1024UL);
}

/* LED on? Off when the controller disabled it, set brightness 0, or it is night mode time */
static bool led_wanted(const struct mcalite_ctx *c)
{
	if (!c->led_enabled || c->lcm_brightness <= 0)
		return false;
	if (c->night_begin >= 0 && c->night_end >= 0 && c->night_begin != c->night_end) {
		time_t t = time(NULL);
		struct tm tm;
		int m;

		localtime_r(&t, &tm);
		m = tm.tm_hour * 60 + tm.tm_min;
		if (c->night_begin < c->night_end ? (m >= c->night_begin && m < c->night_end)
						  : (m >= c->night_begin || m < c->night_end))
			return false;
	}
	return true;
}

/* "22:00" or minutes after midnight; -1 when it is neither */
static int parse_clock(const char *v)
{
	int h = 0, m = 0;
	char extra;

	if (sscanf(v, "%d:%d%c", &h, &m, &extra) == 2)
		return (h >= 0 && h < 24 && m >= 0 && m < 60) ? h * 60 + m : -1;
	if (sscanf(v, "%d%c", &m, &extra) == 1)
		return (m >= 0 && m < 1440) ? m : -1;
	return -1;
}

static void apply_locate_leds(struct mcalite_ctx *c, bool locating)
{
	char path[320];

	if (locating) {
		mfi_write_str("/var/run/mfi-locate", "1\n");
		snprintf(path, sizeof(path), "%s/blue:status/trigger", c->led_dir);
		mfi_write_str(path, "timer\n");
		snprintf(path, sizeof(path), "%s/blue:status/delay_on", c->led_dir);
		mfi_write_str(path, "150\n");
		snprintf(path, sizeof(path), "%s/blue:status/delay_off", c->led_dir);
		mfi_write_str(path, "150\n");

		snprintf(path, sizeof(path), "%s/amber:status/trigger", c->led_dir);
		mfi_write_str(path, "timer\n");
		snprintf(path, sizeof(path), "%s/amber:status/delay_on", c->led_dir);
		mfi_write_str(path, "300\n");
		snprintf(path, sizeof(path), "%s/amber:status/delay_off", c->led_dir);
		mfi_write_str(path, "300\n");
	} else {
		unlink("/var/run/mfi-locate");
		snprintf(path, sizeof(path), "%s/amber:status/trigger", c->led_dir);
		mfi_write_str(path, "none\n");
		snprintf(path, sizeof(path), "%s/amber:status/brightness", c->led_dir);
		mfi_write_str(path, "0\n");

		snprintf(path, sizeof(path), "%s/blue:status/trigger", c->led_dir);
		mfi_write_str(path, "none\n");
		snprintf(path, sizeof(path), "%s/blue:status/brightness", c->led_dir);
		c->led_applied = led_wanted(c) ? 1 : 0;
		mfi_write_str(path, c->led_applied ? "1\n" : "0\n");
	}
}

/* Night mode starts and ends by the clock, so look again on every tick */
static void tick_leds(struct mcalite_ctx *c)
{
	if (!c->locating && c->led_applied >= 0 && c->led_applied != (led_wanted(c) ? 1 : 0))
		apply_locate_leds(c, false);
}

static void load_outlet_names(const struct mcalite_ctx *c,
			      char names[UNIFI_MAX_OUTLETS][32])
{
	FILE *fp;
	char line[96];
	int i;

	for (i = 0; i < UNIFI_MAX_OUTLETS; i++)
		snprintf(names[i], 32, "Outlet %d", i + 1);

	if (!c->names_file[0])
		return;
	fp = fopen(c->names_file, "r");
	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp)) {
		char *eq = strchr(line, '=');
		int idx;
		size_t len;

		if (!eq)
			continue;
		*eq = '\0';
		idx = atoi(line);
		if (idx < 1 || idx > UNIFI_MAX_OUTLETS)
			continue;
		eq++;
		len = strlen(eq);
		while (len > 0 && (eq[len - 1] == '\n' || eq[len - 1] == '\r'))
			eq[--len] = '\0';
		if (len > 0)
			snprintf(names[idx - 1], 32, "%s", eq);
	}
	fclose(fp);
}

static int detect_outlets_from_kv(const struct mcalite_ctx *c,
				  char names[UNIFI_MAX_OUTLETS][32],
				  struct unifi_outlet_info out[UNIFI_MAX_OUTLETS])
{
	FILE *fp;
	char line[128];
	unsigned long long up_ms = 0;
	unsigned int kv_interval = 2;
	int count = -1, i;

	fp = fopen(MFI_KV_FILE, "r");
	if (!fp)
		return -1;

	memset(out, 0, sizeof(*out) * UNIFI_MAX_OUTLETS);
	while (fgets(line, sizeof(line), fp)) {
		int idx = 0, ival = 0;
		double dval = 0.0;
		if (sscanf(line, "uptime_ms=%llu", &up_ms) == 1)
			continue;
		if (sscanf(line, "interval=%u", &kv_interval) == 1)
			continue;
		if (sscanf(line, "count=%d", &count) == 1)
			continue;
		if (sscanf(line, "outlet.%d.relay=%d", &idx, &ival) == 2 && idx >= 1 && idx <= UNIFI_MAX_OUTLETS)
			out[idx - 1].relay_state = (ival != 0);
		else if (sscanf(line, "outlet.%d.voltage=%lf", &idx, &dval) == 2 && idx >= 1 && idx <= UNIFI_MAX_OUTLETS)
			out[idx - 1].voltage = dval;
		else if (sscanf(line, "outlet.%d.current=%lf", &idx, &dval) == 2 && idx >= 1 && idx <= UNIFI_MAX_OUTLETS)
			out[idx - 1].current = dval;
		else if (sscanf(line, "outlet.%d.power=%lf", &idx, &dval) == 2 && idx >= 1 && idx <= UNIFI_MAX_OUTLETS)
			out[idx - 1].power = dval;
		else if (sscanf(line, "outlet.%d.pf=%lf", &idx, &dval) == 2 && idx >= 1 && idx <= UNIFI_MAX_OUTLETS)
			out[idx - 1].power_factor = dval;
		else if (sscanf(line, "outlet.%d.energy=%lf", &idx, &dval) == 2 && idx >= 1 && idx <= UNIFI_MAX_OUTLETS)
			out[idx - 1].energy_wh = dval;
	}
	fclose(fp);

	/* Monotonic age: an NTP step must not make fresh data look old, or old data fresh */
	if (count < 0 || count > UNIFI_MAX_OUTLETS || up_ms == 0 ||
	    mfi_mono_ms() > up_ms + mfi_stale_after_ms(kv_interval))
		return -1;

	for (i = 0; i < count; i++) {
		out[i].index = i + 1;
		snprintf(out[i].name, sizeof(out[i].name), "%.31s", names[i]);
		out[i].has_relay = true;
		out[i].has_metering = c->has_metering;
		out[i].outlet_caps = UNIFI_OUTLET_CAPS_AC_RELAY |
				     (c->has_metering ? UNIFI_OUTLET_CAP_METER : 0);
	}
	return count;
}

static bool uses_mfid(const struct mcalite_ctx *c)
{
	return strcmp(c->proc_dir, "/proc/power") == 0;
}

/* Returns the number of outlets, or -1 if mfid has no current data */
static int detect_outlets(const struct mcalite_ctx *c,
			  struct unifi_outlet_info out[UNIFI_MAX_OUTLETS])
{
	char path[320];
	char names[UNIFI_MAX_OUTLETS][32];
	int i, count = 0;

	load_outlet_names(c, names);
	if (uses_mfid(c))
		return detect_outlets_from_kv(c, names, out);

	for (i = 1; i <= UNIFI_MAX_OUTLETS; i++) {
		int state = 0;
		struct unifi_outlet_info *o;

		snprintf(path, sizeof(path), "%s/output%d", c->proc_dir, i);
		if (mfi_read_int(path, &state) != 0)
			break;

		o = &out[count++];
		memset(o, 0, sizeof(*o));
		o->index = i;
		snprintf(o->name, sizeof(o->name), "%.31s", names[i - 1]);
		o->has_relay = true;
		o->has_metering = c->has_metering;
		o->relay_state = (state != 0);
		o->outlet_caps = UNIFI_OUTLET_CAPS_AC_RELAY |
				     (c->has_metering ? UNIFI_OUTLET_CAP_METER : 0);

		if (c->has_metering) {
			snprintf(path, sizeof(path), "%s/v_rms%d", c->proc_dir, i);
			mfi_read_double(path, &o->voltage);
			snprintf(path, sizeof(path), "%s/i_rms%d", c->proc_dir, i);
			mfi_read_double(path, &o->current);
			snprintf(path, sizeof(path), "%s/active_pwr%d", c->proc_dir, i);
			mfi_read_double(path, &o->power);
			snprintf(path, sizeof(path), "%s/pf%d", c->proc_dir, i);
			mfi_read_double(path, &o->power_factor);
			snprintf(path, sizeof(path), "%s/energy_sum%d", c->proc_dir, i);
			mfi_read_double(path, &o->energy_wh);
		}
	}
	return count;
}

static unsigned int relay_mask(const struct unifi_outlet_info *o, int n)
{
	unsigned int mask = 0;
	int i;

	for (i = 0; i < n; i++)
		if (o[i].relay_state)
			mask |= 1u << i;
	return mask;
}

/* Report at once when any outlet changed, whoever changed it (web, cron, watchdog, trip) */
static void watch_relays(struct mcalite_ctx *c, uint64_t now_m)
{
	struct unifi_outlet_info o[UNIFI_MAX_OUTLETS];
	int n;

	if (now_m == c->last_kv_check_mono)
		return;
	c->last_kv_check_mono = now_m;
	n = detect_outlets(c, o);
	if (n > 0 && relay_mask(o, n) != c->informed_relays) {
		c->local_change = c->informed_once;
		c->need_immediate_inform = true;
	}
}

static int set_outlet_relay(struct mcalite_ctx *c, int index, bool on)
{
	char path[320], cmd[32], msg[160];
	int rc;

	if (index < 1 || index > UNIFI_MAX_OUTLETS)
		return -EINVAL;
	if (uses_mfid(c)) {
		snprintf(cmd, sizeof(cmd), "set-outlet %d %s", index, on ? "on" : "off");
		rc = mfid_request(MFI_SOCK, cmd, msg, sizeof(msg));
		if (rc)
			fprintf(stderr, "[MCA] outlet %d %s refused: %s\n", index,
				on ? "ON" : "OFF", rc > 0 ? msg : strerror(-rc));
		else	/* our own doing on the controller's behalf, not a local change */
			c->informed_relays = on ? c->informed_relays | 1u << (index - 1) :
						  c->informed_relays & ~(1u << (index - 1));
		c->need_immediate_inform = true;	/* the reported state is the acknowledgement */
		return rc;
	}
	snprintf(path, sizeof(path), "%s/output%d", c->proc_dir, index);
	return mfi_write_str(path, on ? "1\n" : "0\n");
}

/* --- State persistence --- */

static void load_state(struct mcalite_ctx *c)
{
	FILE *fp = fopen(c->state_file, "r");
	char line[256];

	c->adopted = false;
	memcpy(c->authkey, UNIFI_DEFAULT_AUTHKEY, 16);
	c->cfgversion[0] = '\0';
	c->led_enabled = true;
	c->outlet_enabled = true;

	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp)) {
		char *eq = strchr(line, '=');
		char *val;
		size_t len;

		if (!eq)
			continue;
		*eq = '\0';
		val = eq + 1;
		len = strlen(val);
		while (len > 0 && (val[len - 1] == '\n' || val[len - 1] == '\r'))
			val[--len] = '\0';

		if (strcmp(line, "adopted") == 0) {
			c->adopted = (atoi(val) != 0);
		} else if (strcmp(line, "authkey") == 0) {
			if (unifi_hex_to_bytes(val, c->authkey, 16) != 0)
				memcpy(c->authkey, UNIFI_DEFAULT_AUTHKEY, 16);
		} else if (strcmp(line, "cfgversion") == 0) {
			snprintf(c->cfgversion, sizeof(c->cfgversion), "%s", val);
		} else if (strcmp(line, "inform_url") == 0 && val[0]) {
			snprintf(c->inform_url, sizeof(c->inform_url), "%s", val);
		} else if (strcmp(line, "default_url") == 0 && val[0]) {
			snprintf(c->saved_default_url, sizeof(c->saved_default_url), "%s", val);
		} else if (strcmp(line, "stun_url") == 0) {
			snprintf(c->stun_url, sizeof(c->stun_url), "%s", val);
		} else if (strcmp(line, "hostname") == 0 && val[0]) {
			snprintf(c->hostname, sizeof(c->hostname), "%s", val);
		} else if (strcmp(line, "led_enabled") == 0) {
			c->led_enabled = (atoi(val) != 0);
		} else if (strcmp(line, "outlet_enabled") == 0) {
			c->outlet_enabled = (atoi(val) != 0);
		} else if (strcmp(line, "lcm_brightness") == 0) {
			c->lcm_brightness = atoi(val);
		} else if (strcmp(line, "night_begin") == 0) {
			c->night_begin = atoi(val);
		} else if (strcmp(line, "night_end") == 0) {
			c->night_end = atoi(val);
		}
	}
	fclose(fp);
	/* If user explicitly changed UCI --inform-url, honor the new configured URL */
	if (c->default_inform_url[0] && c->saved_default_url[0] &&
	    strcmp(c->default_inform_url, c->saved_default_url) != 0) {
		snprintf(c->inform_url, sizeof(c->inform_url), "%s", c->default_inform_url);
		snprintf(c->saved_default_url, sizeof(c->saved_default_url), "%s",
			 c->default_inform_url);
		c->need_save = true;
	}
}

static int save_state(const struct mcalite_ctx *c)
{
	char tmp_path[300];
	char key_hex[33];
	int fd;
	FILE *fp;

	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", c->state_file);
	fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -1;
	fp = fdopen(fd, "w");
	if (!fp) {
		close(fd);
		return -1;
	}

	unifi_bytes_to_hex(c->authkey, 16, key_hex);
	fprintf(fp, "adopted=%d\n", c->adopted ? 1 : 0);
	fprintf(fp, "authkey=%s\n", key_hex);
	fprintf(fp, "cfgversion=%s\n", c->cfgversion);
	fprintf(fp, "inform_url=%s\n", c->inform_url);
	fprintf(fp, "default_url=%s\n", c->default_inform_url);
	fprintf(fp, "stun_url=%s\n", c->stun_url);
	fprintf(fp, "hostname=%s\n", c->hostname);
	fprintf(fp, "led_enabled=%d\n", c->led_enabled ? 1 : 0);
	fprintf(fp, "outlet_enabled=%d\n", c->outlet_enabled ? 1 : 0);
	fprintf(fp, "lcm_brightness=%d\nnight_begin=%d\nnight_end=%d\n",
		c->lcm_brightness, c->night_begin, c->night_end);

	if (fclose(fp) != 0)
		return -1;
	return rename(tmp_path, c->state_file);
}

static void fprint_json_escaped(FILE *fp, const char *s)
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

static void write_status_file(const struct mcalite_ctx *c)
{
	char tmp_path[300];
	FILE *fp;

	if (!c->status_file[0])
		return;
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", c->status_file);
	fp = fopen(tmp_path, "w");
	if (!fp)
		return;

	fprintf(fp, "{\"adopted\":%s,\"model\":", c->adopted ? "true" : "false");
	fprint_json_escaped(fp, c->model);
	fprintf(fp, ",\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"inform_url\":",
		c->mac[0], c->mac[1], c->mac[2], c->mac[3], c->mac[4], c->mac[5]);
	fprint_json_escaped(fp, c->inform_url);
	fprintf(fp, ",\"inform_ip\":");
	fprint_json_escaped(fp, c->inform_ip);
	fprintf(fp, ",\"stun_url\":");
	fprint_json_escaped(fp, c->stun_url);
	fprintf(fp, ",\"connect_request_ip\":");
	fprint_json_escaped(fp, c->stun_mapped_ip);
	fprintf(fp, ",\"connect_request_port\":%u,\"cfgversion\":", c->stun_mapped_port);
	fprint_json_escaped(fp, c->cfgversion);
	fprintf(fp, ",\"interval\":%d,\"last_http_rc\":%d,\"last_error\":",
		c->interval_sec, c->last_http_rc);
	fprint_json_escaped(fp, c->last_error);
	fprintf(fp, ",\"locating\":%s,\"blocked_upgrades\":%u,\"last_blocked_url\":",
		c->locating ? "true" : "false", c->blocked_upgrades);
	fprint_json_escaped(fp, c->last_blocked_url);
	fprintf(fp, ",\"updated\":%lu}\n", (unsigned long)time(NULL));

	if (fclose(fp) == 0)
		rename(tmp_path, c->status_file);
}

/* --- STUN client --- */

static void stun_close(struct mcalite_ctx *c)
{
	if (c->stun_fd >= 0) {
		close(c->stun_fd);
		c->stun_fd = -1;
	}
	c->stun_host[0] = '\0';
	c->stun_port_remote = 0;
}

static void stun_configure(struct mcalite_ctx *c)
{
	char scheme[16], host[128], path[64];
	uint16_t port = UNIFI_DEFAULT_STUN_PORT;
	struct sockaddr_in bind_addr;

	if (!c->stun_url[0]) {
		stun_close(c);
		return;
	}
	if (unifi_parse_url(c->stun_url, scheme, sizeof(scheme),
			    host, sizeof(host), &port, path, sizeof(path)) != 0)
		return;

	if (c->stun_fd >= 0 && strcmp(c->stun_host, host) == 0 &&
	    c->stun_port_remote == port)
		return;

	stun_close(c);
	c->stun_fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (c->stun_fd < 0)
		return;

	memset(&bind_addr, 0, sizeof(bind_addr));
	bind_addr.sin_family = AF_INET;
	bind_addr.sin_addr.s_addr = INADDR_ANY;
	bind_addr.sin_port = 0;
	if (bind(c->stun_fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
		stun_close(c);
		return;
	}

	snprintf(c->stun_host, sizeof(c->stun_host), "%s", host);
	c->stun_port_remote = port;
	c->stun_last_send_mono = 0;
	if (c->verbose)
		fprintf(stderr, "[STUN] configured %s:%u (fd=%d)\n",
			c->stun_host, c->stun_port_remote, c->stun_fd);
}

static void stun_send_binding(struct mcalite_ctx *c)
{
	struct addrinfo hints, *res = NULL;
	char port_s[16];
	uint8_t req[UNIFI_STUN_HDR_LEN];

	if (c->stun_fd < 0 || !c->stun_host[0])
		return;

	/* Always advance monotonic timer so failed DNS lookups do not spin on every loop */
	c->stun_last_send_mono = mono_sec();

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	snprintf(port_s, sizeof(port_s), "%u", c->stun_port_remote);

	if (getaddrinfo(c->stun_host, port_s, &hints, &res) != 0 || !res)
		return;

	c->stun_server_ip = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
	if (fill_random(c->stun_txid, sizeof(c->stun_txid)) != 0) {
		freeaddrinfo(res);
		return;
	}
	unifi_stun_build_request(req, c->stun_txid);
	(void)sendto(c->stun_fd, req, sizeof(req), 0, res->ai_addr, res->ai_addrlen);
	freeaddrinfo(res);
}

static void stun_handle_rx(struct mcalite_ctx *c)
{
	uint8_t buf[512];
	struct sockaddr_in src;
	socklen_t srclen = sizeof(src);
	ssize_t n;
	char ip[32] = {0};
	uint16_t port = 0;
	int kind;

	if (c->stun_fd < 0)
		return;

	n = recvfrom(c->stun_fd, buf, sizeof(buf), MSG_DONTWAIT,
		     (struct sockaddr *)&src, &srclen);
	if (n <= 0)
		return;

	/* Ignore spoofed UDP packets that do not come from the configured STUN server */
	if (c->stun_server_ip != 0 && src.sin_addr.s_addr != c->stun_server_ip)
		return;

	kind = unifi_stun_parse_packet(buf, (size_t)n, c->stun_txid, ip, &port);
	if (kind == 1) {
		if (strcmp(c->stun_mapped_ip, ip) != 0 || c->stun_mapped_port != port) {
			if (c->verbose)
				fprintf(stderr, "[STUN] mapped %s:%u -> %s:%u\n",
					c->stun_mapped_ip, c->stun_mapped_port, ip, port);
			snprintf(c->stun_mapped_ip, sizeof(c->stun_mapped_ip), "%s", ip);
			c->stun_mapped_port = port;
			c->need_immediate_inform = true;
		}
	} else if (kind == 2) {
		if (c->verbose)
			fprintf(stderr, "[STUN] server wakeup received, triggering inform\n");
		c->notif_pending = true;
		snprintf(c->notif_reason, sizeof(c->notif_reason), "stun");
		c->need_immediate_inform = true;
	}
}

/* --- Controller setparam callback --- */

/* 1 on, 0 off, -1 not a switch value */
static int parse_switch(const char *v)
{
	if (strcmp(v, "enabled") == 0 || strcmp(v, "true") == 0 ||
	    strcmp(v, "on") == 0 || strcmp(v, "1") == 0)
		return 1;
	if (strcmp(v, "disabled") == 0 || strcmp(v, "false") == 0 ||
	    strcmp(v, "off") == 0 || strcmp(v, "0") == 0)
		return 0;
	return -1;
}

static void on_setparam_kv(const char *section, const char *key,
			   const char *val, void *user)
{
	struct mcalite_ctx *c = (struct mcalite_ctx *)user;
	int idx = 0;

	if (c->verbose) {
		if (strstr(key, "key") || strstr(key, "psk") || strstr(key, "passw"))
			fprintf(stderr, "[MCA] %s: %s = [REDACTED]\n", section, key);
		else
			fprintf(stderr, "[MCA] %s: %s = %s\n", section, key, val);
	}

	if (strcmp(key, "cfgversion") == 0) {
		if (strlen(val) == 16 && strcmp(c->cfgversion, val) != 0) {
			snprintf(c->cfgversion, sizeof(c->cfgversion), "%s", val);
			c->need_save = true;
		}
	} else if (strcmp(key, "authkey") == 0) {
		uint8_t new_key[16];
		if (unifi_hex_to_bytes(val, new_key, 16) == 0) {
			if (!c->adopted || memcmp(c->authkey, new_key, 16) != 0) {
				memcpy(c->authkey, new_key, 16);
				c->adopted = true;
				c->need_save = true;
				if (c->verbose)
					fprintf(stderr, "[MCA] adopted with new controller authkey\n");
			}
		}
	} else if (strcmp(key, "inform_url") == 0) {
		if (val[0] && strcmp(c->inform_url, val) != 0) {
			snprintf(c->inform_url, sizeof(c->inform_url), "%s", val);
			c->need_save = true;
		}
	} else if (strcmp(key, "stun_url") == 0) {
		if (strcmp(c->stun_url, val) != 0) {
			snprintf(c->stun_url, sizeof(c->stun_url), "%s", val);
			stun_configure(c);
			c->need_save = true;
		}
	} else if (strcmp(key, "led_enabled") == 0) {
		bool en = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
		if (c->led_enabled != en) {
			c->led_enabled = en;
			if (!c->locating)
				apply_locate_leds(c, false);
			c->need_save = true;
		}
	} else if (strcmp(key, "lcm.brightness") == 0 || strcmp(key, "lcm_brightness") == 0) {
		int b = atoi(val);

		if (isdigit((unsigned char)val[0]) && b >= 0 && b <= 100 && b != c->lcm_brightness) {
			c->lcm_brightness = b;
			c->led_applied = 2;	/* apply on the next tick */
			c->need_save = true;
		}
	} else if (strcmp(key, "lcm.night_mode_begins") == 0 || strcmp(key, "lcm_night_mode_begins") == 0 ||
		   strcmp(key, "lcm.night_mode_ends") == 0 || strcmp(key, "lcm_night_mode_ends") == 0) {
		int *dst = strstr(key, "begins") ? &c->night_begin : &c->night_end;
		int m = parse_clock(val);

		if (m != *dst) {
			*dst = m;
			c->led_applied = 2;
			c->need_save = true;
		}
	} else if (strcmp(key, "lcm.night_mode_enabled") == 0 || strcmp(key, "lcm_night_mode_enabled") == 0) {
		if (parse_switch(val) == 0 && (c->night_begin >= 0 || c->night_end >= 0)) {
			c->night_begin = c->night_end = -1;
			c->led_applied = 2;
			c->need_save = true;
		}
	} else if (strcmp(key, "outlet.status") == 0) {
		bool en = (strcmp(val, "enabled") == 0 ||
			   strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
		if (c->outlet_enabled != en) {
			c->outlet_enabled = en;
			c->need_save = true;
		}
	} else if (strcmp(key, "resolv.host.1.name") == 0) {
		if (val[0] && strcmp(c->hostname, val) != 0) {
			snprintf(c->hostname, sizeof(c->hostname), "%s", val);
			c->need_save = true;
		}
	} else {
		int n = 0;
		if (sscanf(key, "outlet.%d.relay_state%n", &idx, &n) == 1 &&
		    n > 0 && key[n] == '\0') {
			int base = unifi_outlet_base(c->model);
			int on = parse_switch(val);

			idx -= base;
			/* UniFi Network sends enabled/disabled. Never guess: an unknown word is not "OFF" */
			if (on < 0) {
				fprintf(stderr, "[MCA] outlet %d: unknown relay_state \"%s\" ignored\n",
					idx, val);
			} else if (base > 0 && (idx < 1 || idx > c->hw_outlets)) {
				/* Disabled PDU ports (USB 1-4, AC 13-20): ignore hardware switch and
				 * push outlet_overrides back as disabled if controller enabled them. */
				if (on > 0) {
					c->force_disabled_overrides = true;
					c->need_immediate_inform = true;
				}
			} else if (idx == 8 && c->follow8 && !base) {
				; /* driven by the outlet it follows */
			} else if (idx >= 1 && idx <= c->hw_outlets && idx <= UNIFI_MAX_OUTLETS) {
				if (idx == c->follow8 && !base)
					set_outlet_relay(c, 8, on);
				if (set_outlet_relay(c, idx, on) == 0 && c->verbose)
					fprintf(stderr, "[MCA] set outlet %d -> %s\n",
						idx, on ? "ON" : "OFF");
			}
		}
	}
}

/* --- Relay power-cycle state machine (relayctl) --- */

static void apply_relayctl(struct mcalite_ctx *c, const struct unifi_response *resp)
{
	unsigned int mask = resp->relay_index_mask >> unifi_outlet_base(c->model);
	uint64_t t = now_ms();
	int i;

	if (resp->relay_action == UNIFI_RELAY_ACT_NONE)
		return;

	if (c->follow8 && !unifi_outlet_base(c->model) && (mask & (1u << (c->follow8 - 1))))
		mask |= 1u << 7;
	for (i = 0; i < c->hw_outlets && i < UNIFI_MAX_OUTLETS; i++) {
		if (!(mask & (1u << i)))
			continue;
		if (resp->relay_action == UNIFI_RELAY_ACT_STOP) {
			if (c->cycles[i].active && c->cycles[i].currently_off)
				set_outlet_relay(c, i + 1, true);
			c->cycles[i].active = false;
			c->cycles[i].currently_off = false;
		} else {
			set_outlet_relay(c, i + 1, false);
			c->cycles[i].active = true;
			c->cycles[i].continuous = (resp->relay_action == UNIFI_RELAY_ACT_CONTINUE);
			c->cycles[i].currently_off = true;
			c->cycles[i].period_ms = resp->relay_period_ms;
			c->cycles[i].next_ms = t + resp->relay_period_ms;
		}
	}
}

static void tick_relay_cycles(struct mcalite_ctx *c)
{
	uint64_t t = now_ms();
	int i;

	for (i = 0; i < UNIFI_MAX_OUTLETS; i++) {
		struct relay_cycle *rc = &c->cycles[i];

		if (!rc->active || t < rc->next_ms)
			continue;

		if (rc->currently_off) {
			set_outlet_relay(c, i + 1, true);
			rc->currently_off = false;
			if (rc->continuous) {
				rc->next_ms = t + rc->period_ms;
			} else {
				rc->active = false;
			}
			c->need_immediate_inform = true;
		} else {
			set_outlet_relay(c, i + 1, false);
			rc->currently_off = true;
			rc->next_ms = t + rc->period_ms;
			c->need_immediate_inform = true;
		}
	}
}

/* --- Internet check (reported as "internet" by a PDU) --- */

#define INET_CHECK_MS		30000
#define INET_PING_LIMIT_MS	9000
#define INET_FAILS_FOR_LOSS	2

static bool valid_inet_host(const char *s)
{
	size_t n = strlen(s);

	if (n < 1 || n > 100 || s[0] == '-')
		return false;
	for (; *s; s++)
		if (!isalnum((unsigned char)*s) && *s != '.' && *s != '-' && *s != ':')
			return false;
	return true;
}

static void inet_result(struct mcalite_ctx *c, bool ok)
{
	int was = c->inet_state;

	if (ok) {
		c->inet_fails = 0;
		c->inet_state = 1;
	} else if (++c->inet_fails >= INET_FAILS_FOR_LOSS) {
		c->inet_state = 0;
	}
	if (c->inet_state != was) {
		fprintf(stderr, "[MCA] internet %s (ping %s)\n",
			c->inet_state ? "reachable" : "LOST", c->inet_host);
		if (was >= 0 || c->inet_state == 0)
			c->need_immediate_inform = true;
	}
}

/* Never blocks: the ping runs as a child and is collected on a later tick */
static void tick_internet(struct mcalite_ctx *c)
{
	uint64_t t = now_ms();

	if (!c->inet_host[0])
		return;
	if (c->inet_pid > 0) {
		int status = 0;
		pid_t r = waitpid(c->inet_pid, &status, WNOHANG);

		if (r == c->inet_pid || (r < 0 && errno != EINTR)) {
			c->inet_pid = 0;
			/* 127 = no ping program: say nothing instead of reporting a loss */
			if (r > 0 && !(WIFEXITED(status) && WEXITSTATUS(status) == 127))
				inet_result(c, WIFEXITED(status) && WEXITSTATUS(status) == 0);
		} else if (t - c->inet_start_ms > INET_PING_LIMIT_MS) {
			kill(c->inet_pid, SIGKILL);
		}
		return;
	}
	if (t < c->inet_next_ms)
		return;
	c->inet_next_ms = t + INET_CHECK_MS;
	c->inet_start_ms = t;
	c->inet_pid = fork();
	if (c->inet_pid == 0) {
		int fd = open("/dev/null", O_RDWR);
		char *av[] = { "ping", "-q", "-c", "2", "-W", "2", c->inet_host, NULL };

		if (fd >= 0) {
			dup2(fd, 0);
			dup2(fd, 1);
			dup2(fd, 2);
		}
		for (fd = 3; fd < 64; fd++)
			close(fd);
		execvp("ping", av);
		_exit(127);
	}
	if (c->inet_pid < 0)
		c->inet_pid = 0;
}

/* --- HTTP POST /inform transport --- */

static int send_all(int fd, const uint8_t *buf, size_t len)
{
	size_t sent = 0;

	while (sent < len) {
		ssize_t n = send(fd, buf + sent, len - sent, 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		sent += (size_t)n;
	}
	return 0;
}

static int http_post_inform(struct mcalite_ctx *c,
			    const uint8_t *body, size_t body_len,
			    uint8_t *resp_buf, size_t resp_cap, size_t *resp_len,
			    int *http_status)
{
	char scheme[16], host[128], path[128], port_s[16];
	uint16_t port = UNIFI_DEFAULT_INFORM_PORT;
	struct addrinfo hints, *res = NULL;
	struct timeval tv;
	char hdr[512];
	int fd = -1, hdr_len;
	uint8_t raw[MAX_HTTP_BUF];
	size_t raw_len = 0;
	char *hdr_end;
	size_t hbytes, blen;
	int status = 0;

	if (unifi_parse_url(c->inform_url, scheme, sizeof(scheme),
			    host, sizeof(host), &port, path, sizeof(path)) != 0 ||
	    strcmp(scheme, "http") != 0) {
		snprintf(c->last_error, sizeof(c->last_error), "Invalid HTTP URL");
		c->last_error_code = 1;
		return -1;
	}

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	snprintf(port_s, sizeof(port_s), "%u", port);

	if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res) {
		snprintf(c->last_error, sizeof(c->last_error), "Unable to resolve");
		c->last_error_code = 2;
		return -2;
	}

	{
		struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
		snprintf(c->inform_ip, sizeof(c->inform_ip), "%s", inet_ntoa(sin->sin_addr));
	}

	fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
	if (fd < 0) {
		freeaddrinfo(res);
		return -3;
	}

	tv.tv_sec = HTTP_TIMEOUT_SEC;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	if (connect(fd, res->ai_addr, res->ai_addrlen) < 0) {
		close(fd);
		freeaddrinfo(res);
		snprintf(c->last_error, sizeof(c->last_error), "Unreachable");
		c->last_error_code = 3;
		return -4;
	}
	freeaddrinfo(res);

	hdr_len = snprintf(hdr, sizeof(hdr),
			   "POST %s HTTP/1.1\r\n"
			   "Host: %s:%u\r\n"
			   "Accept: */*\r\n"
			   "User-Agent: AirControl Agent v1.0\r\n"
			   "Content-Type: application/x-binary\r\n"
			   "Content-Length: %zu\r\n"
			   "Connection: Close\r\n\r\n",
			   path, host, port, body_len);

	if (send_all(fd, (const uint8_t *)hdr, (size_t)hdr_len) != 0 ||
	    send_all(fd, body, body_len) != 0) {
		close(fd);
		snprintf(c->last_error, sizeof(c->last_error), "Timeout");
		c->last_error_code = 4;
		return -5;
	}

	while (raw_len < sizeof(raw) - 1) {
		ssize_t n = recv(fd, raw + raw_len, sizeof(raw) - 1 - raw_len, 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;
		raw_len += (size_t)n;
	}
	close(fd);
	raw[raw_len] = '\0';

	if (raw_len < 12 || strncmp((char *)raw, "HTTP/", 5) != 0) {
		snprintf(c->last_error, sizeof(c->last_error), "Timeout");
		c->last_error_code = 5;
		return -6;
	}

	if (sscanf((char *)raw, "HTTP/%*d.%*d %d", &status) != 1)
		return -7;
	*http_status = status;

	hdr_end = strstr((char *)raw, "\r\n\r\n");
	if (!hdr_end)
		return -8;

	hbytes = (size_t)((uint8_t *)hdr_end - raw) + 4;
	blen = raw_len - hbytes;
	*hdr_end = '\0';

	if (strstr((char *)raw, "Transfer-Encoding: chunked") ||
	    strstr((char *)raw, "transfer-encoding: chunked")) {
		const uint8_t *p = raw + hbytes;
		const uint8_t *end = raw + raw_len;
		size_t out_n = 0;

		while (p < end) {
			char *crlf = strstr((char *)p, "\r\n");
			unsigned long csz;
			if (!crlf || (const uint8_t *)crlf >= end)
				break;
			if (!isxdigit((unsigned char)*p))
				return -9;
			csz = strtoul((const char *)p, NULL, 16);
			p = (const uint8_t *)crlf + 2;
			if (csz == 0)
				break;
			if (csz > (size_t)(end - p) || csz > resp_cap - out_n)
				return -9;
			memcpy(resp_buf + out_n, p, csz);
			out_n += csz;
			p += csz;
			if (p + 2 <= end && p[0] == '\r' && p[1] == '\n')
				p += 2;
		}
		*resp_len = out_n;
		return 0;
	}

	if (blen > resp_cap)
		return -9;

	memcpy(resp_buf, raw + hbytes, blen);
	*resp_len = blen;
	return 0;
}

static int perform_inform(struct mcalite_ctx *c)
{
	struct unifi_inform_state st;
	char json_tx[MAX_JSON_BUF];
	uint8_t pkt_tx[MAX_JSON_BUF + 64];
	uint8_t pkt_rx[MAX_HTTP_BUF];
	uint8_t json_rx[MAX_JSON_BUF];
	uint8_t iv[16];
	size_t json_tx_len = 0, pkt_tx_len = 0, pkt_rx_len = 0, json_rx_len = 0;
	int http_rc = 0, rc;
	struct unifi_response resp;
	struct unifi_kv_callback kv_cb = { .on_kv = on_setparam_kv, .ctx = c };

	refresh_net_info(c);

	memset(&st, 0, sizeof(st));
	memcpy(st.mac, c->mac, 6);
	snprintf(st.ip, sizeof(st.ip), "%s", c->ip);
	snprintf(st.hostname, sizeof(st.hostname), "%s", c->hostname);
	snprintf(st.model, sizeof(st.model), "%s", c->model);
	snprintf(st.model_display, sizeof(st.model_display), "%s", c->model_display);
	snprintf(st.version, sizeof(st.version), "2.2.6.946");
	snprintf(st.bootrom_version, sizeof(st.bootrom_version), "2.0.6-2.0.17-1");
	snprintf(st.required_version, sizeof(st.required_version), "2.1.3");
	snprintf(st.cfgversion, sizeof(st.cfgversion), "%s", c->cfgversion);
	snprintf(st.inform_url, sizeof(st.inform_url), "%s", c->inform_url);
	snprintf(st.inform_ip, sizeof(st.inform_ip), "%s", c->inform_ip);
	snprintf(st.stun_ip, sizeof(st.stun_ip), "%s", c->stun_mapped_ip);
	st.stun_port = c->stun_mapped_port;
	st.hw_caps = UNIFI_HW_CAPS_UP6;
	st.board_rev = 1;
	st.country_code = 840;
	st.manufacturer_id = 4;
	st.uptime = read_uptime_sec();
	st.now_epoch = (uint32_t)time(NULL);
	read_mem_stats(&st.mem_total, &st.mem_used);
	st.rssi = -45;
	st.is_default = !c->adopted;
	st.locating = c->locating;
	st.internet = c->inet_host[0] ? c->inet_state : -1;
	st.outlet_enabled = c->outlet_enabled;
	st.inform_as_notif = c->notif_pending;
	if (c->notif_pending)
		snprintf(st.notif_reason, sizeof(st.notif_reason), "%s", c->notif_reason);
	st.last_error_code = c->last_error_code;
	snprintf(st.last_error, sizeof(st.last_error), "%s", c->last_error);
	st.num_outlets = detect_outlets(c, st.outlets);
	if (st.num_outlets < 0) {
		/* Say nothing rather than report made-up outlet states to the controller */
		snprintf(c->last_error, sizeof(c->last_error), "No data from mfid");
		c->last_error_code = 7;
		write_status_file(c);
		return -3;
	}
	c->hw_outlets = st.num_outlets;
	if (unifi_outlet_base(c->model)) {
		snprintf(st.model_display, sizeof(st.model_display), "USP PDU Pro");
		snprintf(st.version, sizeof(st.version), "7.2.123.16565");
		snprintf(st.required_version, sizeof(st.required_version), "5.28.0");
	}
	/* Only once adopted, and only for a local switch or disabled PDU port sync */
	st.report_overrides = c->adopted && (c->local_change || c->force_disabled_overrides);
	c->informed_relays = relay_mask(st.outlets, st.num_outlets);
	c->informed_once = true;

	if (unifi_build_inform_json(&st, json_tx, sizeof(json_tx), &json_tx_len) != 0)
		return -1;

	if (fill_random(iv, sizeof(iv)) != 0) {
		snprintf(c->last_error, sizeof(c->last_error), "RNG failure");
		c->last_error_code = 6;
		return -2;
	}
	if (unifi_tnbu_encode(c->mac, iv, c->authkey,
			      (const uint8_t *)json_tx, json_tx_len,
			      pkt_tx, sizeof(pkt_tx), &pkt_tx_len) != 0)
		return -2;

	if (c->verbose)
		fprintf(stderr, "[MCA] POST %s (json=%zu B, tnbu=%zu B, adopted=%d)\n",
			c->inform_url, json_tx_len, pkt_tx_len, c->adopted);

	rc = http_post_inform(c, pkt_tx, pkt_tx_len,
			      pkt_rx, sizeof(pkt_rx), &pkt_rx_len, &http_rc);
	c->last_http_rc = http_rc;

	if (rc != 0) {
		c->fail_count++;
		write_status_file(c);
		return rc;
	}

	if (http_rc == 400) {
		snprintf(c->last_error, sizeof(c->last_error), "Server Reject");
		c->last_error_code = 400;
		c->fail_count++;
		write_status_file(c);
		return -10;
	}
	if (http_rc == 404) {
		snprintf(c->last_error, sizeof(c->last_error), "Not Adopted");
		c->last_error_code = 404;
		c->fail_count++;
		write_status_file(c);
		return -11;
	}
	if (http_rc == 503) {
		snprintf(c->last_error, sizeof(c->last_error), "Server Busy");
		c->last_error_code = 503;
		c->fail_count++;
		write_status_file(c);
		return -12;
	}
	if (http_rc != 200) {
		snprintf(c->last_error, sizeof(c->last_error), "HTTP %d", http_rc);
		c->last_error_code = http_rc;
		c->fail_count++;
		write_status_file(c);
		return -13;
	}

	/* Decode TNBU AES-128-GCM controller response */
	rc = unifi_tnbu_decode(pkt_rx, pkt_rx_len, c->mac, c->authkey,
			       json_rx, sizeof(json_rx), &json_rx_len);
	if (rc != 0) {
		snprintf(c->last_error, sizeof(c->last_error), "Decrypt Error");
		c->last_error_code = 20;
		c->fail_count++;
		if (c->verbose)
			fprintf(stderr, "[MCA] response decode error %d\n", rc);
		write_status_file(c);
		return -14;
	}

	if (st.report_overrides) {
		c->local_change = false;
		c->force_disabled_overrides = false;
	}
	c->fail_count = 0;
	c->last_error_code = 0;
	c->last_error[0] = '\0';
	c->notif_pending = false;
	c->notif_reason[0] = '\0';

	if (c->verbose)
		fprintf(stderr, "[MCA] resp %zu B: %.700s\n", json_rx_len,
			strstr((const char *)json_rx, "_cfg") ? "(configuration, listed below)" :
								   (const char *)json_rx);

	if (unifi_parse_response_json((const char *)json_rx, &resp, &kv_cb) != 0) {
		write_status_file(c);
		return -15;
	}

	if (resp.interval > 0) {
		if (resp.interval < 2)
			resp.interval = 2;
		if (resp.interval > 300)
			resp.interval = 300;
		c->interval_sec = resp.interval;
	}

	if (resp.type == UNIFI_RESP_SETPARAM) {
		if (c->need_save) {
			if (save_state(c) == 0)
				c->need_save = false;
			c->notif_pending = true;
			snprintf(c->notif_reason, sizeof(c->notif_reason), "setparam");
			c->need_immediate_inform = true;
		}
	} else if (resp.type == UNIFI_RESP_CMD) {
		switch (resp.cmd) {
		case UNIFI_CMD_RELAYCTL:
			apply_relayctl(c, &resp);
			c->need_immediate_inform = true;
			break;
		case UNIFI_CMD_SET_LOCATE:
			c->locating = true;
			apply_locate_leds(c, true);
			c->need_immediate_inform = true;
			break;
		case UNIFI_CMD_UNSET_LOCATE:
			c->locating = false;
			apply_locate_leds(c, false);
			c->need_immediate_inform = true;
			break;
		case UNIFI_CMD_SET_ADOPT: {
			uint8_t key[16];

			if (unifi_hex_to_bytes(resp.adopt_key, key, 16) != 0)
				break;
			memcpy(c->authkey, key, 16);
			c->adopted = true;
			if (strncmp(resp.adopt_uri, "http://", 7) == 0)
				snprintf(c->inform_url, sizeof(c->inform_url), "%s", resp.adopt_uri);
			if (save_state(c) != 0)
				c->need_save = true;
			c->need_immediate_inform = true;
			break;
		}
		case UNIFI_CMD_SETDEFAULT:
			unlink(c->state_file);
			c->adopted = false;
			memcpy(c->authkey, UNIFI_DEFAULT_AUTHKEY, 16);
			c->cfgversion[0] = '\0';
			snprintf(c->inform_url, sizeof(c->inform_url), "%s",
				 c->default_inform_url);
			stun_close(c);
			c->stun_url[0] = '\0';
			c->need_immediate_inform = true;
			break;
		case UNIFI_CMD_REBOOT:
			if (c->allow_sys_actions) {
				if (system("reboot") != 0)
					fprintf(stderr, "[MCA] reboot failed\n");
			} else {
				fprintf(stderr, "[MCA] reboot requested (dry-run)\n");
			}
			break;
		case UNIFI_CMD_UPGRADE:
			c->blocked_upgrades++;
			snprintf(c->last_blocked_url, sizeof(c->last_blocked_url),
				 "%s", resp.upgrade_url);
			fprintf(stderr, "[MCA] upgrade requested: %s (BLOCKED on GPL build to protect hardware)\n",
				resp.upgrade_url);
			snprintf(c->last_error, sizeof(c->last_error),
				 "Blocked UniFi firmware push");
			break;
		default:
			break;
		}
	}

	write_status_file(c);
	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  --inform-url URL     UniFi inform URL (default http://unifi:8080/inform)\n"
		"  --iface IFACE        Network interface for MAC/IP (default auto)\n"
		"  --mac AA:BB:CC:DD:EE:FF  Override device MAC\n"
		"  --model MODEL        UniFi model code (default UP6)\n"
		"  --metering 0|1       Report PL7223 power metering in outlet_table (default 1)\n"
		"  --interval SEC       Initial inform interval in seconds (default 10)\n"
		"  --follow8 N          Outlet 8 copies UniFi's actions on outlet N (1..7, 0 = off)\n"
		"  --proc-dir DIR       Power procfs directory (default /proc/power)\n"
		"  --state-file FILE    Persistent adoption state file (default /etc/mfi/mcalite.state)\n"
		"  --status-file FILE   Live JSON status file (default /var/run/mfi-mcalite.status)\n"
		"  --names-file FILE    Custom outlet names file (default /etc/mfi/outlet_names.conf)\n"
		"  --led-dir DIR        Sysfs LEDs directory (default /sys/class/leds)\n"
		"  --no-sys-actions     Disable reboot system call (for testing)\n"
		"  --once               Send one inform and exit\n"
		"  --verbose            Log protocol activity to stderr\n",
		prog);
}

int main(int argc, char **argv)
{
	struct mcalite_ctx ctx;
	int i;
	uint64_t next_inform_mono = 0;

	memset(&ctx, 0, sizeof(ctx));
	snprintf(ctx.proc_dir, sizeof(ctx.proc_dir), "/proc/power");
	snprintf(ctx.state_file, sizeof(ctx.state_file), "/etc/mfi/mcalite.state");
	snprintf(ctx.status_file, sizeof(ctx.status_file), "/var/run/mfi-mcalite.status");
	snprintf(ctx.names_file, sizeof(ctx.names_file), "/etc/mfi/outlet_names.conf");
	snprintf(ctx.led_dir, sizeof(ctx.led_dir), "/sys/class/leds");
	snprintf(ctx.model, sizeof(ctx.model), "UP6");
	snprintf(ctx.model_display, sizeof(ctx.model_display),
		 "UniFi Smart Power 6-Port Power Strip");
	snprintf(ctx.default_inform_url, sizeof(ctx.default_inform_url),
		 "http://%s:%d%s", UNIFI_DEFAULT_INFORM_HOST,
		 UNIFI_DEFAULT_INFORM_PORT, UNIFI_DEFAULT_INFORM_PATH);
	snprintf(ctx.inform_url, sizeof(ctx.inform_url), "%s", ctx.default_inform_url);
	snprintf(ctx.hostname, sizeof(ctx.hostname), "mPower-GPL");
	ctx.has_metering = true;
	ctx.allow_sys_actions = true;
	ctx.hw_outlets = UNIFI_MAX_OUTLETS;
	ctx.interval_sec = 10;
	ctx.stun_fd = -1;
	ctx.inet_state = -1;
	ctx.lcm_brightness = 100;
	ctx.night_begin = ctx.night_end = -1;
	ctx.led_applied = -1;

	srand((unsigned int)time(NULL) ^ (unsigned int)getpid());

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--inform-url") == 0 && i + 1 < argc) {
			snprintf(ctx.default_inform_url, sizeof(ctx.default_inform_url),
				 "%s", argv[++i]);
			snprintf(ctx.inform_url, sizeof(ctx.inform_url),
				 "%s", ctx.default_inform_url);
		} else if (strcmp(argv[i], "--iface") == 0 && i + 1 < argc) {
			snprintf(ctx.iface, sizeof(ctx.iface), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--mac") == 0 && i + 1 < argc) {
			unsigned int m[6];
			if (sscanf(argv[++i], "%x:%x:%x:%x:%x:%x",
				   &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) == 6) {
				int k;
				for (k = 0; k < 6; k++)
					ctx.mac[k] = (uint8_t)m[k];
				ctx.mac_override = true;
			}
		} else if (strcmp(argv[i], "--model") == 0 && i + 1 < argc) {
			snprintf(ctx.model, sizeof(ctx.model), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--metering") == 0 && i + 1 < argc) {
			ctx.has_metering = (atoi(argv[++i]) != 0);
		} else if (strcmp(argv[i], "--interval") == 0 && i + 1 < argc) {
			ctx.interval_sec = atoi(argv[++i]);
			if (ctx.interval_sec < 2)
				ctx.interval_sec = 2;
		} else if (strcmp(argv[i], "--internet-host") == 0 && i + 1 < argc) {
			i++;
			if (valid_inet_host(argv[i]))
				snprintf(ctx.inet_host, sizeof(ctx.inet_host), "%s", argv[i]);
		} else if (strcmp(argv[i], "--follow8") == 0 && i + 1 < argc) {
			ctx.follow8 = atoi(argv[++i]);
			if (ctx.follow8 < 1 || ctx.follow8 > 7)
				ctx.follow8 = 0;
		} else if (strcmp(argv[i], "--proc-dir") == 0 && i + 1 < argc) {
			snprintf(ctx.proc_dir, sizeof(ctx.proc_dir), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--state-file") == 0 && i + 1 < argc) {
			snprintf(ctx.state_file, sizeof(ctx.state_file), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--status-file") == 0 && i + 1 < argc) {
			snprintf(ctx.status_file, sizeof(ctx.status_file), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--names-file") == 0 && i + 1 < argc) {
			snprintf(ctx.names_file, sizeof(ctx.names_file), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--led-dir") == 0 && i + 1 < argc) {
			snprintf(ctx.led_dir, sizeof(ctx.led_dir), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--no-sys-actions") == 0) {
			ctx.allow_sys_actions = false;
		} else if (strcmp(argv[i], "--once") == 0) {
			ctx.once_mode = true;
		} else if (strcmp(argv[i], "--verbose") == 0) {
			ctx.verbose = true;
		} else {
			usage(argv[0]);
			return 1;
		}
	}

	signal(SIGINT, handle_sig);
	signal(SIGTERM, handle_sig);
	signal(SIGUSR1, handle_sig);
	signal(SIGPIPE, SIG_IGN);

	ctx.poll_sec = ctx.interval_sec;
	load_state(&ctx);
	/* Sync live boot relay states and force unpopulated PDU ports (1-4, 13-20) disabled */
	if (ctx.adopted && !ctx.once_mode)
		ctx.force_disabled_overrides = true;
	/* LED settings from the controller that are not the default: put them into effect again */
	if (!ctx.led_enabled || ctx.lcm_brightness != 100 || ctx.night_begin >= 0)
		ctx.led_applied = 2;
	stun_configure(&ctx);

	if (ctx.once_mode) {
		int rc = perform_inform(&ctx);
		stun_close(&ctx);
		return rc == 0 ? 0 : 1;
	}

	while (!g_stop) {
		uint64_t now_m = mono_sec();
		fd_set rfds;
		struct timeval tv;
		int maxfd = -1, sel;

		if (ctx.stun_fd >= 0 &&
		    (ctx.stun_last_send_mono == 0 || (now_m - ctx.stun_last_send_mono) >= STUN_REFRESH_SEC))
			stun_send_binding(&ctx);

		tick_relay_cycles(&ctx);
		tick_internet(&ctx);
		tick_leds(&ctx);
		watch_relays(&ctx, now_m);

		if (g_poke) {
			g_poke = 0;
			ctx.notif_pending = true;
			snprintf(ctx.notif_reason, sizeof(ctx.notif_reason), "event");
			ctx.need_immediate_inform = true;
		}

		if ((ctx.need_immediate_inform && (now_m - ctx.last_inform_mono) >= 1) ||
		    now_m >= next_inform_mono) {
			int backoff;
			ctx.need_immediate_inform = false;
			(void)perform_inform(&ctx);
			ctx.last_inform_mono = mono_sec();
			backoff = ctx.interval_sec;
			/*
			 * The controller asks for 35+ s and relies on STUN to wake us up for a
			 * command. Without a working STUN mapping a click in the UI would wait
			 * that long, so keep polling at the configured rate.
			 */
			if (ctx.stun_mapped_port == 0 && backoff > ctx.poll_sec)
				backoff = ctx.poll_sec;
			if (ctx.fail_count > 3 && backoff < 30)
				backoff = 30;
			next_inform_mono = ctx.last_inform_mono + (uint64_t)backoff;
		}

		FD_ZERO(&rfds);
		if (ctx.stun_fd >= 0) {
			FD_SET(ctx.stun_fd, &rfds);
			maxfd = ctx.stun_fd;
		}

		tv.tv_sec = 0;
		tv.tv_usec = 250000; /* 250 ms tick for responsive relayctl & STUN */
		sel = select(maxfd + 1, maxfd >= 0 ? &rfds : NULL, NULL, NULL, &tv);
		if (sel > 0 && ctx.stun_fd >= 0 && FD_ISSET(ctx.stun_fd, &rfds))
			stun_handle_rx(&ctx);
	}

	if (ctx.inet_pid > 0)
		kill(ctx.inet_pid, SIGKILL);
	/* Clean exit: restore any outlet currently held OFF by an active relayctl cycle */
	for (i = 0; i < UNIFI_MAX_OUTLETS; i++) {
		if (ctx.cycles[i].active && ctx.cycles[i].currently_off)
			set_outlet_relay(&ctx, i + 1, true);
	}

	stun_close(&ctx);
	return 0;
}
