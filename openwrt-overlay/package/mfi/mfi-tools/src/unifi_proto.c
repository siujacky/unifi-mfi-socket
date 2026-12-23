/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * unifi_proto.c - UniFi mcalite (UP6-compatible) wire protocol library
 */

#include "unifi_proto.h"
#include "unifi_gcm.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

const uint8_t UNIFI_DEFAULT_AUTHKEY[16] = {
	0xba, 0x86, 0xf2, 0xbb, 0xe1, 0x07, 0xc7, 0xc5,
	0x7e, 0xb5, 0xf2, 0x69, 0x07, 0x75, 0xc7, 0x12
};

static void put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v);
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)(v);
}

static uint16_t get_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | ((uint32_t)p[3]);
}

int unifi_tnbu_encode(const uint8_t mac[6],
		      const uint8_t iv[16],
		      const uint8_t key[16],
		      const uint8_t *plaintext, size_t pt_len,
		      uint8_t *out, size_t out_cap, size_t *out_len)
{
	size_t payload_len = pt_len + UNIFI_GCM_TAG_LEN;
	size_t total = UNIFI_TNBU_HDR_LEN + payload_len;

	if (!mac || !iv || !key || !out || !out_len)
		return -1;
	if (total > out_cap)
		return -2;

	/* 40-byte big-endian TNBU header (also authenticated as GCM AAD) */
	out[0] = UNIFI_TNBU_MAGIC_0;
	out[1] = UNIFI_TNBU_MAGIC_1;
	out[2] = UNIFI_TNBU_MAGIC_2;
	out[3] = UNIFI_TNBU_MAGIC_3;
	put_be32(out + 4, UNIFI_PKT_VERSION);
	memcpy(out + 8, mac, 6);
	put_be16(out + 14, UNIFI_FLAGS_MCALITE_GCM);
	memcpy(out + 16, iv, 16);
	put_be32(out + 32, UNIFI_DATA_VERSION);
	put_be32(out + 36, (uint32_t)payload_len);

	unifi_aes128_gcm_encrypt(key, iv, 16,
				 out, UNIFI_TNBU_HDR_LEN,
				 plaintext, pt_len,
				 out + UNIFI_TNBU_HDR_LEN,
				 out + UNIFI_TNBU_HDR_LEN + pt_len);

	*out_len = total;
	return 0;
}

int unifi_tnbu_decode(const uint8_t *pkt, size_t pkt_len,
		      const uint8_t expected_mac[6],
		      const uint8_t key[16],
		      uint8_t *out_pt, size_t out_cap, size_t *out_pt_len)
{
	uint32_t pkt_ver, data_ver, payload_len;
	uint16_t flags;
	size_t ct_len;

	if (!pkt || !key || !out_pt || !out_pt_len)
		return -1;
	if (pkt_len < UNIFI_TNBU_HDR_LEN + UNIFI_GCM_TAG_LEN)
		return -2;

	if (pkt[0] != UNIFI_TNBU_MAGIC_0 || pkt[1] != UNIFI_TNBU_MAGIC_1 ||
	    pkt[2] != UNIFI_TNBU_MAGIC_2 || pkt[3] != UNIFI_TNBU_MAGIC_3)
		return -3;

	pkt_ver = get_be32(pkt + 4);
	if (pkt_ver != UNIFI_PKT_VERSION)
		return -4;

	if (expected_mac && memcmp(pkt + 8, expected_mac, 6) != 0)
		return -5;

	flags = get_be16(pkt + 14);
	if (flags != UNIFI_FLAGS_MCALITE_GCM)
		return -6;

	data_ver = get_be32(pkt + 32);
	if (data_ver != UNIFI_DATA_VERSION)
		return -7;

	payload_len = get_be32(pkt + 36);
	if (payload_len < UNIFI_GCM_TAG_LEN ||
	    (size_t)payload_len != pkt_len - UNIFI_TNBU_HDR_LEN)
		return -8;

	ct_len = payload_len - UNIFI_GCM_TAG_LEN;
	if (ct_len + 1 > out_cap)
		return -9;

	if (unifi_aes128_gcm_decrypt(key, pkt + 16, 16,
				     pkt, UNIFI_TNBU_HDR_LEN,
				     pkt + UNIFI_TNBU_HDR_LEN, ct_len,
				     pkt + UNIFI_TNBU_HDR_LEN + ct_len,
				     out_pt) != 0)
		return -10;

	out_pt[ct_len] = '\0';
	*out_pt_len = ct_len;
	return 0;
}

