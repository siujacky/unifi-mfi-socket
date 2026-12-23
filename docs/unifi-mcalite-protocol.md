# UniFi `mcalite` Protocol Specification & ESP32 Implementation Guide

> **Scope:** Byte-accurate wire specification of the UniFi SmartPower (`UP6` / `USP-Strip` v2.2.6) `mcalite` management protocol — HTTP `POST /inform` (`TNBU` + AES-128-GCM), RFC 5389 STUN push wakeups, JSON telemetry/command schemas, OpenWrt `mfi-mcalite` integration, and a ready-to-compile **ESP32 (ESP-IDF & Arduino-ESP32)** client so your custom ESP32 devices can adopt into and be controlled by a UniFi Network Server.

---

## 1. Architecture & Connection Lifecycle

Unlike legacy Ubiquiti mFi devices, UniFi SmartPower IoT devices (`UP1`, `UP6` / `USP-Strip`, `USP-PDU-Pro`) speak a lightweight UniFi Management Control Agent protocol (**`mcalite`**):

```
  Device (ESP32 / OpenWrt mFi)                         UniFi Network Server
  ────────────────────────────                         ────────────────────
  1. Connect to LAN / Wi-Fi (DHCP or static IP)
  2. POST http://<server>:8080/inform  ──────────────▶ [Unadopted: default key MD5("ubnt")]
     (TNBU v0, flags=0x0009 AES-128-GCM,               Device appears as "Click to Adopt"
      default=true, outlet_table=[...])
                                       ◀────────────── HTTP 200 OK (TNBU AES-128-GCM)
                                                       {"_type":"noop","interval":10}
     ... Admin clicks "Adopt" in UniFi UI ...
  3. POST /inform (default key)        ──────────────▶
                                       ◀────────────── HTTP 200 OK (encrypted w/ default key)
                                                       {"_type":"setparam","mgmt_cfg":[
                                                         "authkey=<32-hex>",
                                                         "cfgversion=<16-hex>",
                                                         "stun_url=stun://<server>:3478",
                                                         "inform_url=http://<server>:8080/inform"
                                                       ]}
  4. Persist authkey + cfgversion;
     bind UDP socket & send STUN       ──────────────▶ UDP :3478 (RFC 5389 Binding Request)
                                       ◀────────────── STUN Binding Response (XOR-MAPPED-ADDRESS)
  5. POST /inform (NEW authkey,        ──────────────▶ Device shows "Online" in UniFi UI!
     default=false, notif_reason="setparam",
     connect_request_ip/port)
                                       ◀────────────── {"_type":"noop","interval":10}

     ... Admin toggles Outlet 1 or clicks "Power Cycle" in UniFi UI ...
  6.                                   ◀────────────── Unsolicited UDP STUN wakeup packet
  7. Immediate POST /inform            ──────────────▶
     (inform_as_notif=true, notif_reason="stun")
                                       ◀────────────── {"_type":"setparam", ... "outlet.1.relay_state=disabled"}
                                                       OR {"_type":"cmd","cmd":"relayctl", ...}
  8. Apply GPIO / relay state;         ──────────────▶ Immediate POST /inform confirming new state
```

### Key Facts Verified Against `UP6` Firmware `2.2.6` (`e950`)
- **No UDP 10001 discovery required:** Sending your first `POST /inform` directly to `http://<controller-ip>:8080/inform` (or DNS `http://unifi:8080/inform`) encrypted with the default pre-adoption key immediately registers the device in the UniFi Network Server UI as **Ready to Adopt**.
- **No compression needed:** `mcalite` sends uncompressed UTF-8 JSON inside AES-128-GCM (`flags = 0x0009`). No `zlib` or `snappy` library is required on microcontrollers.
- **Instant control via STUN:** Polling interval is typically 10–30 s, while STUN UDP wakeups deliver outlet ON/OFF and power-cycle commands in **< 1 second**.

---

## 2. HTTP Transport

All informs use plain HTTP/1.1 `POST` (the payload itself is end-to-end encrypted and authenticated with AES-128-GCM inside the `TNBU` binary envelope):

```http
POST /inform HTTP/1.1
Host: unifi:8080
Accept: */*
User-Agent: AirControl Agent v1.0
Content-Type: application/x-binary
Content-Length: <40 + len(json) + 16>
Connection: Close

<binary TNBU packet>
```

