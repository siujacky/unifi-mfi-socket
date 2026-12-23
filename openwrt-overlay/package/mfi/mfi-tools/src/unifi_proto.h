/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * unifi_proto.h - UniFi mcalite (UP6-compatible) wire protocol library
 *
 * Implements:
 *   - 40-byte TNBU binary inform envelope with AES-128-GCM authentication
 *   - RFC 5389 STUN Binding Request/Response + unsolicited wakeup parsing
 *   - UP6 / UniFi SmartPower JSON inform telemetry serialization
 *   - Controller response JSON parsing (noop, setparam, cmd)
 */

#ifndef UNIFI_PROTO_H
#define UNIFI_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UNIFI_TNBU_HDR_LEN		40
#define UNIFI_TNBU_MAGIC_0		'T'
#define UNIFI_TNBU_MAGIC_1		'N'
#define UNIFI_TNBU_MAGIC_2		'B'
#define UNIFI_TNBU_MAGIC_3		'U'

#define UNIFI_FLAG_ENCRYPTED		0x0001
#define UNIFI_FLAG_COMPRESSED_ZLIB	0x0002
#define UNIFI_FLAG_COMPRESSED_SNAPPY	0x0004
#define UNIFI_FLAG_ENCRYPTED_GCM	0x0008
#define UNIFI_FLAGS_MCALITE_GCM		(UNIFI_FLAG_ENCRYPTED | UNIFI_FLAG_ENCRYPTED_GCM) /* 0x0009 */

#define UNIFI_PKT_VERSION		0
#define UNIFI_DATA_VERSION		1

#define UNIFI_DEFAULT_INFORM_HOST	"unifi"
#define UNIFI_DEFAULT_INFORM_PORT	8080
#define UNIFI_DEFAULT_INFORM_PATH	"/inform"
#define UNIFI_DEFAULT_STUN_PORT		3478

/* Outlet capability bitmask (verified from UP6 2.2.6) */
#define UNIFI_OUTLET_CAP_RELAY		0x00000001u
#define UNIFI_OUTLET_CAP_AC		0x00010000u
#define UNIFI_OUTLET_CAP_USB		0x00020000u
#define UNIFI_OUTLET_CAPS_AC_RELAY	(UNIFI_OUTLET_CAP_AC | UNIFI_OUTLET_CAP_RELAY)   /* 65537 */
#define UNIFI_OUTLET_CAP_METER		0x2u	/* metered UniFi devices send 0x10003 for an AC outlet */
#define UNIFI_OUTLET_CAPS_USB_RELAY	(UNIFI_OUTLET_CAP_USB | UNIFI_OUTLET_CAP_RELAY)  /* 131073 */
#define UNIFI_HW_CAPS_UP6		128

#define UNIFI_MAX_OUTLETS		8

/*
 * USP PDU Pro (firmware 7.2.123): outlets 1-4 are USB, 5-20 are metered AC outlets.
 * Our outlets 1..8 appear as 5..12.
 */
#define UNIFI_MODEL_PDU			"USPPDUP"
#define UNIFI_PDU_FIRST_AC		5
#define UNIFI_PDU_OUTLETS		20	/* what the controller draws for this model */
int unifi_outlet_base(const char *model);	/* UniFi index = our index + base */

/* Well-known UniFi pre-adoption default inform key: MD5("ubnt") */
extern const uint8_t UNIFI_DEFAULT_AUTHKEY[16];

struct unifi_outlet_info {
	int index;			/* 1-based outlet index */
	char name[32];			/* Custom outlet label (e.g. "Router") */
	bool has_relay;
	bool has_metering;
	bool relay_state;
	uint32_t outlet_caps;		/* e.g., 65537 for AC relay */
	double voltage;			/* Vrms (when has_metering) */
	double current;			/* Arms (when has_metering) */
	double power;			/* Active W (when has_metering) */
	double power_factor;		/* 0.0..1.0 (when has_metering) */
	double energy_wh;		/* Cumulative Wh (when has_metering) */
};