/* Safe JSON string append helper */
struct jbuf {
	char *p;
	size_t len;
	size_t cap;
	bool overflow;
};

static void jb_printf(struct jbuf *jb, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (jb->overflow)
		return;
	va_start(ap, fmt);
	n = vsnprintf(jb->p + jb->len, jb->cap - jb->len, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= jb->cap - jb->len) {
		jb->overflow = true;
		return;
	}
	jb->len += (size_t)n;
}

static void jb_escaped_str(struct jbuf *jb, const char *s)
{
	const unsigned char *u = (const unsigned char *)(s ? s : "");

	jb_printf(jb, "\"");
	while (*u && !jb->overflow) {
		if (*u == '"' || *u == '\\')
			jb_printf(jb, "\\%c", *u);
		else if (*u >= 0x20 && *u < 0x7f)
			jb_printf(jb, "%c", *u);
		u++;
	}
	jb_printf(jb, "\"");
}

int unifi_outlet_base(const char *model)
{
	return strcmp(model, UNIFI_MODEL_PDU) == 0 ? UNIFI_PDU_FIRST_AC - 1 : 0;
}

int unifi_build_inform_json(const struct unifi_inform_state *st,
			    char *buf, size_t cap, size_t *out_len)
{
	struct jbuf jb = { .p = buf, .len = 0, .cap = cap, .overflow = false };
	bool pdu;
	int i, base;
	double total_w = 0;

	if (!st || !buf || cap < 256)
		return -1;
	base = unifi_outlet_base(st->model);
	pdu = base > 0;

	jb_printf(&jb, "{");
	jb_printf(&jb, "\"bootrom_version\":");
	jb_escaped_str(&jb, st->bootrom_version[0] ? st->bootrom_version : "2.0.6-2.0.17-1");
	jb_printf(&jb, ",\"cfgversion\":");
	jb_escaped_str(&jb, st->cfgversion);
	jb_printf(&jb, ",\"connect_request_ip\":");
	jb_escaped_str(&jb, st->stun_ip);
	if (st->stun_port > 0)
		jb_printf(&jb, ",\"connect_request_port\":\"%u\"", st->stun_port);
	else
		jb_printf(&jb, ",\"connect_request_port\":\"\"");

	jb_printf(&jb, ",\"default\":%s", st->is_default ? "true" : "false");
	jb_printf(&jb, ",\"hostname\":");
	jb_escaped_str(&jb, st->hostname[0] ? st->hostname : "USP-Strip");
	jb_printf(&jb, ",\"if_table\":[]");
	jb_printf(&jb, ",\"inform_url\":");
	jb_escaped_str(&jb, st->inform_url);
	jb_printf(&jb, ",\"inform_ip\":");
	jb_escaped_str(&jb, st->inform_ip);
	jb_printf(&jb, ",\"ip\":");
	jb_escaped_str(&jb, st->ip);
	jb_printf(&jb, ",\"isolated\":false");
	jb_printf(&jb, ",\"locating\":%s", st->locating ? "true" : "false");
	/* A PDU tells the controller whether it can reach the internet; the controller uses this
	 * for "power cycle on internet loss" and answers with relayctl for the chosen outlets. */
	if (pdu && st->internet >= 0)
		jb_printf(&jb, ",\"internet\":%s", st->internet ? "true" : "false");
	jb_printf(&jb, ",\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\"",
		  st->mac[0], st->mac[1], st->mac[2],
		  st->mac[3], st->mac[4], st->mac[5]);
	jb_printf(&jb, ",\"model\":");
	jb_escaped_str(&jb, st->model[0] ? st->model : "UP6");
	jb_printf(&jb, ",\"model_display\":");
	jb_escaped_str(&jb, st->model_display[0] ? st->model_display :
		       "UniFi Smart Power 6-Port Power Strip");
	if (!pdu)
		jb_printf(&jb, ",\"radio_table\":[],\"vap_table\":[]");
	jb_printf(&jb, ",\"required_version\":");
	jb_escaped_str(&jb, st->required_version[0] ? st->required_version : "2.1.3");
	jb_printf(&jb, ",\"serial\":\"%02X%02X%02X%02X%02X%02X\"",
		  st->mac[0], st->mac[1], st->mac[2],
		  st->mac[3], st->mac[4], st->mac[5]);
	if (pdu)
		jb_printf(&jb, ",\"state\":%d,\"_default_key\":%s", st->is_default ? 1 : 4,
			  st->is_default ? "true" : "false");
	else
		jb_printf(&jb, ",\"state\":2");
	jb_printf(&jb, ",\"time\":%u", st->now_epoch);
	jb_printf(&jb, ",\"uplink\":\"eth0\"");
	jb_printf(&jb, ",\"uptime\":%u", st->uptime);
	jb_printf(&jb, ",\"version\":");
	jb_escaped_str(&jb, st->version[0] ? st->version : "2.2.6.946");
	jb_printf(&jb, ",\"sys_stats\":{\"mem_total\":%u,\"mem_used\":%u}",
		  st->mem_total, st->mem_used);
	jb_printf(&jb, ",\"outlet_enabled\":%s", st->outlet_enabled ? "true" : "false");
	jb_printf(&jb, ",\"board_rev\":%u", st->board_rev ? st->board_rev : 1);
	if (st->qrid[0]) {
		jb_printf(&jb, ",\"qrid\":");
		jb_escaped_str(&jb, st->qrid);
	}
	jb_printf(&jb, ",\"hw_caps\":%u", st->hw_caps ? st->hw_caps : UNIFI_HW_CAPS_UP6);
	jb_printf(&jb, ",\"country_code\":%u", st->country_code ? st->country_code : 840);
	if (st->fingerprint[0]) {
		jb_printf(&jb, ",\"fingerprint\":");
		jb_escaped_str(&jb, st->fingerprint);
	}
	jb_printf(&jb, ",\"inform_as_notif\":%s", st->inform_as_notif ? "true" : "false");
	if (st->inform_as_notif && st->notif_reason[0]) {
		jb_printf(&jb, ",\"notif_reason\":");
		jb_escaped_str(&jb, st->notif_reason);
	}
	if (!pdu)
		jb_printf(&jb, ",\"rssi\":%d", st->rssi);
	if (st->last_error_code != 0) {
		jb_printf(&jb, ",\"last_error_code\":%d,\"last_error\":", st->last_error_code);
		jb_escaped_str(&jb, st->last_error);
	}
	jb_printf(&jb, ",\"manufacturer_id\":%u", st->manufacturer_id ? st->manufacturer_id : 4);

	jb_printf(&jb, ",\"outlet_table\":[");
	/*
	 * The controller draws all 20 outlets of a PDU Pro whatever we send. Report the ones this
	 * strip does not have (USB 1-4, AC 13-20) with outlet_caps 0 (no relay/meter capability)
	 * and relay_state false so they are disabled and always report disabled.
	 */
	for (i = 1; pdu && i < UNIFI_PDU_FIRST_AC; i++)
		jb_printf(&jb, "{\"index\":%d,\"name\":\"USB Outlet %d\",\"relay_state\":false,\"outlet_caps\":0,\"outlet_type\":1},",
			  i, i);
	for (i = 0; i < st->num_outlets && i < UNIFI_MAX_OUTLETS; i++) {
		const struct unifi_outlet_info *o = &st->outlets[i];
		char fallback_name[24];

		total_w += o->power;
		snprintf(fallback_name, sizeof(fallback_name), "Outlet %d", o->index);
		jb_printf(&jb, "%s{\"index\":%d,\"name\":", i > 0 ? "," : "", o->index + base);
		jb_escaped_str(&jb, o->name[0] ? o->name : fallback_name);
		if (pdu)	/* a PDU sends the short capability bits and no has_* flags */
			jb_printf(&jb, ",\"relay_state\":%s,\"outlet_caps\":%u",
				  o->relay_state ? "true" : "false",
				  UNIFI_OUTLET_CAP_RELAY | (o->has_metering ? UNIFI_OUTLET_CAP_METER : 0));
		else
			jb_printf(&jb, ",\"has_relay\":%s,\"has_metering\":%s,\"relay_state\":%s,\"outlet_caps\":%u",
				  o->has_relay ? "true" : "false",
				  o->has_metering ? "true" : "false",
				  o->relay_state ? "true" : "false",
				  o->outlet_caps ? o->outlet_caps : UNIFI_OUTLET_CAPS_AC_RELAY);
		if (o->has_metering) {
			jb_printf(&jb, ",\"outlet_voltage\":\"%.2f\",\"outlet_current\":\"%.3f\",\"outlet_power\":\"%.2f\",\"outlet_power_factor\":\"%.2f\"",
				  o->voltage, o->current, o->power, o->power_factor);
		}
		jb_printf(&jb, "}");
	}
	for (i = base + st->num_outlets + 1; pdu && i <= UNIFI_PDU_OUTLETS; i++)
		jb_printf(&jb, ",{\"index\":%d,\"name\":\"Not fitted %d\",\"relay_state\":false,\"outlet_caps\":0,"
			  "\"outlet_voltage\":\"0.00\",\"outlet_current\":\"0.000\",\"outlet_power\":\"0.00\",\"outlet_power_factor\":\"0.00\"}",
			  i, i);
	jb_printf(&jb, "]");
	if (st->report_overrides) {
		bool first = true;

		jb_printf(&jb, ",\"outlet_overrides\":[");
		for (i = 1; pdu && i < UNIFI_PDU_FIRST_AC; i++) {
			jb_printf(&jb, "%s{\"index\":%d,\"relay_state\":false}", first ? "" : ",", i);
			first = false;
		}
		for (i = 0; i < st->num_outlets && i < UNIFI_MAX_OUTLETS; i++) {
			jb_printf(&jb, "%s{\"index\":%d,\"relay_state\":%s}", first ? "" : ",",
				  st->outlets[i].index + base,
				  st->outlets[i].relay_state ? "true" : "false");
			first = false;
		}
		for (i = base + st->num_outlets + 1; pdu && i <= UNIFI_PDU_OUTLETS; i++) {
			jb_printf(&jb, "%s{\"index\":%d,\"relay_state\":false}", first ? "" : ",", i);
			first = false;
		}
		jb_printf(&jb, "]");
	}
	if (pdu) {
		jb_printf(&jb, ",\"outlet_ac_power_budget\":\"1875.000\",\"outlet_ac_power_consumption\":\"%.3f\"",
			  total_w);
		jb_printf(&jb, ",\"ethernet_table\":[{\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"name\":\"eth0\",\"num_port\":1}]",
			  st->mac[0], st->mac[1], st->mac[2], st->mac[3], st->mac[4], st->mac[5]);
		jb_printf(&jb, ",\"port_table\":[{\"port_idx\":1,\"ifname\":\"eth0\",\"name\":\"Port 1\",\"media\":\"FE\",\"poe_caps\":0,\"is_uplink\":true,\"up\":true,\"speed\":100,\"full_duplex\":true}]");
	}
	jb_printf(&jb, "}");

	if (jb.overflow)
		return -2;
	if (out_len)
		*out_len = jb.len;
	return 0;
}