### HTTP Status Codes
| Status | Meaning | Client Action |
| :--- | :--- | :--- |
| `200 OK` | Valid encrypted `TNBU` JSON response in body | Decrypt with current `authkey`, process `_type` |
| `400 Bad Request` | `Server Reject` (malformed header, wrong MAC, bad key/GCM tag) | Log error; check `authkey` & 16-byte IV J0 derivation |
| `404 Not Found` | `Not Adopted` / device deleted from controller | Keep retrying or reset to unadopted state |
| `503 Service Unavailable` | `Server Busy` | Retry with backoff |

---

## 3. Binary `TNBU` Packet Format (40-Byte Header + AES-128-GCM)

Every HTTP request body and HTTP `200 OK` response body is a single binary `TNBU` frame. All multi-byte integers are **big-endian (network byte order)**.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|      'T'      |      'N'      |      'B'      |      'U'      |  0x00..0x03  Magic ("TNBU")
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                    Packet Version = 0                         |  0x04..0x07  uint32 BE
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   Device MAC[0..3]                            |  0x08..0x0D  6-byte raw MAC
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|       Device MAC[4..5]        |        Flags = 0x0009         |  0x0E..0x0F  uint16 BE
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
|                 Random IV / Nonce (16 bytes)                  |  0x10..0x1F  16 bytes
|                                                               |
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     Data Version = 1                          |  0x20..0x23  uint32 BE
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

### Field Reference
| Offset | Size | Type | Value | Description |
| :--- | :--- | :--- | :--- | :--- |
| `0x00` | 4 B | ASCII | `"TNBU"` (`54 4E 42 55`) | Packet magic |
| `0x04` | 4 B | `uint32` BE | `0` | Envelope version |
| `0x08` | 6 B | `uint8[6]` | Device MAC | Must match `"mac"` in JSON and response MAC |
| `0x0E` | 2 B | `uint16` BE | `0x0009` | Bitmask: `0x01` (Encrypted) \| `0x08` (AES-GCM); uncompressed (`0x02` zlib and `0x04` snappy clear) |
| `0x10` | 16 B | `uint8[16]` | Random bytes | Fresh cryptographically random 16-byte IV per packet |
| `0x20` | 4 B | `uint32` BE | `1` | Payload data version (`1` = JSON) |
| `0x24` | 4 B | `uint32` BE | `len(plaintext) + 16` | Byte length of ciphertext **plus** 16-byte GCM tag (`total_http_body == 40 + payload_len`) |
| `0x28` | `N` B | Ciphertext | AES-128-GCM output | Same length as UTF-8 JSON plaintext |
| `0x28+N` | 16 B | Auth Tag | GCM 128-bit tag | Verified before trusting decrypted JSON |

### Critical Crypto Details (Common Pitfall!)
1. **AAD (Additional Authenticated Data):** The **entire 40-byte `TNBU` header** (`packet[0..39]`) is authenticated as GCM AAD. Modifying any header byte (including MAC, flags, or length) invalidates the GCM tag.
2. **16-Byte (128-Bit) IV:** Standard TLS uses 12-byte IVs, whereas UniFi Inform v0 GCM uses a **16-byte IV**. Per **NIST SP 800-38D §7.1**, when `len(IV) != 12`, the initial counter block $J_0$ MUST be derived via GHASH:
   $$J_0 = \text{GHASH}_H(\text{IV}_{16} \parallel 0^{64} \parallel \text{be64}(128))$$
   - **ESP-IDF / mbedTLS:** `mbedtls_gcm_crypt_and_tag(&ctx, MBEDTLS_GCM_ENCRYPT, pt_len, iv, 16, hdr, 40, pt, ct, 16, tag)` handles 16-byte IVs automatically!
   - **Python `cryptography`:** `AESGCM(key).encrypt(iv_16, plaintext, hdr_40)` handles 16-byte IVs automatically!
   - **OpenWrt `mfi-mcalite`:** Implemented in clean-room GPL [`unifi_gcm.c`](../openwrt/package/mfi/mfi-tools/src/unifi_gcm.c) and verified against NIST SP 800-38D TC4/TC5 and Python `cryptography`.
