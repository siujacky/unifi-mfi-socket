# UniFi SmartPower (`mcalite`) Wire Protocol Specification

> **Scope:** Complete, wire-verified specification of how Ubiquiti **UniFi SmartPower** sockets, power strips, and rack PDUs (`UP1` / `USP-Plug`, `UP6` / `USP-Strip`, and `USPPDUP` / `USP-PDU-Pro`) adopt into and communicate with a **UniFi Network Server** — verified against stock `UP6` `v2.2.6`, stock `USP-PDU-Pro` `v7.2.123`, and a live **UniFi Network `11.1.61`** controller. Includes the OpenWrt `mfi-mcalite` architecture and a UniFi Network 11–compatible **ESP32** implementation.

---

## 1. How the Protocol Works Across Sockets, Power Strips & PDUs

UniFi SmartPower devices do **not** use legacy mFi protocols or SSH provisioning. Every device runs a lightweight management agent (**`mcalite`** / **`mcad`**) over two channels:

1. **HTTP `POST /inform` (TCP port `8080`, default `http://unifi:8080/inform`):**
   - Device-initiated poll (every 5–35 s) and immediate event callback.
   - Body is a 40-byte big-endian **`TNBU`** binary header followed by **uncompressed UTF-8 JSON** encrypted and authenticated with **AES-128-GCM** (`flags = 0x0009`).
   - Every controller command — adoption, outlet ON/OFF (`setparam`), outlet power-cycle (`relayctl`), locate LED, reboot, and factory forget (`setdefault`) — is delivered **in the HTTP `200 OK` response body** to a device `POST /inform`.
2. **RFC 5389 STUN (UDP port `3478`, `stun://<controller>:3478`):**
   - Because the device never listens on an open TCP command port, the controller wakes the device up for instant (`< 1 s`) outlet switching by sending an unsolicited UDP packet to the device's STUN socket.
   - On receiving a STUN wakeup, the device immediately fires an out-of-band `POST /inform` (`"inform_as_notif": true, "notif_reason": "stun"`) to pick up the waiting command.
   - **Fallback without STUN:** If UDP `3478` is filtered or unanswered on the gateway (`connect_request_port == 0`), the protocol still works 100% over HTTP `POST /inform` polling; command latency is simply bounded by the device's poll interval (5 s in `mfi-mcalite`).

### Connection, Adoption & Outlet Control Lifecycle (Verified on UniFi Network 11.1.61)

```text
  Smart Socket / Strip / PDU                           UniFi Network Server (v11+)
  ──────────────────────────                           ───────────────────────────
  1. Boot with default key MD5("ubnt"), default=true
  2. POST http://<ctrl>:8080/inform     ──────────────▶ Registers device by MAC & model;
     (TNBU AES-128-GCM w/ default key)                  UI displays "Ready to Adopt"
                                        ◀────────────── HTTP 404 Not Found (empty body)
                                                        [Older controllers: 200 OK {"_type":"noop"}]

     ... Admin clicks "Adopt" in UniFi Network UI ...

  3. Next POST /inform (default key)    ──────────────▶
                                        ◀────────────── HTTP 200 OK (encrypted w/ default key):
                                                        • {"_type":"cmd","cmd":"set-adopt",
                                                           "key":"<32-hex>","uri":"http://..."}
                                                        • OR {"_type":"setparam","mgmt_cfg":
                                                           "authkey=<32-hex>\ncfgversion=<16-hex>..."}

  4. Persist new 16-byte authkey;
     bind UDP socket & send STUN        ──────────────▶ UDP :3478 STUN Binding Request
                                        ◀────────────── STUN Binding Response (XOR-MAPPED-ADDRESS)

  5. Immediate POST /inform (NEW key,   ──────────────▶ Controller provisions full system_cfg
     default=false, state=2 or 4)
                                        ◀────────────── HTTP 200 OK {"_type":"setparam",
                                                          "cfgversion":"<16-hex>",
                                                          "mgmt_cfg":"...", "system_cfg":"..."}

  6. Apply config, save cfgversion,     ──────────────▶ Immediate POST /inform echoing cfgversion
     confirm with notif_reason="setparam"               Device status becomes "Online"!
                                        ◀────────────── HTTP 200 OK {"_type":"noop","interval":35}

     ... Admin toggles an Outlet ON/OFF in UniFi UI ...

  7. Controller generates NEW cfgversion; UI status enters "Getting Ready" (Provisioning)
                                        ◀────────────── (Optional) UDP STUN wakeup packet
  8. POST /inform (old cfgversion)      ──────────────▶
                                        ◀────────────── HTTP 200 OK {"_type":"setparam",
                                                          "interval":10,
                                                          "mgmt_cfg":"...\ncfgversion=<NEW_16_HEX>",
                                                          "system_cfg":"...\noutlet.1.relay_state=enabled\n..."}
  9. Switch physical relay(s), save     ──────────────▶ Immediate POST /inform (+1 s) echoing
     NEW cfgversion, report outlet_table                NEW cfgversion & updated relay_state;
     (notif_reason="setparam")                          UI status returns to "Online"!

     ... Admin clicks "Power Cycle" (Restart Outlet) in UniFi UI ...

 10. (No cfgversion change; device stays "Online", no "Getting Ready" state)
     POST /inform                       ──────────────▶
                                        ◀────────────── HTTP 200 OK {"_type":"cmd","cmd":"relayctl",
                                                          "outlet_table":[{"index":5}],"timeout":5}
 11. Turn relay OFF for 5 s, then ON    ──────────────▶ Immediate POST /inform on OFF and ON transitions
```

> **Why UniFi shows `"Getting Ready"` when toggling a socket:**
> In UniFi Network, **Power Cycle** is an immediate stateless command (`cmd: "relayctl"`), whereas **turning an outlet ON or OFF** modifies the device's persistent configuration (`system_cfg` → `outlet.<N>.relay_state=enabled|disabled`) and bumps `cfgversion`. UniFi displays **`"Getting Ready"`** from the moment you click the toggle until the device fetches `setparam` and sends a follow-up `/inform` echoing the new `cfgversion` (~0.5 s with STUN, or ~2–6 s when polling every 5 s without STUN).

---

## 2. UniFi Device Models: Plug (`UP1`) vs Strip (`UP6`) vs Metered PDU (`USPPDUP`)