/* --- Minimal robust JSON helper functions for controller responses --- */

static const char *skip_ws(const char *p)
{
	while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
		p++;
	return p;
}

/* Decode a JSON string literal starting at *pp ('"'), advance *pp past closing '"' */
static int json_read_string(const char **pp, char *out, size_t cap)
{
	const char *p = skip_ws(*pp);
	size_t n = 0;

	if (!p || *p != '"')
		return -1;
	p++;
	while (*p && *p != '"') {
		char c = *p++;
		if (c == '\\' && *p) {
			char e = *p++;
			switch (e) {
			case '"': c = '"'; break;
			case '\\': c = '\\'; break;
			case '/': c = '/'; break;
			case 'n': c = '\n'; break;
			case 'r': c = '\r'; break;
			case 't': c = '\t'; break;
			case 'u':
				if (p[0] && p[1] && p[2] && p[3]) {
					char hex4[5] = { p[0], p[1], p[2], p[3], '\0' };
					unsigned long cp = strtoul(hex4, NULL, 16);
					c = (cp >= 0x20 && cp < 0x7f) ? (char)cp : '?';
					p += 4;
				}
				break;
			default: c = e; break;
			}
		}
		if (out && n + 1 < cap)
			out[n++] = c;
	}
	if (*p != '"')
		return -1;
	if (out && cap > 0)
		out[n] = '\0';
	*pp = p + 1;
	return 0;
}