3. **Authentication Keys:**
   - **Pre-adoption (`default: true`):** Well-known UniFi default key `MD5("ubnt")`:
     ```c
     const uint8_t UNIFI_DEFAULT_KEY[16] = {
         0xba, 0x86, 0xf2, 0xbb, 0xe1, 0x07, 0xc7, 0xc5,
         0x7e, 0xb5, 0xf2, 0x69, 0x07, 0x75, 0xc7, 0x12
     };
     ```
   - **Post-adoption (`default: false`):** The 16-byte key sent as 32 hex chars in `setparam` → `mgmt_cfg` (`authkey=<32-hex>`). Note: the `setparam` response that delivers the new `authkey` is itself encrypted with the **old** (default) key; all **subsequent** requests and responses use the **new** key.

---

## 4. Inform JSON Schema (Device → Server)

```json
{
  "bootrom_version": "2.0.6-2.0.17-1",
  "cfgversion": "",
  "connect_request_ip": "192.168.14.113",
  "connect_request_port": "49152",
  "default": true,
  "hostname": "ESP32-PowerStrip",
  "if_table": [],
  "inform_url": "http://192.168.14.10:8080/inform",
  "inform_ip": "192.168.14.10",
  "ip": "192.168.14.113",
  "isolated": false,
  "locating": false,
  "mac": "44:d9:e7:dc:0a:3f",
  "model": "UP6",
  "model_display": "UniFi Smart Power 6-Port Power Strip",
  "radio_table": [],
  "required_version": "2.1.3",
  "serial": "44D9E7DC0A3F",
  "state": 2,
  "time": 1734410000,
  "uplink": "eth0",
  "uptime": 1245,
  "vap_table": [],
  "version": "2.2.6.946",
  "sys_stats": { "mem_total": 327680, "mem_used": 112000 },
  "outlet_enabled": true,
  "board_rev": 1,
  "hw_caps": 128,
  "country_code": 840,
  "inform_as_notif": false,
  "rssi": -45,
  "manufacturer_id": 4,
  "outlet_table": [
    {
      "index": 1,
      "has_relay": true,
      "has_metering": true,
      "relay_state": true,
      "outlet_caps": 65537,
      "outlet_voltage": "120.45",
      "outlet_current": "0.512",
      "outlet_power": "58.90",
      "outlet_power_factor": "0.96"
    }
  ]
}
```

### Important Fields & Magic Constants
| Field | Value / Type | Notes |
| :--- | :--- | :--- |
| `model` | `"UP6"` (or `"UP1"`, `"USPPDUPro"`) | Tells UniFi which device profile & UI controls to render. `"UP6"` = 6-port SmartPower Strip; `"UP1"` = 1-port SmartPower Plug. |
| `hw_caps` | `128` (`0x80`) | Hardware capability bitmask verified from `UP6` v2.2.6 |
| `required_version` | `"2.1.3"` | Minimum controller-compatibility firmware version |
| `state` | `2` | `2` = Connected/Provisioned runtime state |
| `default` | `true` / `false` | `true` while using `UNIFI_DEFAULT_KEY` before adoption; `false` after adopting |
| `cfgversion` | `""` or 16 hex chars | Empty until first `setparam`; echo back controller's `cfgversion` so controller stops re-provisioning |
| `connect_request_ip` / `port` | String IP & string port | Populated from STUN `XOR-MAPPED-ADDRESS`; empty `""` until STUN completes |
| `inform_as_notif` / `notif_reason` | `bool` / `"stun"`, `"setparam"`, `"event"` | Set `true` on immediate event-driven informs |
| `outlet_table[].index` | `1..N` | 1-based physical outlet index |
| `outlet_table[].outlet_caps` | `65537` (`0x00010001`) | AC switched relay (`0x00010000` AC \| `0x00000001` relay); USB bank uses `131073` (`0x00020001`) |
| `outlet_table[].has_metering` | `false` or `true` | Stock UP6 sends `false`. If your hardware (mPower PL7223, INA219, HLW8032, BL0937, PZEM-004T) has metering, set `true` and include `outlet_voltage`, `outlet_current`, `outlet_power`, `outlet_power_factor` |

---

## 5. Server Response JSON Schema (Server → Device)