The `"model"` string in `/inform` controls which UI layout, outlet count, capability bitmask format, and power-metering widgets the UniFi Network Server renders. Changing `"model"` on an already-adopted MAC requires **Remove (Forget) → Adopt** in UniFi.

| Feature | Single Socket (`UP1`) | 6-Port Power Strip (`UP6`) | 20-Port Rack PDU (`USPPDUP`) |
| :--- | :--- | :--- | :--- |
| **Marketing Name** | UniFi SmartPower Plug (`USP-Plug`) | UniFi SmartPower Strip (`USP-Strip`) | UniFi Power Distribution Pro (`USP-PDU-Pro`) |
| **`model`** | `"UP1"` | `"UP6"` | `"USPPDUP"` *(not `"USPPDUPro"`)* |
| **`model_display`** | `"UniFi Smart Power Plug"` | `"UniFi Smart Power 6-Port Power Strip"` | `"USP PDU Pro"` |
| **`version` / `required_version`** | `"2.2.6.946"` / `"2.1.3"` | `"2.2.6.946"` / `"2.1.3"` | `"7.2.123.16565"` / `"5.28.0"` |
| **Payload Family** | Access-Point style (`radio_table: []`, `vap_table: []`, `rssi`) | Access-Point style (`radio_table: []`, `vap_table: []`, `rssi`) | Switch style (`ethernet_table`, `port_table`; **omit** `radio_table`, `vap_table`, `rssi`) |
| **`state` Field** | `2` | `2` | `1` pre-adoption (`"_default_key": true`), `4` adopted (`"_default_key": false`) |
| **Outlets Drawn in UniFi UI** | **1** AC socket (`index: 1`) | **7** controls (`1..6` AC + `7` USB bank) | **20** ports (`1..4` USB-C, `5..20` AC sockets) |
| **Per-Socket Power Display (`V`, `A`, `W`, `PF`)** | Not shown by UniFi UI | Not shown by UniFi UI (stock UP6 has no meter hardware) | **Yes — full per-socket & total Watts, Voltage, Current, PF** |
| **`outlet_caps` Format** | Long mask: `65537` (`0x10001` AC+Relay) | Long mask: `65537` (`0x10001`, or `65539` w/ meter), `131073` (`0x20001` USB+Relay) + `has_relay` / `has_metering` booleans | Short mask (no `has_*` keys): `0` = disabled/non-switchable, `1` = switchable relay, `3` = switchable relay + power meter (`0x1 \| 0x2`) |
| **`relayctl` Off-Time Key** | `"period"` in **ms** (`>= 1000`) | `"period"` in **ms** (`>= 1000`) | `"timeout"` in **seconds** (default `5`) |
| **Top-Level Totals & WAN Health** | None | None | `"outlet_ac_power_budget"`, `"outlet_ac_power_consumption"`, `"internet": true\|false` |

### How `mfi-mcalite` Maps Physical mFi Outlets onto `USPPDUP` (20 Ports)

Because UniFi Network always renders all 20 ports of a `USPPDUP` regardless of `outlet_table` length, `mfi-mcalite` maps an `N`-outlet mFi device (`N = 1..8`) onto the AC bank starting at index `5` (`base = 4`) and explicitly disables all unpopulated ports:

| UniFi Port Index | Hardware Mapping on 8-Port mPower Pro | `outlet_table` Capabilities & Fields | Behavior on Controller Commands |
| :--- | :--- | :--- | :--- |
| **`1 .. 4`** | *None* (PDU Pro USB-C slots) | `"name": "USB Outlet 1..4"`, `"outlet_type": 1`, **`"outlet_caps": 0`**, **`"relay_state": false`** | Relay capability bit (`0x1`) is `0` (disabled); always reported `false`; commands ignored and pushed back as `false` in `outlet_overrides`. |
| **`5 .. (4+N)`** *(e.g. `5 .. 12`)* | **Physical mFi Outlets `1 .. N`** *(e.g. `1 .. 8`)* | `"name": "<Custom Label>"`, **`"outlet_caps": 3`** (`RELAY \| METER`), live `"relay_state"`, `"outlet_voltage"`, `"outlet_current"`, `"outlet_power"`, `"outlet_power_factor"` | Full bidirectional ON/OFF (`setparam`), Power Cycle (`relayctl`), and local-switch reporting (`outlet_overrides`). |
| **`(5+N) .. 20`** *(e.g. `13 .. 20`)* | *None* (unpopulated PDU Pro AC slots) | `"name": "Not fitted 13..20"`, **`"outlet_caps": 0`**, **`"relay_state": false`**, `"0.00"` readings | Relay & meter capability bits are `0` (disabled); always reported `false`; commands ignored and pushed back as `false` in `outlet_overrides`. |

*(On `UP6`, physical outlets `1..7` map to UniFi `1..7`, and optional `--follow8 K` causes physical outlet `8` to mirror UniFi outlet `K`.)*

---

## 3. HTTP Transport

All informs use plain HTTP/1.1 `POST` to `/inform` on port `8080` (payload security is provided by the inner `TNBU` AES-128-GCM layer):

```http
POST /inform HTTP/1.1
Host: 192.168.14.1:8080
Accept: */*
User-Agent: AirControl Agent v1.0
Content-Type: application/x-binary
Content-Length: <40 + len(json) + 16>
Connection: Close

<binary TNBU packet>
```

*Note: UniFi Network (Tomcat/Java) may reply with either `Content-Length` or `Transfer-Encoding: chunked`; clients must handle chunked HTTP responses.*

### HTTP Status Codes
| HTTP Status | Controller State | Client Action |
| :--- | :--- | :--- |
| **`200 OK`** | Adopted (or provisioning adoption); body is encrypted `TNBU` frame | Decrypt with current `authkey` and process JSON `_type` |
| **`400 Bad Request`** | `Server Reject` — bad `TNBU` header, MAC mismatch, or AES-GCM auth tag failure (key mismatch) | Log decrypt/key error; verify 16-byte IV GHASH $J_0$ derivation and stored `authkey` |
| **`404 Not Found`** | **Normal pre-adoption response** on UniFi Network 11+ (empty body), or device was deleted while offline | Keep informing with `default: true` (pre-adoption) or retry with backoff |
| **`503 Service Unavailable`** | Controller starting up / busy | Retry with backoff |

---

## 4. Binary `TNBU` Packet Format (40-Byte Header + AES-128-GCM)