/* Find a JSON key at the current or nested level, returning pointer to its value */
static const char *json_find_key(const char *json, const char *key)
{
	char needle[64];
	const char *p = json;
	size_t nlen;

	if (!json || !key)
		return NULL;
	snprintf(needle, sizeof(needle), "\"%s\"", key);
	nlen = strlen(needle);

	while ((p = strstr(p, needle)) != NULL) {
		const char *after = skip_ws(p + nlen);
		if (after && *after == ':')
			return skip_ws(after + 1);
		p += nlen;
	}
	return NULL;
}

static bool json_get_str_field(const char *json, const char *key,
			       char *out, size_t cap)
{
	const char *v = json_find_key(json, key);

	if (!v || *v != '"')
		return false;
	return json_read_string(&v, out, cap) == 0;
}

static bool json_get_int_field(const char *json, const char *key, int *out)
{
	const char *v = json_find_key(json, key);
	char *end = NULL;
	long val;

	if (!v)
		return false;
	if (*v == '"')
		v++;
	val = strtol(v, &end, 10);
	if (end == v)
		return false;
	*out = (int)val;
	return true;
}

/* Parse "mgmt_cfg": ["k=v", ...] or "mgmt_cfg": "k=v\nk2=v2\n" */
static void parse_cfg_section(const char *json, const char *section,
			      const struct unifi_kv_callback *kv_cb)
{
	const char *v = json_find_key(json, section);
	char line[384];

	if (!v || !kv_cb || !kv_cb->on_kv)
		return;

	if (*v == '[') {
		v++;
		while (*v) {
			v = skip_ws(v);
			if (*v == ']')
				break;
			if (*v == '"') {
				if (json_read_string(&v, line, sizeof(line)) != 0)
					break;
				{
					char *eq = strchr(line, '=');
					if (eq) {
						*eq = '\0';
						kv_cb->on_kv(section, line, eq + 1, kv_cb->ctx);
					}
				}
			} else {
				v++;
			}
			v = skip_ws(v);
			if (*v == ',')
				v++;
		}
	} else if (*v == '"') {
		char *blob;
		size_t cap = strlen(v) + 1;
		const char *cur = v;

		blob = malloc(cap);
		if (!blob)
			return;
		if (json_read_string(&cur, blob, cap) == 0) {
			char *p = blob;
			while (p && *p) {
				char *nl = strchr(p, '\n');
				char *eq;
				if (nl)
					*nl = '\0';
				if (p[0] && p[strlen(p) - 1] == '\r')
					p[strlen(p) - 1] = '\0';
				eq = strchr(p, '=');
				if (eq) {
					*eq = '\0';
					kv_cb->on_kv(section, p, eq + 1, kv_cb->ctx);
				}
				p = nl ? nl + 1 : NULL;
			}
		}
		free(blob);
	}
}

