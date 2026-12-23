/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * mfi_common.h - Shared calibration math and procfs helpers for Ubiquiti mFi
 */

#ifndef MFI_COMMON_H
#define MFI_COMMON_H

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>

/*
 * Hardware isolation contract
 * ---------------------------
 * mfid is the ONLY process that touches /proc/power, /proc/analog and /proc/gpio.
 *   readers: use the KV store below (tmpfs, replaced atomically by rename)
 *   writers: send one text command to MFI_SOCK. mfid replies "ok" only after the
 *            hardware was written AND the KV store was refreshed, so a read that
 *            follows an acknowledged write can never return the old state.
 */
#define MFI_KV_JSON		"/var/run/mfi-cache.json"
#define MFI_KV_FILE		"/var/run/mfi-cache.kv"
#define MFI_SOCK		"/var/run/mfid.sock"

#define MFI_MAX_OUTLETS		8
#define MFI_MAX_ANALOG		4
#define MFI_MAX_DIGITAL_IN	5
#define MFI_MAX_DIGITAL_OUT	8

/* Exact PL7223 scaling constants */
#define PL7223_V_SCALE		(1.0 / 4194304.0)	/* 2^-22 V/LSB */
#define PL7223_I_SCALE		(1.0 / 16777216.0)	/* 2^-24 A/LSB */
#define PL7223_P_SCALE		(1.0 / 16777216.0)	/* 2^-24 W/LSB */
#define PL7223_WH_PER_PULSE	0.3125			/* 1000 Wh / 3200 imp */

#define PL7223_V_MIN		10.0
#define PL7223_V_MAX		260.0
#define PL7223_I_MIN		0.02
#define PL7223_I_MAX		50.0
#define PL7223_P_MIN		1.0
#define PL7223_P_MAX		6000.0
#define PL7223_PF_MIN_WATTS	1.5

struct mfi_power_metrics {
	double v_rms;
	double i_rms;
	double active_pwr;
	double pf;
	double energy_wh;
	bool valid;
};

static inline void mfi_scale_pl7223(uint64_t raw_v, uint64_t raw_i,
				    uint64_t raw_p, uint64_t cf_count,
				    struct mfi_power_metrics *out)
{
	double v, i, p, pf;

	memset(out, 0, sizeof(*out));
	out->valid = true;

	/* Mask to 48-bit unsigned; sign bit 47 on active power means negative/noise */
	raw_v &= 0xffffffffffffULL;
	raw_i &= 0xffffffffffffULL;
	raw_p &= 0xffffffffffffULL;
	if (raw_p & (1ULL << 47))
		raw_p = 0;

	v = (double)raw_v * PL7223_V_SCALE;
	i = (double)raw_i * PL7223_I_SCALE;
	p = (double)raw_p * PL7223_P_SCALE;

	if (v > PL7223_V_MAX) {
		out->valid = false;
		v = 0.0;
	} else if (v < PL7223_V_MIN) {
		v = 0.0;
	}

	if (i > PL7223_I_MAX) {
		out->valid = false;
		i = 0.0;
	} else if (i < PL7223_I_MIN) {
		i = 0.0;
	}

	if (p > PL7223_P_MAX) {
		out->valid = false;
		p = 0.0;
	} else if (p < PL7223_P_MIN) {
		p = 0.0;
	}

	if (p >= PL7223_PF_MIN_WATTS && v > 0.0 && i > 0.0) {
		pf = p / (v * i);
		if (pf > 1.0)
			pf = 1.0;
		if (pf < 0.0)
			pf = 0.0;
	} else {
		pf = 0.0;
	}

	out->v_rms = v;
	out->i_rms = i;
	out->active_pwr = p;
	out->pf = pf;
	out->energy_wh = (double)cf_count * PL7223_WH_PER_PULSE;
}

static inline int mfi_read_str(const char *path, char *buf, size_t sz)
{
	FILE *fp = fopen(path, "r");
	size_t n;

	if (!fp)
		return -errno;
	if (!fgets(buf, (int)sz, fp)) {
		fclose(fp);
		return -EIO;
	}
	fclose(fp);
	n = strlen(buf);
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
	return 0;
}

static inline int mfi_write_str(const char *path, const char *val)
{
	FILE *fp = fopen(path, "w");
	int rc;

	if (!fp)
		return -errno;
	rc = fputs(val, fp);
	if (fclose(fp) != 0 || rc == EOF)
		return -EIO;
	return 0;
}

static inline int mfi_read_u64(const char *path, uint64_t *val)
{
	char buf[64];
	char *end = NULL;
	int rc = mfi_read_str(path, buf, sizeof(buf));
	if (rc)
		return rc;
	*val = strtoull(buf, &end, 0);
	return (end && end != buf) ? 0 : -EINVAL;
}

static inline int mfi_read_double(const char *path, double *val)
{
	char buf[64];
	char *end = NULL;
	int rc = mfi_read_str(path, buf, sizeof(buf));
	if (rc)
		return rc;
	*val = strtod(buf, &end);
	return (end && end != buf) ? 0 : -EINVAL;
}

static inline int mfi_read_int(const char *path, int *val)
{
	char buf[64];
	char *end = NULL;
	int rc = mfi_read_str(path, buf, sizeof(buf));
	if (rc)
		return rc;
	*val = (int)strtol(buf, &end, 0);
	return (end && end != buf) ? 0 : -EINVAL;
}

static inline uint64_t mfi_mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

/* KV data older than this is not trustworthy (three missed polls plus slack) */
static inline uint64_t mfi_stale_after_ms(unsigned int interval_sec)
{
	return (uint64_t)interval_sec * 3000ULL + 4000ULL;
}

/*
 * Send one command line to mfid and wait for the acknowledgement.
 * Returns 0 on "ok", an HTTP-style code (400, 409, ...) if mfid refused the command
 * (text in msg), or a negative errno if mfid cannot be reached.
 */
static inline int mfid_request(const char *sock_path, const char *cmd,
			       char *msg, size_t msg_sz)
{
	struct sockaddr_un sa;
	struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
	char buf[192];
	size_t len = strlen(cmd), got = 0;
	int fd, code = 0, off = 0;

	if (msg_sz)
		msg[0] = '\0';
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sock_path);
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	if (send(fd, cmd, len, MSG_NOSIGNAL) != (ssize_t)len ||
	    send(fd, "\n", 1, MSG_NOSIGNAL) != 1) {
		close(fd);
		return -EIO;
	}
	while (got < sizeof(buf) - 1) {
		ssize_t n = recv(fd, buf + got, sizeof(buf) - 1 - got, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		got += (size_t)n;
	}
	close(fd);
	buf[got] = '\0';
	while (got > 0 && buf[got - 1] == '\n')
		buf[--got] = '\0';

	if (!strcmp(buf, "ok"))
		return 0;
	if (sscanf(buf, "err %d %n", &code, &off) == 1 && code > 0 && off > 0) {
		snprintf(msg, msg_sz, "%s", buf + off);
		return code;
	}
	return -ETIMEDOUT;
}

#endif /* MFI_COMMON_H */