Every HTTP request body and HTTP `200 OK` response body is a single binary `TNBU` packet. All integers are **big-endian**.

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|      'T'      |      'N'      |      'B'      |      'U'      |  0x00..0x03  Magic ("TNBU")
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                    Packet Version = 0                         |  0x04..0x07  uint32 BE
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   Device MAC[0..3]                            |  0x08..0x0B  6-byte raw MAC
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|       Device MAC[4..5]        |        Flags = 0x0009         |  0x0C..0x0F  MAC[4..5] + uint16 BE
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
|                 Random IV / Nonce (16 bytes)                  |  0x10..0x1F  16-byte CSPRNG IV
|                                                               |
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     Data Version = 1                          |  0x20..0x23  uint32 BE (1 = JSON)
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|              Payload Length = len(CT) + 16                    |  0x24..0x27  uint32 BE
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
~          AES-128-GCM Ciphertext (len(JSON) bytes)             ~  0x28..0x28+N-1
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|               AES-128-GCM Auth Tag (16 bytes)                 |  0x28+N..0x28+N+15
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

### Header Field Reference
| Offset | Size | Type | Value | Description |
| :--- | :--- | :--- | :--- | :--- |
| `0x00` | 4 B | ASCII | `"TNBU"` (`54 4E 42 55`) | Packet magic |
| `0x04` | 4 B | `uint32` BE | `0` | Packet envelope version |
| `0x08` | 6 B | `uint8[6]` | Device MAC | Stable hardware MAC (must match JSON `"mac"` across Wi-Fi/LAN failover) |
| `0x0E` | 2 B | `uint16` BE | `0x0009` | `0x0001` (`ENCRYPTED`) \| `0x0008` (`GCM`); compression bits `0x0002` (zlib) & `0x0004` (snappy) are `0` |
| `0x10` | 16 B | `uint8[16]` | Random IV | Fresh 16-byte cryptographic nonce per packet |
| `0x20` | 4 B | `uint32` BE | `1` | Data format (`1` = uncompressed UTF-8 JSON) |
| `0x24` | 4 B | `uint32` BE | `N + 16` | Ciphertext byte length `N` plus 16-byte GCM tag (`total_len = 40 + N + 16`) |
| `0x28` | `N` B | Bytes | Ciphertext | AES-128-GCM encrypted JSON |
| `0x28+N` | 16 B | Bytes | GCM Tag | 128-bit authentication tag over 40-byte AAD + `N`-byte ciphertext |

### Critical Cryptographic Rules
1. **40-Byte AAD:** The entire 40-byte `TNBU` header (`bytes[0..39]`) is passed as Additional Authenticated Data (AAD) to AES-128-GCM.
2. **16-Byte IV (`len(IV) == 16 != 12`):** Unlike TLS (12-byte IV), `TNBU` uses a **16-byte IV**. Per **NIST SP 800-38D §7.1**, the initial counter block $J_0$ **must** be computed via GHASH rather than `IV || 0x00000001`:
   $$J_0 = \text{GHASH}_H(\text{IV}_{16} \parallel 0^{64} \parallel \text{be64}(128))$$
   - `mbedtls_gcm_crypt_and_tag(..., iv, 16, hdr, 40, ...)` (ESP32), Python `AESGCM(key).encrypt(iv_16, pt, hdr_40)`, and our clean-room [`unifi_gcm.c`](../openwrt-overlay/package/mfi/mfi-tools/src/unifi_gcm.c) all implement this exact derivation.
3. **Keys:**
   - **Pre-adoption (`default: true`):** `MD5("ubnt")` = `ba86f2bbe107c7c57eb5f2690775c712`.
   - **Post-adoption (`default: false`):** 16-byte random key assigned by the controller (`32` hex characters). The adoption reply itself is encrypted with the default key; the very next `/inform` and all future packets use the new key.

---

## 5. Inform JSON Schemas (Device → Server)

### A. Metered PDU Schema (`model: "USPPDUP"`)
Used by `mfi-mcalite` to display per-socket `V`, `A`, `W`, `PF` and total power consumption in UniFi Network:

```json
{
  "bootrom_version": "2.0.6-2.0.17-1",
  "cfgversion": "f4df823ab51ceb06",
  "connect_request_ip": "",
  "connect_request_port": "",
  "default": false,
  "hostname": "mPower-GPL",
  "if_table": [],
  "inform_url": "http://192.168.14.1:8080/inform",
  "inform_ip": "192.168.14.1",
  "ip": "192.168.14.165",
  "isolated": false,
  "locating": false,
  "internet": true,
  "mac": "44:d9:e7:dc:0a:3f",
  "model": "USPPDUP",
  "model_display": "USP PDU Pro",
  "required_version": "5.28.0",
  "serial": "44D9E7DC0A3F",
  "state": 4,
  "_default_key": false,
  "time": 1798009801,
  "uplink": "eth0",
  "uptime": 25620,
  "version": "7.2.123.16565",
  "sys_stats": { "mem_total": 29294592, "mem_used": 17141760 },
  "outlet_enabled": true,
  "board_rev": 1,
  "hw_caps": 128,
  "country_code": 840,
  "inform_as_notif": false,
  "manufacturer_id": 4,
  "outlet_table": [
    { "index": 1, "name": "USB Outlet 1", "relay_state": false, "outlet_caps": 0, "outlet_type": 1 },
    { "index": 2, "name": "USB Outlet 2", "relay_state": false, "outlet_caps": 0, "outlet_type": 1 },
    { "index": 3, "name": "USB Outlet 3", "relay_state": false, "outlet_caps": 0, "outlet_type": 1 },
    { "index": 4, "name": "USB Outlet 4", "relay_state": false, "outlet_caps": 0, "outlet_type": 1 },
    {
      "index": 5,
      "name": "Outlet 1",
      "relay_state": true,
      "outlet_caps": 3,
      "outlet_voltage": "117.75",
      "outlet_current": "0.352",
      "outlet_power": "39.80",
      "outlet_power_factor": "0.96"
    },
    "... indices 6..12 (physical outlets 2..8) ...",
    {
      "index": 20,
      "name": "Not fitted 20",
      "relay_state": false,
      "outlet_caps": 0,
      "outlet_voltage": "0.00",
      "outlet_current": "0.000",
      "outlet_power": "0.00",
      "outlet_power_factor": "0.00"
    }
  ],
  "outlet_ac_power_budget": "1875.000",
  "outlet_ac_power_consumption": "39.800",
  "ethernet_table": [{ "mac": "44:d9:e7:dc:0a:3f", "name": "eth0", "num_port": 1 }],
  "port_table": [{
    "port_idx": 1, "ifname": "eth0", "name": "Port 1", "media": "FE",
    "poe_caps": 0, "is_uplink": true, "up": true, "speed": 100, "full_duplex": true
  }]
}
```