int unifi_parse_response_json(const char *json,
			      struct unifi_response *resp,
			      const struct unifi_kv_callback *kv_cb)
{
	char type_s[32] = {0};
	char cmd_s[32] = {0};
	char act_s[32] = {0};
	int val = 0;

	if (!json || !resp)
		return -1;

	memset(resp, 0, sizeof(*resp));
	if (!json_get_str_field(json, "_type", type_s, sizeof(type_s)))
		return -2;

	if (json_get_int_field(json, "interval", &val) && val > 0)
		resp->interval = val;

	if (strcmp(type_s, "noop") == 0) {
		resp->type = UNIFI_RESP_NOOP;
		return 0;
	}

	if (strcmp(type_s, "setparam") == 0) {
		resp->type = UNIFI_RESP_SETPARAM;
		parse_cfg_section(json, "mgmt_cfg", kv_cb);
		parse_cfg_section(json, "system_cfg", kv_cb);
		return 0;
	}

	/* Network 11 sends these as a reply type of their own, e.g. after "Forget" */
	if (strcmp(type_s, "setdefault") == 0 || strcmp(type_s, "reboot") == 0 ||
	    strcmp(type_s, "upgrade") == 0) {
		resp->type = UNIFI_RESP_CMD;
		resp->cmd = type_s[0] == 's' ? UNIFI_CMD_SETDEFAULT :
			    type_s[0] == 'r' ? UNIFI_CMD_REBOOT : UNIFI_CMD_UPGRADE;
		json_get_str_field(json, "url", resp->upgrade_url, sizeof(resp->upgrade_url));
		return 0;
	}

	if (strcmp(type_s, "cmd") == 0) {
		resp->type = UNIFI_RESP_CMD;
		if (!json_get_str_field(json, "cmd", cmd_s, sizeof(cmd_s)))
			return 0;

		if (strcmp(cmd_s, "relayctl") == 0) {
			const char *ot;
			resp->cmd = UNIFI_CMD_RELAYCTL;
			if (json_get_int_field(json, "period", &val)) {
				if (val < 1000)
					val = 1000;
				resp->relay_period_ms = (uint32_t)val;
			} else if (json_get_int_field(json, "timeout", &val) && val > 0) {
				/* PDU firmware: off time in seconds (its own default is 5) */
				if (val > 600)
					val = 600;
				resp->relay_period_ms = (uint32_t)val * 1000u;
			} else {
				resp->relay_period_ms = 5000;
			}
			if (json_get_str_field(json, "action", act_s, sizeof(act_s))) {
				if (strcmp(act_s, "once") == 0)
					resp->relay_action = UNIFI_RELAY_ACT_ONCE;
				else if (strcmp(act_s, "continue") == 0)
					resp->relay_action = UNIFI_RELAY_ACT_CONTINUE;
				else if (strcmp(act_s, "stop") == 0)
					resp->relay_action = UNIFI_RELAY_ACT_STOP;
			} else {
				resp->relay_action = UNIFI_RELAY_ACT_ONCE;
			}
			ot = json_find_key(json, "outlet_table");
			if (ot && *ot == '[') {
				const char *end = strchr(ot, ']');
				const char *p = ot;
				while (p && (!end || p < end)) {
					const char *idx_v = json_find_key(p, "index");
					int idx;
					if (!idx_v || (end && idx_v >= end))
						break;
					idx = (int)strtol(idx_v, NULL, 10);
					if (idx >= 1 && idx <= 32)
						resp->relay_index_mask |= (1u << (idx - 1));
					p = idx_v + 1;
				}
			}
		} else if (strcmp(cmd_s, "set-locate") == 0 || strcmp(cmd_s, "locate") == 0) {
			resp->cmd = UNIFI_CMD_SET_LOCATE;
		} else if (strcmp(cmd_s, "unset-locate") == 0 || strcmp(cmd_s, "unlocate") == 0) {
			resp->cmd = UNIFI_CMD_UNSET_LOCATE;
		} else if (strcmp(cmd_s, "set-adopt") == 0) {
			resp->cmd = UNIFI_CMD_SET_ADOPT;
			json_get_str_field(json, "key", resp->adopt_key, sizeof(resp->adopt_key));
			json_get_str_field(json, "uri", resp->adopt_uri, sizeof(resp->adopt_uri));
		} else if (strcmp(cmd_s, "reboot") == 0) {
			resp->cmd = UNIFI_CMD_REBOOT;
		} else if (strcmp(cmd_s, "setdefault") == 0) {
			resp->cmd = UNIFI_CMD_SETDEFAULT;
		} else if (strcmp(cmd_s, "upgrade") == 0) {
			resp->cmd = UNIFI_CMD_UPGRADE;
			json_get_str_field(json, "url", resp->upgrade_url,
					   sizeof(resp->upgrade_url));
		}
		return 0;
	}

	resp->type = UNIFI_RESP_UNKNOWN;
	return 0;
}