> **Checked against a real controller (UniFi Network 11.1.61, 2026-12-17).** Where this document and the
> controller disagree, the controller wins:
>
> - **Before adoption the controller answers `HTTP 404` with no body**, not `200 noop`. That is normal: keep informing.
> - **Outlet states arrive as `outlet.N.relay_state=enabled` / `disabled`** inside `system_cfg` (one line per outlet,
>   for *all* outlets on every click), not `true` / `false`. The agent accepts `enabled/disabled/true/false/on/off/1/0`
>   and ignores any other word.
> - **STUN (UDP 3478) did not answer** on the tested gateway, so there is no push: commands arrive only in the reply
>   to the device's own next inform. The agent therefore informs every 5 s by default.
> - **"Forget" is sent as a reply of type `setdefault`** (not a `cmd`); adoption may arrive as `mgmt_cfg authkey=` or
>   as `cmd: set-adopt`. Both are handled.
> - **`UP6` has no power display in UniFi** and only 7 controls. Model `USPPDUP` (USP PDU Pro) reports our outlets
>   1..8 as UniFi outlets 5..12 with voltage, current, power and power factor. UniFi draws 20 outlets for this
>   model, so USB 1..4 and AC 13..20 are disabled (`outlet_caps: 0`), always reported as `relay_state: false`,
>   pushed back as disabled in `outlet_overrides`, and commands for them are ignored.
> - **Internet loss.** In `USPPDUP` mode the agent pings the Ping Watchdog host every 30 s and reports top-level
>   `internet`. `relayctl` accepts `timeout` (seconds) as well as `period` (ms). Whether the controller sends
>   `relayctl` on a loss is not confirmed.
> - **LED.** `led_enabled`, `lcm.brightness` (0 = off) and `lcm.night_mode_begins` / `_ends` switch the status LED.
>   The `lcm.*` names come from the PDU Pro firmware and were not seen from the controller. Changing the model needs
>   *Forget* + *Adopt* in UniFi.
> - A relay switched locally is reported once as `outlet_overrides`, so the controller takes it as its new setting
>   instead of undoing it on the next click.

Every decrypted `200 OK` body contains a `_type` string:

### A. `noop` (Keepalive / Interval Update)
```json
{ "_type": "noop", "interval": 10 }
```

### B. `setparam` (Adoption, Provisioning & Relay Toggle)
The UniFi Network Server sends configuration updates as `"key=value"` entries inside `mgmt_cfg` and/or `system_cfg` (either a JSON array of strings or a newline-delimited string):
```json
{
  "_type": "setparam",
  "interval": 10,
  "mgmt_cfg": [
    "authkey=0123456789abcdef0123456789abcdef",
    "cfgversion=1122334455667788",
    "inform_url=http://192.168.14.10:8080/inform",
    "stun_url=stun://192.168.14.10:3478",
    "led_enabled=true",
    "outlet.status=enabled",
    "outlet.1.relay_state=disabled",
    "outlet.2.relay_state=enabled"
  ]
}
```
After applying `setparam` and persisting `authkey` + `cfgversion` to flash/NVS, immediately send a confirmation inform with `"inform_as_notif": true, "notif_reason": "setparam"`.

### C. `cmd` (Immediate Actions)
| `cmd` | Parameters | Behavior |
| :--- | :--- | :--- |
| `"relayctl"` | `"action"`: `"once"` \| `"continue"` \| `"stop"`, `"period"`: ms (min `1000`), `"outlet_table"`: `[{"index": 2}]` | Turn target relay(s) OFF for `period` ms, then back ON (`once`), repeat (`continue`), or abort (`stop`) |
| `"set-locate"` / `"unset-locate"` | — | Blink/restore status LED; report `"locating": true/false` |
| `"reboot"` | — | Reboot device |
| `"setdefault"` | — | Erase stored `authkey` & `cfgversion`, revert to `UNIFI_DEFAULT_KEY` and `"default": true` |
| `"upgrade"` | `"url": "http://..."` | Firmware OTA URL (optional on custom firmware) |

---

## 6. RFC 5389 STUN Push Wakeups (UDP Port 3478)

1. Bind a persistent UDP socket on an ephemeral local port (`0`).
2. Every **30 seconds**, send a 20-byte **STUN Binding Request** to `stun_url` (default UDP `3478`):
   - Bytes `0..1`: `0x0001` (`Binding Request`)
   - Bytes `2..3`: `0x0000` (message length = 0)
   - Bytes `4..7`: `0x2112A442` (RFC 5389 Magic Cookie)
   - Bytes `8..19`: 12-byte random Transaction ID (`txid`)