### B. Strip / Plug Schema (`model: "UP6"` or `"UP1"`)
Uses AP-style tables (`"radio_table": [], "vap_table": [], "rssi": -45`, `"state": 2`) and per-outlet `has_relay` / `has_metering` flags with long `outlet_caps` (`65537` = `0x10001` AC+Relay, `65539` = `0x10003` AC+Relay+Meter):

```json
"outlet_table": [
  {
    "index": 1,
    "name": "Outlet 1",
    "has_relay": true,
    "has_metering": true,
    "relay_state": true,
    "outlet_caps": 65539,
    "outlet_voltage": "120.45",
    "outlet_current": "0.512",
    "outlet_power": "58.90",
    "outlet_power_factor": "0.96"
  }
]
```

### C. Reporting Local Relay Changes (`outlet_overrides`)
When an outlet is switched locally (via the mFi Web UI, REST API, `mfi-ctl`, cron schedule, or over-current protection), `mfi-mcalite` detects the change in `/var/run/mfi-cache.kv` within one poll tick and includes `"outlet_overrides"` once on an immediate `/inform`:

```json
"outlet_overrides": [
  { "index": 1, "relay_state": false },
  "... indices 2..4 false, 5..12 live hardware state, 13..20 false ..."
]
```
*(Important: `outlet_overrides` must **only** be sent when a local change occurred or when pushing disabled dummy ports back to `false` — sending it on every regular inform can race with and undo a user's click in the UniFi UI.)*

---

## 6. Server Response Schemas (Server → Device)

Every decrypted `200 OK` JSON response contains a `"_type"` string.

### A. `"noop"` (Keepalive)
```json
{ "_type": "noop", "interval": 35 }
```
Updates the suggested inform interval (typically `10` s right after provisioning, settling to `35` s once idle). When STUN (`connect_request_port`) is unavailable, `mfi-mcalite` caps its actual sleep interval to `--interval` (default `5` s) so UI actions never wait 35 seconds.

### B. `"setparam"` (Provisioning & Outlet ON/OFF Switching)
UniFi Network sends `"key=value"` configuration lines inside `"mgmt_cfg"` and `"system_cfg"` (formatted either as a newline-delimited string `"k1=v1\nk2=v2\n"` or a JSON array of `"k=v"` strings):

```json
{
  "_type": "setparam",
  "cfgversion": "f4df823ab51ceb06",
  "interval": 10,
  "mgmt_cfg": "capability=notif,fastapply-bg,notif-assoc-stat\ncfgversion=f4df823ab51ceb06\nled_enabled=true\nstun_url=stun://192.168.14.1:3478/\nmgmt_url=https://192.168.14.1:8443/manage/site/default\n",
  "system_cfg": "unifi.version=11.1.61\n...\noutlet.status=enabled\noutlet.1.relay_state=disabled\n...\noutlet.5.relay_state=enabled\n...\noutlet.20.relay_state=disabled\n"
}
```

#### Key `setparam` Rules Verified Against UniFi Network 11.1.61
1. **`enabled` / `disabled` strings:** UniFi Network sends `outlet.<N>.relay_state=enabled` or `disabled` (not `true` / `false`) inside `system_cfg`, and emits **all outlets (`1..N`) on every click**. Clients must accept `enabled`, `true`, `on`, `1` as ON and `disabled`, `false`, `off`, `0` as OFF (ignoring unknown tokens).
2. **`cfgversion` confirmation:** Persist the 16-hex-character `cfgversion` to non-volatile storage and immediately send a confirmation `/inform` with `"cfgversion": "<new>", "inform_as_notif": true, "notif_reason": "setparam"`. Until that confirmation arrives, UniFi shows **`"Getting Ready"`**.
3. **Additional keys handled by `mfi-mcalite`:**
   - `authkey=<32-hex>` (`mgmt_cfg`): Stores new 16-byte AES-GCM key and marks device `adopted = true`.
   - `inform_url`, `stun_url` (`mgmt_cfg`): Updates controller & STUN endpoints.
   - `led_enabled=true|false` (`mgmt_cfg`), `lcm.brightness=0..100`, `lcm.night_mode_begins=HH:MM`, `lcm.night_mode_ends=HH:MM`, `lcm.night_mode_enabled=enabled|disabled` (`system_cfg`): Drives the mFi status LED (steady on vs dark during night mode or brightness `0`).
   - `outlet.status=enabled|disabled`, `resolv.host.1.name=<hostname>`.

### C. `"cmd"` & Top-Level Action Replies
UniFi Network 11 sends some actions inside `{"_type": "cmd", "cmd": "..."}` and others (`setdefault`, `reboot`, `upgrade`) directly as top-level `"_type"` values. Clients should support **both** forms:

| Command (`cmd` or `_type`) | Payload Fields | Required Device Behavior |
| :--- | :--- | :--- |
| **`"set-adopt"`** | `"key": "<32-hex>"`, `"uri": "http://..."` | Save new 16-byte `authkey` (and `inform_url` if `http://`), set `adopted = true`, immediately re-inform under new key. |
| **`"relayctl"`** | `"outlet_table": [{"index": N}, ...]`, plus `"timeout": <sec>` (PDU) or `"period": <ms>` (UP6, min `1000`), optional `"action": "once"\|"continue"\|"stop"` | Non-blocking outlet power-cycle: switch target physical outlet(s) OFF, start monotonic timer (`timeout * 1000` or `period`, default `5000` ms), inform immediately, then switch back ON when timer expires and inform again. |
| **`"set-locate"` / `"locate"`** | — | Blink status LED (`timer` trigger) and report `"locating": true`. |
| **`"unset-locate"` / `"unlocate"`** | — | Restore status LED and report `"locating": false`. |
| **`"reboot"`** | optional `"reboot_type": "soft"` | Cleanly reboot device. *(On exit, `mfi-mcalite` restores any outlet mid-`relayctl` OFF back to ON.)* |
| **`"setdefault"`** | — | Sent when clicking **Remove / Forget** in UniFi: delete saved state, revert `authkey` to `MD5("ubnt")`, clear `cfgversion`, set `default: true`, and re-inform. |
| **`"upgrade"`** | `"url": "http://..."` | Firmware OTA push. **Intentionally blocked** in `mfi-mcalite` (`blocked_upgrades++`) so vendor UP6/MT7628 binaries are never flashed onto AR9331 hardware. |

---

## 7. RFC 5389 STUN Push Wakeups (UDP Port `3478`)

1. Bind a persistent UDP socket on ephemeral port `0`.
2. Every **30 seconds**, send a 20-byte **STUN Binding Request** to `stun_url`:
   - Bytes `0..1`: `0x0001` (Binding Request)
   - Bytes `2..3`: `0x0000` (Message Length = `0`)
   - Bytes `4..7`: `0x2112A442` (Magic Cookie)
   - Bytes `8..19`: 12-byte random Transaction ID (`txid`)
3. When a **Binding Response (`0x0101`)** arrives from the STUN server IP with matching `txid`, parse attribute `0x0020` (`XOR-MAPPED-ADDRESS`, IPv4 family `0x01`):
   - `mapped_port = be16(attr_val[2..3]) ^ 0x2112`
   - `mapped_ip   = be32(attr_val[4..7]) ^ 0x2112A442`
   - Report these in `/inform` as `"connect_request_ip"` and `"connect_request_port"` (string).
4. When any **unsolicited packet** arrives from the STUN server IP (`0x0011` Binding Indication, `0x0001` Binding Request, or non-matching `txid`), immediately send `POST /inform` with `"inform_as_notif": true, "notif_reason": "stun"`.

---

## 8. OpenWrt `mfi-mcalite` Implementation Details

Source files in [`openwrt-overlay/package/mfi/mfi-tools/src/`](../openwrt-overlay/package/mfi/mfi-tools/src/):
- [`unifi_gcm.c`](../openwrt-overlay/package/mfi/mfi-tools/src/unifi_gcm.c) / [`unifi_gcm.h`](../openwrt-overlay/package/mfi/mfi-tools/src/unifi_gcm.h): Zero-dependency AES-128-GCM with NIST SP 800-38D 16-byte IV GHASH $J_0$ support.
- [`unifi_proto.c`](../openwrt-overlay/package/mfi/mfi-tools/src/unifi_proto.c) / [`unifi_proto.h`](../openwrt-overlay/package/mfi/mfi-tools/src/unifi_proto.h): `TNBU` framing, `UP1` / `UP6` / `USPPDUP` JSON builder, chunked-safe response parser, and RFC 5389 STUN codec.
- [`mfi-mcalite.c`](../openwrt-overlay/package/mfi/mfi-tools/src/mfi-mcalite.c): Event-driven daemon (`250 ms` `select()` loop):
  - **Hardware isolation:** Reads `/var/run/mfi-cache.kv` (refusing to fabricate data if `mfid` is stale) and sends relay commands over `/var/run/mfid.sock` (respecting `mfid` user locks and over-current trip latches).
  - **Stable MAC & true route IP:** Pins the hardware MAC (`br-lan` / `eth0`) across Wi-Fi failover so adoption never drops, and determines `"ip"` via a UDP `connect()` route lookup toward the controller so bridge fallback aliases (`10.10.10.10`) are never misreported.
  - **Non-blocking WAN check:** Forks `ping -q -c 2 -W 2 <host>` every 30 s (`mfi.watchdog.target`, default `1.1.1.1`) and reports `"internet": false` after 2 consecutive failures in `USPPDUP` mode.

---

## 9. ESP32 Reference Implementation (UniFi Network 11 Ready)

Works out-of-the-box with **UniFi Network 11+** on any ESP32 relay board (single socket `UP1`, 6-port strip `UP6`, or metered `USPPDUP`) using built-in hardware-accelerated `mbedtls/gcm.h` and non-blocking `relayctl` timers:

```cpp
/*
 * esp32_unifi_mcalite.ino - Adopt any ESP32 socket or power strip into UniFi Network 11+
 * License: GPL-2.0-or-later
 * Dependencies: Built-in ESP32 WiFi, WiFiUdp, Preferences, mbedtls/gcm.h
 */
#include <WiFi.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#include <mbedtls/gcm.h>
#include <esp_system.h>

/* --- User Configuration --- */
static const char* WIFI_SSID   = "YOUR_WIFI_SSID";
static const char* WIFI_PASS   = "YOUR_WIFI_PASSWORD";
static const char* DEFAULT_URL = "http://192.168.14.1:8080/inform";
static const char* MODEL_CODE  = "UP6";   // "UP1" (1-socket), "UP6" (6-port), or "USPPDUP" (metered PDU)
static const int   RELAY_PINS[] = { 16, 17, 18, 19, 21, 22 };
static const int   NUM_OUTLETS  = sizeof(RELAY_PINS) / sizeof(RELAY_PINS[0]);
static const bool  RELAY_ACTIVE_HIGH = true;

/* Well-known UniFi pre-adoption key: MD5("ubnt") */
static const uint8_t DEFAULT_KEY[16] = {
  0xba, 0x86, 0xf2, 0xbb, 0xe1, 0x07, 0xc7, 0xc5,
  0x7e, 0xb5, 0xf2, 0x69, 0x07, 0x75, 0xc7, 0x12
};

Preferences prefs;
WiFiUDP stunUdp;
uint8_t devMac[6], authKey[16], stunTxId[12];
bool adopted = false, immediateInform = true;
bool relayState[8] = { true, true, true, true, true, true, true, true };
uint32_t cycleRestoreAtMs[8] = { 0 };
String cfgVersion = "", informUrl = DEFAULT_URL, stunHost = "", mappedIp = "", notifReason = "";
uint16_t stunPort = 3478, mappedPort = 0;
uint32_t pollIntervalMs = 5000, lastInformMs = 0, lastStunMs = 0;

static bool isPdu()   { return strcmp(MODEL_CODE, "USPPDUP") == 0; }
static int  idxBase() { return isPdu() ? 4 : 0; }

static void putBE16(uint8_t* p, uint16_t v) { p[0] = v >> 8; p[1] = v & 0xFF; }
static void putBE32(uint8_t* p, uint32_t v) {
  p[0] = (v >> 24) & 0xFF; p[1] = (v >> 16) & 0xFF;
  p[2] = (v >> 8) & 0xFF;  p[3] = v & 0xFF;
}
static uint16_t getBE16(const uint8_t* p) { return (uint16_t(p[0]) << 8) | p[1]; }
static uint32_t getBE32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

static bool parseHexKey(const String& hex, uint8_t out[16]) {
  if (hex.length() < 32) return false;
  for (int i = 0; i < 16; i++) {
    char b[3] = { hex[i * 2], hex[i * 2 + 1], 0 };
    char* end = nullptr;
    unsigned long v = strtoul(b, &end, 16);
    if (end != b + 2) return false;
    out[i] = (uint8_t)v;
  }
  return true;
}

static void applyRelay(int hwIdx1Based, bool on) {
  if (hwIdx1Based < 1 || hwIdx1Based > NUM_OUTLETS) return;
  relayState[hwIdx1Based - 1] = on;
  digitalWrite(RELAY_PINS[hwIdx1Based - 1], (on == RELAY_ACTIVE_HIGH) ? HIGH : LOW);
}

/* --- TNBU AES-128-GCM Framing (40-byte AAD, 16-byte IV, 16-byte Tag) --- */
static size_t tnbuEncode(const uint8_t* pt, size_t ptLen, uint8_t* out) {
  uint8_t iv[16];
  esp_fill_random(iv, sizeof(iv));

  out[0] = 'T'; out[1] = 'N'; out[2] = 'B'; out[3] = 'U';
  putBE32(out + 4, 0);
  memcpy(out + 8, devMac, 6);
  putBE16(out + 14, 0x0009);
  memcpy(out + 16, iv, 16);
  putBE32(out + 32, 1);
  putBE32(out + 36, ptLen + 16);

  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, authKey, 128);
  mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT,
                            ptLen, iv, 16, out, 40,
                            pt, out + 40, 16, out + 40 + ptLen);
  mbedtls_gcm_free(&gcm);
  return 40 + ptLen + 16;
}

static int tnbuDecode(const uint8_t* pkt, size_t pktLen, char* jsonOut, size_t cap) {
  if (pktLen < 56 || memcmp(pkt, "TNBU", 4) != 0) return -1;
  if (getBE32(pkt + 4) != 0 || getBE16(pkt + 14) != 0x0009 || getBE32(pkt + 32) != 1) return -2;
  uint32_t plen = getBE32(pkt + 36);
  if (plen < 16 || 40 + plen != pktLen) return -3;
  size_t ctLen = plen - 16;
  if (ctLen + 1 > cap) return -4;

  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, authKey, 128);
  int rc = mbedtls_gcm_auth_decrypt(&gcm, ctLen,
                                    pkt + 16, 16, pkt, 40,
                                    pkt + 40 + ctLen, 16,
                                    pkt + 40, (uint8_t*)jsonOut);
  mbedtls_gcm_free(&gcm);
  if (rc == 0) jsonOut[ctLen] = '\0';
  return rc;
}

static bool parseUrl(const String& url, String& host, uint16_t& port, String& path, uint16_t defPort) {
  int p = url.indexOf("://");
  String rest = (p >= 0) ? url.substring(p + 3) : url;
  int slash = rest.indexOf('/');
  String hostPort = (slash >= 0) ? rest.substring(0, slash) : rest;
  path = (slash >= 0) ? rest.substring(slash) : "/inform";
  int colon = hostPort.indexOf(':');
  if (colon >= 0) { host = hostPort.substring(0, colon); port = hostPort.substring(colon + 1).toInt(); }
  else            { host = hostPort; port = defPort; }
  return host.length() > 0;
}

/* --- RFC 5389 STUN Client --- */
static void sendStunBinding() {
  if (stunHost.isEmpty()) return;
  uint8_t req[20];
  esp_fill_random(stunTxId, 12);
  putBE16(req + 0, 0x0001);
  putBE16(req + 2, 0);
  putBE32(req + 4, 0x2112A442);
  memcpy(req + 8, stunTxId, 12);
  stunUdp.beginPacket(stunHost.c_str(), stunPort);
  stunUdp.write(req, 20);
  stunUdp.endPacket();
  lastStunMs = millis();
}

static void pollStun() {
  int n = stunUdp.parsePacket();
  if (n < 20) return;
  uint8_t buf[128];
  n = stunUdp.read(buf, min(n, (int)sizeof(buf)));
  if (n < 20 || getBE32(buf + 4) != 0x2112A442) return;

  uint16_t mtype = getBE16(buf + 0);
  if (mtype == 0x0011 || mtype == 0x0001 || memcmp(buf + 8, stunTxId, 12) != 0) {
    notifReason = "stun";
    immediateInform = true;
    return;
  }
  if (mtype == 0x0101) {
    uint16_t mlen = getBE16(buf + 2);
    size_t off = 20;
    while (off + 4 <= 20 + mlen && off + 4 <= (size_t)n) {
      uint16_t atype = getBE16(buf + off), alen = getBE16(buf + off + 2);
      if ((atype == 0x0020 || atype == 0x0001) && alen >= 8 && buf[off + 5] == 1) {
        uint16_t port = getBE16(buf + off + 6);
        uint32_t ip   = getBE32(buf + off + 8);
        if (atype == 0x0020) { port ^= 0x2112; ip ^= 0x2112A442; }
        char ipStr[24];
        snprintf(ipStr, sizeof(ipStr), "%u.%u.%u.%u",
                 (ip >> 24) & 0xFF, (ip >> 16) & 0xFF, (ip >> 8) & 0xFF, ip & 0xFF);
        if (mappedIp != ipStr || mappedPort != port) {
          mappedIp = ipStr; mappedPort = port; immediateInform = true;
        }
        return;
      }
      off += 4 + ((alen + 3) & ~3);
    }
  }
}

/* --- Build Inform JSON (UP1 / UP6 / USPPDUP) --- */
static String buildInformJson(const String& serverIp) {
  char macStr[18], serStr[13];
  snprintf(macStr, sizeof(macStr), "%02x:%02x:%02x:%02x:%02x:%02x",
           devMac[0], devMac[1], devMac[2], devMac[3], devMac[4], devMac[5]);
  snprintf(serStr, sizeof(serStr), "%02X%02X%02X%02X%02X%02X",
           devMac[0], devMac[1], devMac[2], devMac[3], devMac[4], devMac[5]);

  bool pdu = isPdu();
  int base = idxBase();
  String j = "{";
  j += "\"bootrom_version\":\"2.0.6-2.0.17-1\",";
  j += "\"cfgversion\":\"" + cfgVersion + "\",";
  j += "\"connect_request_ip\":\"" + mappedIp + "\",";
  j += "\"connect_request_port\":\"" + (mappedPort ? String(mappedPort) : String("")) + "\",";
  j += "\"default\":" + String(adopted ? "false" : "true") + ",";
  j += "\"hostname\":\"ESP32-SmartPower\",\"if_table\":[],";
  if (!pdu) j += "\"radio_table\":[],\"vap_table\":[],\"rssi\":" + String(WiFi.RSSI()) + ",";
  j += "\"inform_url\":\"" + informUrl + "\",\"inform_ip\":\"" + serverIp + "\",";
  j += "\"ip\":\"" + WiFi.localIP().toString() + "\",\"isolated\":false,\"locating\":false,";
  j += "\"mac\":\"" + String(macStr) + "\",\"model\":\"" + String(MODEL_CODE) + "\",";
  j += String("\"model_display\":\"") + (pdu ? "USP PDU Pro" : "UniFi Smart Power 6-Port Power Strip") + "\",";
  j += String("\"required_version\":\"") + (pdu ? "5.28.0" : "2.1.3") + "\",";
  j += "\"serial\":\"" + String(serStr) + "\",";
  if (pdu) j += String("\"state\":") + (adopted ? "4" : "1") + ",\"_default_key\":" + (adopted ? "false" : "true") + ",";
  else     j += "\"state\":2,";
  j += "\"uplink\":\"eth0\",\"uptime\":" + String(millis() / 1000) + ",\"time\":" + String(millis() / 1000) + ",";
  j += String("\"version\":\"") + (pdu ? "7.2.123.16565" : "2.2.6.946") + "\",";
  j += "\"sys_stats\":{\"mem_total\":" + String(ESP.getHeapSize()) +
       ",\"mem_used\":" + String(ESP.getHeapSize() - ESP.getFreeHeap()) + "},";
  j += "\"outlet_enabled\":true,\"board_rev\":1,\"hw_caps\":128,\"country_code\":840,\"manufacturer_id\":4,";
  j += "\"inform_as_notif\":" + String(notifReason.length() ? "true" : "false") + ",";
  if (notifReason.length()) j += "\"notif_reason\":\"" + notifReason + "\",";
  j += "\"outlet_table\":[";
  for (int i = 1; pdu && i <= 4; i++)
    j += "{\"index\":" + String(i) + ",\"name\":\"USB Outlet " + String(i) +
         "\",\"relay_state\":false,\"outlet_caps\":0,\"outlet_type\":1},";
  for (int i = 0; i < NUM_OUTLETS; i++) {
    if (i > 0) j += ",";
    if (pdu)
      j += "{\"index\":" + String(i + 1 + base) + ",\"name\":\"Outlet " + String(i + 1) +
           "\",\"relay_state\":" + String(relayState[i] ? "true" : "false") +
           ",\"outlet_caps\":3,\"outlet_voltage\":\"120.00\",\"outlet_current\":\"0.000\","
           "\"outlet_power\":\"0.00\",\"outlet_power_factor\":\"0.00\"}";
    else
      j += "{\"index\":" + String(i + 1) + ",\"has_relay\":true,\"has_metering\":false,\"relay_state\":" +
           String(relayState[i] ? "true" : "false") + ",\"outlet_caps\":65537}";
  }
  for (int i = base + NUM_OUTLETS + 1; pdu && i <= 20; i++)
    j += ",{\"index\":" + String(i) + ",\"name\":\"Not fitted " + String(i) +
         "\",\"relay_state\":false,\"outlet_caps\":0,\"outlet_voltage\":\"0.00\","
         "\"outlet_current\":\"0.000\",\"outlet_power\":\"0.00\",\"outlet_power_factor\":\"0.00\"}";
  j += "]";
  if (pdu) {
    j += ",\"outlet_ac_power_budget\":\"1875.000\",\"outlet_ac_power_consumption\":\"0.000\"";
    j += ",\"ethernet_table\":[{\"mac\":\"" + String(macStr) + "\",\"name\":\"eth0\",\"num_port\":1}]";
    j += ",\"port_table\":[{\"port_idx\":1,\"ifname\":\"eth0\",\"name\":\"Port 1\",\"media\":\"FE\","
         "\"poe_caps\":0,\"is_uplink\":true,\"up\":true,\"speed\":100,\"full_duplex\":true}]";
  }
  j += "}";
  return j;
}

/* --- Handle setparam key=value lines (UniFi Network 11 sends enabled/disabled!) --- */
static void handleKvLine(String kv) {
  kv.trim();
  int eq = kv.indexOf('=');
  if (eq <= 0) return;
  String k = kv.substring(0, eq), v = kv.substring(eq + 1);

  if (k == "authkey" && parseHexKey(v, authKey)) {
    adopted = true;
    prefs.putBytes("authkey", authKey, 16);
    prefs.putBool("adopted", true);
  } else if (k == "cfgversion" && v.length() == 16) {
    cfgVersion = v;
    prefs.putString("cfgver", cfgVersion);
  } else if (k == "inform_url" && v.startsWith("http://")) {
    informUrl = v;
    prefs.putString("inform", informUrl);
  } else if (k == "stun_url") {
    String dummy;
    parseUrl(v, stunHost, stunPort, dummy, 3478);
    prefs.putString("stun_h", stunHost);
    prefs.putUShort("stun_p", stunPort);
    sendStunBinding();
  } else if (k.startsWith("outlet.") && k.endsWith(".relay_state")) {
    int idx = k.substring(7, k.indexOf('.', 7)).toInt() - idxBase();
    if (idx >= 1 && idx <= NUM_OUTLETS) {
      if (v == "enabled" || v == "true" || v == "on" || v == "1") {
        cycleRestoreAtMs[idx - 1] = 0;
        applyRelay(idx, true);
      } else if (v == "disabled" || v == "false" || v == "off" || v == "0") {
        cycleRestoreAtMs[idx - 1] = 0;
        applyRelay(idx, false);
      }
    }
  }
}

/* Split decoded JSON string literals on '\n' so multi-line system_cfg blobs work */
static void parseSetparam(const String& resp) {
  int i = 0, n = resp.length();
  while (i < n) {
    if (resp[i++] != '"') continue;
    String s = "";
    while (i < n && resp[i] != '"') {
      char c = resp[i++];
      if (c == '\\' && i < n) {
        char e = resp[i++];
        if (e == 'n') c = '\n';
        else if (e == 'r') c = '\r';
        else if (e == 't') c = '\t';
        else c = e;
      }
      s += c;
    }
    i++; // closing '"'
    if (s.indexOf('=') <= 0) continue;
    int start = 0;
    while (start < (int)s.length()) {
      int nl = s.indexOf('\n', start);
      if (nl < 0) nl = s.length();
      handleKvLine(s.substring(start, nl));
      start = nl + 1;
    }
  }
}

static String extractJsonStr(const String& j, const char* key) {
  int k = j.indexOf(String("\"") + key + "\"");
  if (k < 0) return "";
  int q1 = j.indexOf('"', j.indexOf(':', k) + 1);
  int q2 = (q1 >= 0) ? j.indexOf('"', q1 + 1) : -1;
  return (q1 >= 0 && q2 > q1) ? j.substring(q1 + 1, q2) : "";
}

static void sendInform() {
  String host, path; uint16_t port = 8080;
  if (!parseUrl(informUrl, host, port, path, 8080)) return;
  WiFiClient client;
  if (!client.connect(host.c_str(), port, 5000)) return;

  String json = buildInformJson(client.remoteIP().toString());
  static uint8_t txBuf[8192], rxBuf[8192];
  size_t txLen = tnbuEncode((const uint8_t*)json.c_str(), json.length(), txBuf);

  client.printf("POST %s HTTP/1.1\r\nHost: %s:%u\r\nAccept: */*\r\n"
                "User-Agent: AirControl Agent v1.0\r\n"
                "Content-Type: application/x-binary\r\n"
                "Content-Length: %u\r\nConnection: Close\r\n\r\n",
                path.c_str(), host.c_str(), port, (unsigned)txLen);
  client.write(txBuf, txLen);

  String statusLine = client.readStringUntil('\n');
  if (statusLine.indexOf(" 200 ") < 0) { client.stop(); return; } // 404 before adoption is normal
  while (client.connected()) {
    String h = client.readStringUntil('\n');
    if (h == "\r" || h.length() == 0) break;
  }

  size_t rxLen = 0; unsigned long t0 = millis();
  while ((client.connected() || client.available()) && millis() - t0 < 5000 && rxLen < sizeof(rxBuf))
    if (client.available()) rxBuf[rxLen++] = client.read();
  client.stop();

  static char decJson[8192];
  if (tnbuDecode(rxBuf, rxLen, decJson, sizeof(decJson)) != 0) return;

  notifReason = "";
  String resp(decJson);
  String rtype = extractJsonStr(resp, "_type");
  String cmd   = extractJsonStr(resp, "cmd");

  if (rtype == "setparam") {
    parseSetparam(resp);
    notifReason = "setparam";
    immediateInform = true;
  } else if (cmd == "set-adopt") {
    if (parseHexKey(extractJsonStr(resp, "key"), authKey)) {
      adopted = true;
      prefs.putBytes("authkey", authKey, 16);
      prefs.putBool("adopted", true);
      String uri = extractJsonStr(resp, "uri");
      if (uri.startsWith("http://")) { informUrl = uri; prefs.putString("inform", informUrl); }
      immediateInform = true;
    }
  } else if (rtype == "setdefault" || cmd == "setdefault") {
    prefs.clear();
    adopted = false;
    memcpy(authKey, DEFAULT_KEY, 16);
    cfgVersion = "";
    informUrl = DEFAULT_URL;
    immediateInform = true;
  } else if (rtype == "reboot" || cmd == "reboot") {
    ESP.restart();
  } else if (cmd == "relayctl") {
    uint32_t offMs = 5000;
    int tPos = resp.indexOf("\"timeout\"");
    int pPos = resp.indexOf("\"period\"");
    if (tPos >= 0) offMs = max(1L, resp.substring(resp.indexOf(':', tPos) + 1).toInt()) * 1000UL;
    else if (pPos >= 0) offMs = max(1000L, resp.substring(resp.indexOf(':', pPos) + 1).toInt());

    int idxPos = resp.indexOf("\"index\"");
    while (idxPos >= 0) {
      int hwIdx = resp.substring(resp.indexOf(':', idxPos) + 1).toInt() - idxBase();
      if (hwIdx >= 1 && hwIdx <= NUM_OUTLETS) {
        applyRelay(hwIdx, false);
        cycleRestoreAtMs[hwIdx - 1] = millis() + offMs;
      }
      idxPos = resp.indexOf("\"index\"", idxPos + 7);
    }
    notifReason = "event";
    immediateInform = true;
  }
}

void setup() {
  Serial.begin(115200);
  for (int i = 0; i < NUM_OUTLETS; i++) {
    pinMode(RELAY_PINS[i], OUTPUT);
    applyRelay(i + 1, true);
  }
  prefs.begin("mcalite", false);
  adopted = prefs.getBool("adopted", false);
  if (adopted && prefs.getBytesLength("authkey") == 16) prefs.getBytes("authkey", authKey, 16);
  else { adopted = false; memcpy(authKey, DEFAULT_KEY, 16); }
  cfgVersion = prefs.getString("cfgver", "");
  informUrl  = prefs.getString("inform", DEFAULT_URL);
  stunHost   = prefs.getString("stun_h", "");
  stunPort   = prefs.getUShort("stun_p", 3478);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  while (WiFi.status() != WL_CONNECTED) delay(250);
  WiFi.macAddress(devMac);
  stunUdp.begin(0);
}

void loop() {
  pollStun();
  uint32_t now = millis();
  for (int i = 0; i < NUM_OUTLETS; i++) {
    if (cycleRestoreAtMs[i] && (int32_t)(now - cycleRestoreAtMs[i]) >= 0) {
      cycleRestoreAtMs[i] = 0;
      applyRelay(i + 1, true);
      notifReason = "event";
      immediateInform = true;
    }
  }
  if (stunHost.length() && now - lastStunMs > 30000) sendStunBinding();
  if (immediateInform || now - lastInformMs >= pollIntervalMs) {
    immediateInform = false;
    sendInform();
    lastInformMs = millis();
  }
  delay(20);
}
```