/* --- RFC 5389 STUN --- */

void unifi_stun_build_request(uint8_t out[20], const uint8_t txid[12])
{
	put_be16(out + 0, UNIFI_STUN_BINDING_REQUEST);
	put_be16(out + 2, 0);
	put_be32(out + 4, UNIFI_STUN_MAGIC_COOKIE);
	memcpy(out + 8, txid, 12);
}

int unifi_stun_parse_packet(const uint8_t *pkt, size_t len,
			    const uint8_t expected_txid[12],
			    char mapped_ip[32], uint16_t *mapped_port)
{
	uint16_t msg_type, msg_len;
	uint32_t cookie;
	size_t off;

	if (!pkt || len < UNIFI_STUN_HDR_LEN)
		return 0;

	msg_type = get_be16(pkt + 0);
	msg_len = get_be16(pkt + 2);
	cookie = get_be32(pkt + 4);

	if (cookie != UNIFI_STUN_MAGIC_COOKIE)
		return 0;
	if ((size_t)msg_len + UNIFI_STUN_HDR_LEN > len)
		return 0;

	/* Controller push notification arrives as Binding Indication or non-matching txid */
	if (msg_type == UNIFI_STUN_BINDING_INDICATION ||
	    msg_type == UNIFI_STUN_BINDING_REQUEST)
		return 2;

	if (msg_type != UNIFI_STUN_BINDING_RESPONSE)
		return 0;

	if (expected_txid && memcmp(pkt + 8, expected_txid, 12) != 0)
		return 2;

	off = UNIFI_STUN_HDR_LEN;
	while (off + 4 <= (size_t)msg_len + UNIFI_STUN_HDR_LEN) {
		uint16_t atype = get_be16(pkt + off);
		uint16_t alen = get_be16(pkt + off + 2);
		size_t val_off = off + 4;

		if (val_off + alen > (size_t)msg_len + UNIFI_STUN_HDR_LEN)
			break;

		/* XOR-MAPPED-ADDRESS (0x0020) or MAPPED-ADDRESS (0x0001), IPv4 (family=1) */
		if ((atype == 0x0020 || atype == 0x0001) && alen >= 8 &&
		    pkt[val_off + 1] == 0x01) {
			uint16_t port = get_be16(pkt + val_off + 2);
			uint32_t ip = get_be32(pkt + val_off + 4);

			if (atype == 0x0020) {
				port ^= (uint16_t)(UNIFI_STUN_MAGIC_COOKIE >> 16);
				ip ^= UNIFI_STUN_MAGIC_COOKIE;
			}
			if (mapped_ip) {
				snprintf(mapped_ip, 32, "%u.%u.%u.%u",
					 (ip >> 24) & 0xff, (ip >> 16) & 0xff,
					 (ip >> 8) & 0xff, ip & 0xff);
			}
			if (mapped_port)
				*mapped_port = port;
			return 1;
		}

		/* Attributes are padded to 4-byte boundaries */
		off = val_off + ((alen + 3u) & ~3u);
	}

	return 0;
}