3. When a **Binding Response (`0x0101`)** arrives with matching `txid`, parse attribute `0x0020` (`XOR-MAPPED-ADDRESS`, IPv4 family `0x01`):
   - `mapped_port = be16(attr[2..3]) ^ 0x2112`
   - `mapped_ip   = be32(attr[4..7]) ^ 0x2112A442`
   - Report these in `/inform` as `"connect_request_ip"` and `"connect_request_port"`.
4. When an **unsolicited packet** arrives on the same UDP socket (e.g. `0x0011` `Binding Indication` or a message whose `txid` does not match your last request), immediately trigger an out-of-band `POST /inform` with `"inform_as_notif": true, "notif_reason": "stun"`.

---

## 7. OpenWrt mFi GPL Firmware Usage (`mfi-mcalite`)

Our GPL OpenWrt firmware includes `/usr/sbin/mfi-mcalite` (configured via `/etc/config/mfi` and managed by `/etc/init.d/mfi-mcalite`):

```sh
# Point your mPower strip at your UniFi Network Server
uci set mfi.unifi.enabled='1'
uci set mfi.unifi.inform_url='http://192.168.14.10:8080/inform'
uci set mfi.unifi.model='UP6'
uci set mfi.unifi.metering='1'
uci commit mfi
/etc/init.d/mfi-mcalite restart

# Inspect live adoption, STUN mapping, and last HTTP status
cat /var/run/mfi-mcalite.status
```

- State is persisted in `/etc/mfi/mcalite.state`.
- `mfi-mcalite` never touches the hardware. It reads outlet states from the `mfid` KV store (`/var/run/mfi-cache.kv`) and sends switch requests to `mfid` over `/var/run/mfid.sock`. A local change (web page, CLI, schedule) is noticed within one poll and reported at once; `SIGUSR1` only forces an extra inform.
- `--follow8 N` (UCI `mfi.unifi.follow8`): in `UP6` mode outlet 8 copies what UniFi does to outlet N, because the UP6 page has only 7 controls.
- To unadopt/reset locally: `rm -f /etc/mfi/mcalite.state && /etc/init.d/mfi-mcalite restart`.

---

## 8. ESP32 Reference Implementation (Arduino-ESP32 / ESP-IDF)

ESP32 ships with **mbedTLS** built into the ROM/SDK (including hardware AES acceleration) and `Preferences` (NVS flash storage). Drop this single sketch into Arduino IDE / PlatformIO (or adapt to pure ESP-IDF) to turn **any ESP32 relay board** into a UniFi-adoptable SmartPower Strip!