struct unifi_inform_state {
	uint8_t mac[6];
	char ip[32];
	char hostname[64];
	char model[32];			/* e.g. "UP6" */
	char model_display[64];		/* e.g. "UniFi Smart Power 6-Port Power Strip" */
	char version[32];		/* e.g. "2.2.6.946" */
	char bootrom_version[48];	/* e.g. "2.0.6-2.0.17-1" */
	char required_version[16];	/* e.g. "2.1.3" */
	char cfgversion[32];		/* 16-hex-char string or "" */
	char inform_url[160];
	char inform_ip[32];
	char stun_ip[32];
	uint16_t stun_port;
	char fingerprint[64];
	char qrid[32];
	uint32_t hw_caps;
	uint32_t board_rev;
	uint32_t country_code;
	uint32_t manufacturer_id;
	uint32_t uptime;
	uint32_t now_epoch;
	uint32_t mem_total;
	uint32_t mem_used;
	int rssi;
	bool is_default;		/* true before adoption */
	bool locating;
	int internet;			/* 1 reachable, 0 lost, -1 not known (field left out) */
	bool outlet_enabled;
	bool inform_as_notif;
	char notif_reason[32];		/* e.g. "stun", "setparam", "event" */
	int last_error_code;
	char last_error[48];
	bool report_overrides;		/* relays were switched locally: make that the controller's setting */
	int num_outlets;
	struct unifi_outlet_info outlets[UNIFI_MAX_OUTLETS];
};

enum unifi_resp_type {
	UNIFI_RESP_UNKNOWN = 0,
	UNIFI_RESP_NOOP,
	UNIFI_RESP_SETPARAM,
	UNIFI_RESP_CMD,
};

enum unifi_cmd_kind {
	UNIFI_CMD_NONE = 0,
	UNIFI_CMD_RELAYCTL,
	UNIFI_CMD_SET_LOCATE,
	UNIFI_CMD_UNSET_LOCATE,
	UNIFI_CMD_REBOOT,
	UNIFI_CMD_SETDEFAULT,
	UNIFI_CMD_UPGRADE,
	UNIFI_CMD_SET_ADOPT,
};

enum unifi_relay_action {
	UNIFI_RELAY_ACT_NONE = 0,
	UNIFI_RELAY_ACT_ONCE,
	UNIFI_RELAY_ACT_CONTINUE,
	UNIFI_RELAY_ACT_STOP,
};

struct unifi_kv_callback {
	void (*on_kv)(const char *section, const char *key,
		      const char *val, void *ctx);
	void *ctx;
};

struct unifi_response {
	enum unifi_resp_type type;
	int interval;			/* >0 if controller updated interval */
	enum unifi_cmd_kind cmd;
	enum unifi_relay_action relay_action;
	uint32_t relay_period_ms;
	char adopt_key[40];		/* set-adopt: new authkey (32 hex digits) */
	char adopt_uri[160];		/* set-adopt: new inform URL, may be empty */
	uint32_t relay_index_mask;	/* bit (idx-1) set for target outlets */
	char upgrade_url[256];
};

/* --- TNBU packet framing (AES-128-GCM, 16-byte IV, 40-byte AAD) --- */
int unifi_tnbu_encode(const uint8_t mac[6],
		      const uint8_t iv[16],
		      const uint8_t key[16],
		      const uint8_t *plaintext, size_t pt_len,
		      uint8_t *out, size_t out_cap, size_t *out_len);

int unifi_tnbu_decode(const uint8_t *pkt, size_t pkt_len,
		      const uint8_t expected_mac[6],
		      const uint8_t key[16],
		      uint8_t *out_pt, size_t out_cap, size_t *out_pt_len);

/* --- JSON serialization & parsing --- */
int unifi_build_inform_json(const struct unifi_inform_state *st,
			    char *buf, size_t cap, size_t *out_len);

int unifi_parse_response_json(const char *json,
			      struct unifi_response *resp,
			      const struct unifi_kv_callback *kv_cb);

/* --- RFC 5389 STUN helpers --- */
#define UNIFI_STUN_HDR_LEN		20
#define UNIFI_STUN_MAGIC_COOKIE		0x2112A442u
#define UNIFI_STUN_BINDING_REQUEST	0x0001u
#define UNIFI_STUN_BINDING_INDICATION	0x0011u
#define UNIFI_STUN_BINDING_RESPONSE	0x0101u

void unifi_stun_build_request(uint8_t out[20], const uint8_t txid[12]);

/*
 * Parse incoming UDP packet on STUN socket.
 * Returns:
 *   1 = Binding Response matching txid (mapped_ip / mapped_port updated)
 *   2 = Unsolicited server wakeup (Binding Indication or controller poke)
 *   0 = Ignored / malformed
 */
int unifi_stun_parse_packet(const uint8_t *pkt, size_t len,
			    const uint8_t expected_txid[12],
			    char mapped_ip[32], uint16_t *mapped_port);

/* --- URL & hex helpers --- */
int unifi_parse_url(const char *url, char *scheme, size_t scheme_sz,
		    char *host, size_t host_sz, uint16_t *port,
		    char *path, size_t path_sz);

int unifi_hex_to_bytes(const char *hex, uint8_t *out, size_t out_len);
void unifi_bytes_to_hex(const uint8_t *in, size_t len, char *hex_out);

#endif /* UNIFI_PROTO_H */