/* --- URL & hex helpers --- */

int unifi_parse_url(const char *url, char *scheme, size_t scheme_sz,
		    char *host, size_t host_sz, uint16_t *port,
		    char *path, size_t path_sz)
{
	const char *p, *slash, *colon;
	size_t slen, hlen;
	uint16_t def_port = UNIFI_DEFAULT_INFORM_PORT;

	if (!url || !*url)
		return -1;

	p = strstr(url, "://");
	if (p) {
		slen = (size_t)(p - url);
		if (scheme && scheme_sz > 0) {
			if (slen >= scheme_sz)
				slen = scheme_sz - 1;
			memcpy(scheme, url, slen);
			scheme[slen] = '\0';
		}
		if (strncasecmp(url, "stun", 4) == 0)
			def_port = UNIFI_DEFAULT_STUN_PORT;
		else if (strncasecmp(url, "https", 5) == 0)
			def_port = 443;
		else
			def_port = UNIFI_DEFAULT_INFORM_PORT;
		p += 3;
	} else {
		if (scheme && scheme_sz > 0)
			snprintf(scheme, scheme_sz, "http");
		p = url;
	}

	slash = strchr(p, '/');
	colon = strchr(p, ':');
	if (colon && slash && colon > slash)
		colon = NULL;

	if (colon) {
		hlen = (size_t)(colon - p);
		if (port) {
			long pv = strtol(colon + 1, NULL, 10);
			*port = (pv > 0 && pv <= 65535) ? (uint16_t)pv : def_port;
		}
	} else {
		hlen = slash ? (size_t)(slash - p) : strlen(p);
		if (port)
			*port = def_port;
	}

	if (hlen == 0 || (host && hlen >= host_sz))
		return -2;
	if (host) {
		memcpy(host, p, hlen);
		host[hlen] = '\0';
	}
	if (path && path_sz > 0) {
		if (slash)
			snprintf(path, path_sz, "%s", slash);
		else
			snprintf(path, path_sz, "%s", UNIFI_DEFAULT_INFORM_PATH);
	}
	return 0;
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return 10 + (c - 'a');
	if (c >= 'A' && c <= 'F')
		return 10 + (c - 'A');
	return -1;
}

int unifi_hex_to_bytes(const char *hex, uint8_t *out, size_t out_len)
{
	uint8_t tmp[64];
	size_t i;

	if (!hex || !out || out_len > sizeof(tmp) || strlen(hex) < out_len * 2)
		return -1;
	for (i = 0; i < out_len; i++) {
		int hi = hex_nibble(hex[i * 2]);
		int lo = hex_nibble(hex[i * 2 + 1]);
		if (hi < 0 || lo < 0)
			return -1;
		tmp[i] = (uint8_t)((hi << 4) | lo);
	}
	memcpy(out, tmp, out_len);
	return 0;
}

void unifi_bytes_to_hex(const uint8_t *in, size_t len, char *hex_out)
{
	static const char lut[] = "0123456789abcdef";
	size_t i;

	for (i = 0; i < len; i++) {
		hex_out[i * 2]     = lut[(in[i] >> 4) & 0x0f];
		hex_out[i * 2 + 1] = lut[in[i] & 0x0f];
	}
	hex_out[len * 2] = '\0';
}