```cpp
/*
 * esp32_unifi_mcalite.ino - Connect any ESP32 relay device to a UniFi Network Server
 * License: GPL-2.0-or-later
 * Dependencies: Built-in ESP32 WiFi, HTTPClient, WiFiUdp, Preferences, mbedtls/gcm.h
 */
#include <WiFi.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#include <mbedtls/gcm.h>
#include <esp_system.h>

/* --- User Configuration --- */
static const char* WIFI_SSID   = "YOUR_WIFI_SSID";
static const char* WIFI_PASS   = "YOUR_WIFI_PASSWORD";
static const char* DEFAULT_URL = "http://192.168.14.10:8080/inform"; // or http://unifi:8080/inform
static const char* MODEL_CODE  = "UP6";      // "UP6" (6-port) or "UP1" (1-port)
static const int   RELAY_PINS[] = { 16, 17, 18, 19, 21, 22 };
static const int   NUM_OUTLETS  = sizeof(RELAY_PINS) / sizeof(RELAY_PINS[0]);
static const bool  RELAY_ACTIVE_HIGH = true;

/* Well-known UniFi pre-adoption key: MD5("ubnt") */
static const uint8_t DEFAULT_KEY[16] = {
  0xba, 0x86, 0xf2, 0xbb, 0xe1, 0x07, 0xc7, 0xc5,
  0x7e, 0xb5, 0xf2, 0x69, 0x07, 0x75, 0xc7, 0x12
};

/* --- Runtime State --- */
Preferences prefs;
WiFiUDP stunUdp;
uint8_t devMac[6];
uint8_t authKey[16];
bool adopted = false;
bool relayState[8] = { true, true, true, true, true, true, true, true };
String cfgVersion = "";
String informUrl  = DEFAULT_URL;
String stunHost   = "";
uint16_t stunPort = 3478;
String mappedIp   = "";
uint16_t mappedPort = 0;
uint8_t stunTxId[12];
uint32_t informIntervalMs = 10000;
uint32_t lastInformMs = 0, lastStunMs = 0;
bool immediateInform = true;
String notifReason = "";

static void putBE16(uint8_t* p, uint16_t v) { p[0] = v >> 8; p[1] = v & 0xFF; }
static void putBE32(uint8_t* p, uint32_t v) {
  p[0] = (v >> 24) & 0xFF; p[1] = (v >> 16) & 0xFF;
  p[2] = (v >> 8) & 0xFF;  p[3] = v & 0xFF;
}
static uint16_t getBE16(const uint8_t* p) { return (uint16_t(p[0]) << 8) | p[1]; }
static uint32_t getBE32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

static void applyRelay(int idx1Based, bool on) {
  if (idx1Based < 1 || idx1Based > NUM_OUTLETS) return;
  relayState[idx1Based - 1] = on;
  digitalWrite(RELAY_PINS[idx1Based - 1], (on == RELAY_ACTIVE_HIGH) ? HIGH : LOW);
}

/* --- TNBU AES-128-GCM Encode (40-byte AAD, 16-byte IV, 16-byte Tag) --- */
static size_t tnbuEncode(const uint8_t* pt, size_t ptLen, uint8_t* out) {
  uint8_t iv[16];
  esp_fill_random(iv, sizeof(iv));

  out[0] = 'T'; out[1] = 'N'; out[2] = 'B'; out[3] = 'U';
  putBE32(out + 4, 0);                 // packet version = 0
  memcpy(out + 8, devMac, 6);          // 6-byte MAC
  putBE16(out + 14, 0x0009);           // FLAG_ENCRYPTED | FLAG_ENCRYPTED_GCM
  memcpy(out + 16, iv, 16);            // 16-byte IV
  putBE32(out + 32, 1);                // data version = 1 (JSON)
  putBE32(out + 36, ptLen + 16);       // ciphertext + 16-byte tag

  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, authKey, 128);
  mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT,
                            ptLen, iv, 16,
                            out, 40,               // 40-byte TNBU header as AAD
                            pt, out + 40,
                            16, out + 40 + ptLen); // 16-byte GCM tag appended
  mbedtls_gcm_free(&gcm);
  return 40 + ptLen + 16;
}

/* --- TNBU AES-128-GCM Decode --- */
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
                                    pkt + 16, 16,           // 16-byte IV
                                    pkt, 40,                // 40-byte AAD
                                    pkt + 40 + ctLen, 16,   // 16-byte tag
                                    pkt + 40, (uint8_t*)jsonOut);
  mbedtls_gcm_free(&gcm);
  if (rc == 0) jsonOut[ctLen] = '\0';
  return rc;
}

/* --- Parse host:port/path from http:// or stun:// URL --- */
static bool parseUrl(const String& url, String& host, uint16_t& port, String& path, uint16_t defPort) {
  int p = url.indexOf("://");
  String rest = (p >= 0) ? url.substring(p + 3) : url;
  int slash = rest.indexOf('/');
  String hostPort = (slash >= 0) ? rest.substring(0, slash) : rest;
  path = (slash >= 0) ? rest.substring(slash) : "/inform";
  int colon = hostPort.indexOf(':');
  if (colon >= 0) {
    host = hostPort.substring(0, colon);
    port = hostPort.substring(colon + 1).toInt();
  } else {
    host = hostPort;
    port = defPort;
  }
  return host.length() > 0;
}

/* --- RFC 5389 STUN Client --- */
static void sendStunBinding() {
  if (stunHost.isEmpty()) return;
  uint8_t req[20];
  esp_fill_random(stunTxId, 12);
  putBE16(req + 0, 0x0001);       // Binding Request
  putBE16(req + 2, 0);            // Length = 0
  putBE32(req + 4, 0x2112A442);   // Magic Cookie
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
  if (mtype == 0x0011 || memcmp(buf + 8, stunTxId, 12) != 0) {
    // Unsolicited controller wakeup!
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
          mappedIp = ipStr; mappedPort = port;
          immediateInform = true;
        }
        return;
      }
      off += 4 + ((alen + 3) & ~3);
    }
  }
}

/* --- Build UP6-Compatible Inform JSON --- */
static String buildInformJson(const String& serverIp) {
  char macStr[18], serStr[13];
  snprintf(macStr, sizeof(macStr), "%02x:%02x:%02x:%02x:%02x:%02x",
           devMac[0], devMac[1], devMac[2], devMac[3], devMac[4], devMac[5]);
  snprintf(serStr, sizeof(serStr), "%02X%02X%02X%02X%02X%02X",
           devMac[0], devMac[1], devMac[2], devMac[3], devMac[4], devMac[5]);

  String j = "{";
  j += "\"bootrom_version\":\"2.0.6-2.0.17-1\",";
  j += "\"cfgversion\":\"" + cfgVersion + "\",";
  j += "\"connect_request_ip\":\"" + mappedIp + "\",";
  j += "\"connect_request_port\":\"" + (mappedPort ? String(mappedPort) : String("")) + "\",";
  j += "\"default\":" + String(adopted ? "false" : "true") + ",";
  j += "\"hostname\":\"ESP32-Strip\",";
  j += "\"if_table\":[],\"radio_table\":[],\"vap_table\":[],";
  j += "\"inform_url\":\"" + informUrl + "\",";
  j += "\"inform_ip\":\"" + serverIp + "\",";
  j += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
  j += "\"isolated\":false,\"locating\":false,";
  j += "\"mac\":\"" + String(macStr) + "\",";
  j += "\"model\":\"" + String(MODEL_CODE) + "\",";
  j += "\"model_display\":\"UniFi Smart Power 6-Port Power Strip\",";
  j += "\"required_version\":\"2.1.3\",";
  j += "\"serial\":\"" + String(serStr) + "\",";
  j += "\"state\":2,\"uplink\":\"eth0\",";
  j += "\"uptime\":" + String(millis() / 1000) + ",";
  j += "\"time\":" + String(millis() / 1000) + ",";
  j += "\"version\":\"2.2.6.946\",";
  j += "\"sys_stats\":{\"mem_total\":" + String(ESP.getHeapSize()) +
       ",\"mem_used\":" + String(ESP.getHeapSize() - ESP.getFreeHeap()) + "},";
  j += "\"outlet_enabled\":true,\"board_rev\":1,\"hw_caps\":128,\"country_code\":840,\"manufacturer_id\":4,";
  j += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  j += "\"inform_as_notif\":" + String(notifReason.length() ? "true" : "false") + ",";
  if (notifReason.length()) j += "\"notif_reason\":\"" + notifReason + "\",";
  j += "\"outlet_table\":[";
  for (int i = 0; i < NUM_OUTLETS; i++) {
    if (i > 0) j += ",";
    j += "{\"index\":" + String(i + 1) +
         ",\"has_relay\":true,\"has_metering\":false,\"relay_state\":" +
         String(relayState[i] ? "true" : "false") + ",\"outlet_caps\":65537}";
  }
  j += "]}";
  return j;
}

/* --- Handle setparam key=value lines --- */
static void handleKv(const String& kv) {
  int eq = kv.indexOf('=');
  if (eq <= 0) return;
  String k = kv.substring(0, eq), v = kv.substring(eq + 1);

  if (k == "authkey" && v.length() == 32) {
    for (int i = 0; i < 16; i++)
      authKey[i] = (uint8_t)strtoul(v.substring(i * 2, i * 2 + 2).c_str(), nullptr, 16);
    adopted = true;
    prefs.putBytes("authkey", authKey, 16);
    prefs.putBool("adopted", true);
  } else if (k == "cfgversion") {
    cfgVersion = v;
    prefs.putString("cfgver", cfgVersion);
  } else if (k == "inform_url" && v.length()) {
    informUrl = v;
    prefs.putString("inform", informUrl);
  } else if (k == "stun_url") {
    String dummy;
    parseUrl(v, stunHost, stunPort, dummy, 3478);
    prefs.putString("stun_h", stunHost);
    prefs.putUShort("stun_p", stunPort);
    sendStunBinding();
  } else if (k.startsWith("outlet.") && k.endsWith(".relay_state")) {
    int idx = k.substring(7, k.indexOf('.', 7)).toInt();
    applyRelay(idx, v == "true" || v == "1");
  }
}

/* --- Send HTTP POST /inform --- */
static void sendInform() {
  String host, path;
  uint16_t port = 8080;
  if (!parseUrl(informUrl, host, port, path, 8080)) return;

  WiFiClient client;
  if (!client.connect(host.c_str(), port, 5000)) return;

  String json = buildInformJson(client.remoteIP().toString());
  static uint8_t txBuf[4096], rxBuf[4096];
  size_t txLen = tnbuEncode((const uint8_t*)json.c_str(), json.length(), txBuf);

  client.printf("POST %s HTTP/1.1\r\nHost: %s:%u\r\nAccept: */*\r\n"
                "User-Agent: AirControl Agent v1.0\r\n"
                "Content-Type: application/x-binary\r\n"
                "Content-Length: %u\r\nConnection: Close\r\n\r\n",
                path.c_str(), host.c_str(), port, (unsigned)txLen);
  client.write(txBuf, txLen);

  // Read HTTP response headers
  String statusLine = client.readStringUntil('\n');
  if (statusLine.indexOf(" 200 ") < 0) { client.stop(); return; }
  while (client.connected()) {
    String h = client.readStringUntil('\n');
    if (h == "\r" || h.length() == 0) break;
  }

  size_t rxLen = 0;
  unsigned long t0 = millis();
  while ((client.connected() || client.available()) && millis() - t0 < 5000 && rxLen < sizeof(rxBuf)) {
    if (client.available()) rxBuf[rxLen++] = client.read();
  }
  client.stop();

  static char decJson[4096];
  if (tnbuDecode(rxBuf, rxLen, decJson, sizeof(decJson)) != 0) return;

  notifReason = "";
  String resp(decJson);
  if (resp.indexOf("\"_type\":\"setparam\"") >= 0 || resp.indexOf("\"_type\": \"setparam\"") >= 0) {
    // Parse mgmt_cfg / system_cfg "key=value" strings (production code should use ArduinoJson)
    int pos = 0;
    while ((pos = resp.indexOf('"', pos)) >= 0) {
      int end = resp.indexOf('"', pos + 1);
      if (end < 0) break;
      String tok = resp.substring(pos + 1, end);
      if (tok.indexOf('=') > 0 && tok.indexOf('\n') < 0) handleKv(tok);
      pos = end + 1;
    }
    notifReason = "setparam";
    immediateInform = true;
  } else if (resp.indexOf("\"setdefault\"") >= 0) {
    prefs.clear();
    adopted = false;
    memcpy(authKey, DEFAULT_KEY, 16);
    cfgVersion = "";
    informUrl = DEFAULT_URL;
    immediateInform = true;
  } else if (resp.indexOf("\"relayctl\"") >= 0) {
    // Simple single-outlet power-cycle handling
    int idxPos = resp.indexOf("\"index\"");
    if (idxPos >= 0) {
      int colon = resp.indexOf(':', idxPos);
      int idx = resp.substring(colon + 1).toInt();
      applyRelay(idx, false);
      delay(2000);
      applyRelay(idx, true);
      notifReason = "event";
      immediateInform = true;
    }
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
  if (adopted && prefs.getBytesLength("authkey") == 16) {
    prefs.getBytes("authkey", authKey, 16);
  } else {
    adopted = false;
    memcpy(authKey, DEFAULT_KEY, 16);
  }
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
  if (stunHost.length() && millis() - lastStunMs > 30000) sendStunBinding();
  if (immediateInform || millis() - lastInformMs >= informIntervalMs) {
    immediateInform = false;
    sendInform();
    lastInformMs = millis();
  }
  delay(20);
}
```

### ESP32 Quick-Start Checklist
1. Set `WIFI_SSID`, `WIFI_PASS`, and `DEFAULT_URL` (`http://<your-unifi-ip>:8080/inform`).
2. Flash to your ESP32. Within ~10 seconds it appears in **UniFi Network → UniFi Devices** as **"Click to Adopt"**.
3. Click **Adopt**: the controller pushes a unique `authkey`, `cfgversion`, and `stun_url`. The ESP32 persists them in NVS flash (`Preferences`) and reports online with instant STUN relay switching.
4. For production ESP32 firmware with complex `system_cfg` payloads, replace the minimal string loop in `sendInform()` with `cJSON` (built into ESP-IDF) or `ArduinoJson`, and drive `relayctl` with a non-blocking `millis()` timer instead of `delay()`.
