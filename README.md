# Ubiquiti mFi OpenWrt GPL Firmware & UniFi SmartPower Bridge

A 100% open-source (**GPL-2.0-or-later**) OpenWrt (`v25.12.6`, Linux 6.12, `ath79/tiny`) firmware and UniFi Network Server bridge for Ubiquiti's discontinued mFi AR933x smart sockets, power strips, dimmers, and sensor hubs (`MF.ar933x.v2.1.11`).

Every proprietary kernel module and userspace binary from stock `firmware.bin` is replaced with mainline Linux / OpenWrt drivers and clean-room GPL-2.0-or-later kernel modules, safety/telemetry daemons, a standalone Web UI, REST API, and a native **UniFi `mcalite` agent** that adopts mFi sockets and power strips directly into a modern **UniFi Network Server** (`UP1` / `UP6` / `USPPDUP`).

---

## Documentation Index

- **[`docs/FLASHING.md`](docs/FLASHING.md)**: **Start here to flash your mFi power strip or socket!** Step-by-step instructions for 1-command TFTP recovery flashing ([`flash-mfi.py`](flash-mfi.py) on Linux / macOS / Windows), Wi-Fi-only stock-to-OpenWrt flashing (`mPower Mini` / `mPower 3-Port` / In-Wall), first-boot Wi-Fi/LAN discovery, UniFi adoption, and 1-click Web UI upgrades.
- **[`docs/unifi-mcalite-protocol.md`](docs/unifi-mcalite-protocol.md)** (and HTML edition **[`docs/unifi-mcalite-protocol.html`](docs/unifi-mcalite-protocol.html)**): Complete wire-level specification of how the UniFi SmartPower protocol works across single sockets (`UP1`), 6-port strips (`UP6`), and 20-port metered PDUs (`USPPDUP`) — including `TNBU` AES-128-GCM framing, adoption, `setparam` provisioning (`"Getting Ready"`), `relayctl` power cycling, STUN push wakeups, and a UniFi Network 11–compatible ESP32 implementation.
- **[`audit-2026-12-17/`](audit-2026-12-17/README.md)**: Hardware verification logs, KV store isolation architecture ([`03-KV-ARCHITECTURE.md`](audit-2026-12-17/03-KV-ARCHITECTURE.md)), host ASan/UBSan tests, and controller black-box test suite.
- **[`docs/AI-HANDOVER.md`](docs/AI-HANDOVER.md)** & **[`AGENTS.md`](AGENTS.md)**: Engineering handover for AI agents & contributors — mandatory pre-hardware verification gate ([`pre-deploy-check.sh`](pre-deploy-check.sh)), hard-earned hardware lessons learned, and the 4-level brick/lockout recovery playbook.

---

## Proprietary-to-GPL Replacement Map

| Stock `firmware.bin` Component | Stock License | Clean-Room OpenWrt GPL Replacement |
| :--- | :--- | :--- |
| Linux 2.6.32.29 (vendor fork) | GPL-2.0 (EOL) | OpenWrt `v25.12.6`, Linux 6.12 (`ath79/tiny`) |
| `umac.ko`, `ath_dev.ko`, `ath_hal.ko`, `ath_rate_atheros.ko`, `asf.ko` | Proprietary | Mainline `ath9k` (`kmod-ath9k`) |
| `athrs_gmac.ko` | Dual BSD/GPL | Mainline `ag71xx` |
| `ubnthal.ko` | Proprietary | Device Tree `nvmem-layout` (`art` @ `0x7f0000`, cal @ `+0x1000`) |
| `powerdev.ko` | Proprietary | `kmod-mfi-power` ([`mfi-power.c`](openwrt-overlay/package/mfi/kmod-mfi-power/src/mfi-power.c) — PL7223 SPI & PIC18F25K22 I²C) |
| `analogdev.ko` | Proprietary | `kmod-mfi-analog` ([`mfi-analog.c`](openwrt-overlay/package/mfi/kmod-mfi-analog/src/mfi-analog.c) — MCP3424 18-bit ADC) |
| `gpiodev.ko` | Proprietary | Mainline `gpio-leds` / `gpio-keys` + `kmod-mfi-gpio` ([`mfi-gpio.c`](openwrt-overlay/package/mfi/kmod-mfi-gpio/src/mfi-gpio.c)) |
| `mcad`, `mca-ctrl`, `mca-cli`, `ubntbox`, `cgi`, `/usr/www/*` | Proprietary | `mfi-tools` (`mfid`, `mfi-ctl`, `mfi-mcalite`, `mfi-netmgr`, REST CGI API, local Web UI) |

---

## Supported Hardware Profiles (All 10 `MF.ar933x` Models)

| OpenWrt Device Profile | Ubiquiti Model(s) | Board SysID | Hardware & Metering Details |
| :--- | :--- | :--- | :--- |
| `ubnt_mpower-mini` | mPower Mini (US / EU) | `0xe641`, `0xe651` | 1× PL7223 SPI socket (`CS=GPIO19`), LEDs 26/27, Reset 12 |
| `ubnt_mpower` | mPower 3-Port (US / EU) | `0xe643`, `0xe653` | 3× PL7223 via 74HC138 mux (`A0=11, A1=21, A2=18, ~E=19`, map `{3,2,1}`) |
| `ubnt_mpower-pro-eu` | mPower Pro EU 6-Port | `0xe656` | 6× PL7223 via 74HC138 mux (map `{5,3,1,6,4,2}`), 100M Ethernet + Wi-Fi |
| `ubnt_mpower-pro` | mPower Pro US 8-Port | `0xe648` | 8× PL7223 via 74HC138 mux (map `{7,5,3,1,8,6,4,2}`), 100M Ethernet + Wi-Fi |
| `ubnt_mfi-iwo2u` | mFi In-Wall Outlet | `0xe662` | 2× PL7223 latching relays (`CS1=GPIO18`, `CS2=GPIO19`) |
| `ubnt_mfi-iwd1u` | mFi In-Wall Dimmer | `0xe671` | PIC18F25K22 dimmer & meter MCU on `i2c-gpio` (`SDA=18, SCL=19, addr=0x13`) |
| `ubnt_mport` | mPort (M2M) | `0xe622` | MCP3424 ADC (`SDA=22, SCL=23, addr=0x68`), 24-bit 74HC595 SR, 5 digital inputs/counters |
| `ubnt_mport-serial` | mPort Serial (M2S) | `0xe632` | RS232/RS485 GPIO transceiver (`14,15,16,18,19,20,26`), LEDs 0/1, Reset 13 |

---

## System Architecture

To prevent SPI bus contention on the AR9331 and guarantee over-current safety even under heavy HTTP/controller traffic, **only `mfid` touches `/proc/power/*`**:

```text
  Local Web UI / REST API (/cgi-bin/mfi-api) ──┐
  CLI (/usr/bin/mfi-ctl) ──────────────────────┼──▶ UNIX Socket (/var/run/mfid.sock)
  Cron Schedules (/etc/crontabs/root) ─────────┤         │  validates locks/trips, switches relay,
  UniFi Agent (/usr/sbin/mfi-mcalite) ─────────┘         ▼  refreshes KV cache before replying
        │                                       ┌──────────────────────────┐
        │ zero-SPI atomic tmpfs reads           │     /usr/sbin/mfid       │
        ▼                                       │  2 s hardware poll loop  │
  ┌──────────────────────────────────┐          │  • per-port & total OCP  │
  │ /var/run/mfi-cache.json  (Web)   │◀─────────│  • lock/trip persistence │
  │ /var/run/mfi-cache.kv    (UniFi) │  atomic  │  • async ping watchdog   │
  │ /var/run/mfi-sys.kv      (Sys)   │  rename  │  • hourly Wh flash flush │
  └──────────────────────────────────┘          └────────────┬─────────────┘
                                                             │ SPI / I2C / GPIO
                                                             ▼
                                                kmod-mfi-power (/proc/power/*)
```

- **Over-current protection (OCP):** `mfid` checks raw per-outlet current and whole-strip total current on every poll (default 16 A max). A tripped outlet is immediately switched OFF, locked in kernel + persisted in `/etc/mfi/outlet_lock.dat` across reboots, and cannot be re-energized by cron, watchdog, REST API, or UniFi until explicitly unlocked.
- **Zero-touch network provisioning (`mfi-netmgr`):** If no Wi-Fi client is configured **and** no wired LAN DHCP lease is present, the device brings up an isolated setup AP (`mFi-Setup-XXXX` with captive portal). Once wired DHCP or saved Wi-Fi connects, the setup AP turns off automatically and mDNS announces `http://mfi-<last6mac>.local/`.

---

## UniFi Network Server Integration (`mfi-mcalite`)

mFi devices can be adopted directly into a **UniFi Network Server** (tested against **UniFi Network 11.1.61**) without legacy mFi Controller software. Because Ubiquiti removed legacy mFi device IDs from UniFi Network, `mfi-mcalite` bridges mFi hardware onto native **UniFi SmartPower** models:

| UniFi Model Option | Emulated UniFi Device | Best For | Outlet Mapping & Metering Behavior |
| :--- | :--- | :--- | :--- |
| **`USPPDUP`** *(recommended for metered strips)* | **USP PDU Pro** (`USP-PDU-Pro`) | mPower 3 / 6 / 8-Port, Mini, In-Wall | UniFi renders 20 ports (`1–4` USB, `5–20` AC). Physical mFi outlets `1..N` map to **UniFi outlets `5..(4+N)`** (e.g. `1..8` → `5..12`) with **live Voltage, Current, Active Power (W), Power Factor, and Total Watts**. Unpopulated ports (`1–4` and `(5+N)..20`) are disabled (`outlet_caps: 0`) and always report `relay_state: false`. |
| **`UP6`** | **UniFi SmartPower Strip** (`USP-Strip`) | 6-Port Strip (or 8-Port via `follow8`) | Physical outlets `1..6` map `1:1` (UniFi UI draws 6 AC outlets + 1 USB toggle; stock UP6 UI does not display per-outlet wattage). `--follow8 N` mirrors UniFi outlet `N` (`1..7`) onto physical outlet `8`. |
| **`UP1`** | **UniFi SmartPower Plug** (`USP-Plug`) | mPower Mini (1-Port) | Single on/off + power-cycle socket (`index: 1`). |

### How UniFi Socket Switching & `"Getting Ready"` Work
1. **Adoption:** Point `mfi.unifi.inform_url` to `http://<unifi-controller-ip>:8080/inform`. Before adoption, UniFi Network 11 replies `HTTP 404` while listing the device as **Ready to Adopt**. Clicking **Adopt** delivers a per-device 128-bit AES-GCM `authkey` (via `setparam` or `cmd: set-adopt`), stored in `/etc/mfi/mcalite.state`.
2. **Toggling a Socket (`setparam`):** In UniFi Network, toggling an outlet updates the device's `system_cfg` (`outlet.<N>.relay_state=enabled|disabled` for **all** outlets) and generates a new 16-hex `cfgversion`. While waiting for the device to fetch `setparam` and echo back the new `cfgversion`, UniFi Server shows the device status as **`"Getting Ready"`** (provisioning):
   - If UDP port `3478` (STUN) is reachable on the UniFi host, UniFi sends an instant UDP wakeup and `"Getting Ready"` clears in `< 1 s`.
   - If UDP `3478` is blocked/unanswered on the gateway, `mfi-mcalite` falls back to its `5 s` poll loop, so `"Getting Ready"` appears for ~2–6 seconds before returning to **Online**.
3. **Power-Cycling a Socket (`relayctl`):** Clicking **Power Cycle / Restart Outlet** in UniFi sends `{"_type":"cmd","cmd":"relayctl","outlet_table":[{"index":N}],"timeout":5}` (no `cfgversion` change), cutting power to that physical outlet for the requested duration and restoring it automatically.
4. **OTA Protection:** Any `"upgrade"` firmware push from UniFi is **blocked** by `mfi-mcalite` so UniFi cannot overwrite the AR9331 with stock MT7628/ESP firmware.

Configure via the **UniFi** tab in the local Web UI (`http://<device-ip>/`) or UCI:
```sh
uci set mfi.unifi.enabled='1'
uci set mfi.unifi.inform_url='http://192.168.14.1:8080/inform'
uci set mfi.unifi.model='USPPDUP'   # or 'UP6' / 'UP1'
uci set mfi.unifi.metering='1'
uci set mfi.unifi.interval='5'
uci commit mfi
/etc/init.d/mfi-mcalite restart

# Check live adoption & controller status
cat /var/run/mfi-mcalite.status
```
*(Note: If changing `mfi.unifi.model` after adoption, remove/forget the device in UniFi first, then re-adopt.)*

---

## Local Web UI, REST API & CLI (No Controller Required)

### Web Dashboard
Browse to `http://<device-ip>/` or `http://mfi-<last6mac>.local/`:
- **Outlets:** Live `V`, `A`, `W`, `PF`, monthly `kWh` & cost estimate, instant ON/OFF, 2 s Power Cycle, Outlet Lock / Over-Current Trip unlock, custom labels, and boot power-on defaults (`on`, `off`, `last`, `unset`).
- **Controls:** Cron schedules (per-outlet, time-of-day & days-of-week) and autonomous Ping Watchdog (auto-cycles a chosen modem/router outlet after consecutive ping failures with boot grace & cooldown).
- **UniFi / Network / System:** UniFi adoption setup, wired Static/DHCP & Wi-Fi client scanner, admin password + optional HTTP auth, config backup/restore, and verified sysupgrade flashing.

### REST API (`/cgi-bin/mfi-api`, aliased at `/mfi/sensors.cgi`)
- `GET /cgi-bin/mfi-api` — zero-SPI cached JSON telemetry (`"stale": true` if `mfid` stopped).
- Every `POST` requires `X-HTTP-Method-Override: POST` (CSRF protection) and returns standard HTTP status codes (`200` OK, `400` bad input, `403` CSRF/origin, `404` unsupported on board, `409` locked/tripped/off, `503` `mfid` offline):
  ```bash
  # Switch, power-cycle, or lock/unlock an outlet
  curl -H 'X-HTTP-Method-Override: POST' -X POST 'http://<device-ip>/cgi-bin/mfi-api?outlet=1&state=on'
  curl -H 'X-HTTP-Method-Override: POST' -X POST 'http://<device-ip>/cgi-bin/mfi-api?outlet=1&cycle=1'
  curl -H 'X-HTTP-Method-Override: POST' -X POST 'http://<device-ip>/cgi-bin/mfi-api?outlet=1&lock=off'

  # Rename or set power-on boot behavior (on | off | last | unset)
  curl -H 'X-HTTP-Method-Override: POST' -X POST 'http://<device-ip>/cgi-bin/mfi-api?outlet=1&name=Router&power_on=on'

  # In-Wall Dimmer / mPort outputs / mPort Serial
  curl -H 'X-HTTP-Method-Override: POST' -X POST 'http://<device-ip>/cgi-bin/mfi-api?outlet=1&dimmer=75&mode=dimmer'
  curl -H 'X-HTTP-Method-Override: POST' -X POST 'http://<device-ip>/cgi-bin/mfi-api?mport_output=output11&volts=12'
  curl -H 'X-HTTP-Method-Override: POST' -X POST 'http://<device-ip>/cgi-bin/mfi-api?serial=RS485&termination=true'
  ```

### CLI (`mfi-ctl`)
```sh
mfi-ctl status --json
mfi-ctl set-outlet 1 on
mfi-ctl set-outlet all off
mfi-ctl cycle 1
mfi-ctl set-lock 1 on
mfi-ctl clear-energy 1
mfi-ctl set-dimmer 1 50 dimmer
mfi-ctl set-output output11 12
mfi-ctl set-serial RS485 true
```

---

## Repository Layout & Building Firmware

```text
.
├── AGENTS.md                    # Mandatory safety rules & pre-deploy checklist for AI coding agents
├── build.sh                     # Clones OpenWrt v25.12.6 (if needed), applies overlay/patches & builds all 8 profiles
├── flash-mfi.py                 # Zero-dependency cross-platform TFTP recovery flasher & factory image verifier
├── pre-deploy-check.sh          # Mandatory pre-deploy verification gate (-Werror + ASan/UBSan, host tests, image CRCs)
├── verify-firmware.py           # Verifies UBNT/OPEN headers, flash offsets & squashfs contents of built images
├── openwrt-overlay/             # All clean-room GPL mFi packages & AR9331 Device Trees
│   ├── package/mfi/
│   │   ├── kmod-mfi-power/      # PL7223 SPI & PIC18F25K22 I2C power/relay/dimmer kernel driver
│   │   ├── kmod-mfi-analog/     # MCP3424 18-bit ADC kernel driver (mPort)
│   │   ├── kmod-mfi-gpio/       # 74HC595 shift-register & RS232/RS485 transceiver driver
│   │   └── mfi-tools/           # mfid, mfi-ctl, mfi-mcalite, mfi-netmgr, mfi-api.cgi, Web UI
│   └── target/linux/ath79/      # Device Trees (.dts/.dtsi) & bootloader watchdog patch
├── openwrt-patches/             # Upstream OpenWrt v25.12.6 patches (4 KB jffs2 padding, board network, mtd)
├── release/                     # Prebuilt verified factory & sysupgrade .bin images for all 8 models + SHA256SUMS
├── docs/                        # Flashing guide (FLASHING.md), AI handover (AI-HANDOVER.md) & UniFi protocol spec
└── audit-2026-12-17/            # Host & hardware test suites, deploy script, and audit documentation
```

### Build All Images
```bash
./build.sh
```
On first run, `build.sh` clones OpenWrt `v25.12.6`, copies `openwrt-overlay/`, applies `openwrt-patches/openwrt-v25.12.6-mfi.patch`, compiles all images into `openwrt/bin/targets/ath79/tiny/`, and verifies them with `verify-firmware.py`.

---

## Flashing onto Ubiquiti mFi Hardware

See **[`docs/FLASHING.md`](docs/FLASHING.md)** for the full step-by-step guide (including Windows / macOS / Linux IP setup, Wi-Fi-only `mPower Mini` / `mPower 3-Port` / In-Wall flashing from stock firmware, first-boot `mFi-Setup-XXXX` Wi-Fi provisioning, and 1-click Web UI upgrades).

All `*-squashfs-factory.bin` images are packed with `mkfwimage -B XM -v MF.ar933x.v2.1.11-...` matching the stock Ubiquiti 8 MB NOR flash layout (`u-boot`, `u-boot-env`, and `art` Wi-Fi radio calibration partitions are untouched):

### Quick Start: `mPower Pro` (8-Port US / 6-Port EU), `mPort`, `mPort Serial` via TFTP Recovery
1. Plug an Ethernet cable into the power strip and set your PC's wired adapter to **`192.168.1.2/24`** (temporarily turn off Wi-Fi if your Wi-Fi router also uses `192.168.1.x`).
2. Start the zero-dependency Python 3 flasher (`--list-models` lists all 8 profiles):
   ```bash
   # Uses the prebuilt image in release/ automatically (no build needed after git clone!):
   python3 flash-mfi.py --model mpower-pro --send
   # Or pass any *-squashfs-factory.bin path directly:
   python3 flash-mfi.py release/openwrt-25.12.6-ath79-tiny-ubnt_mpower-pro-squashfs-factory.bin --send
   ```
3. Unplug AC power from the strip, **hold Reset** with a paperclip while plugging power back in, and keep holding **~12–15 s** until the LED alternates **Blue / Amber**, then release. *(Recovery mode answers ARP and TFTP `:69`, **not** ICMP `ping` — `flash-mfi.py` detects it automatically and uploads in ~3–5 s.)*
4. **Wait ~90 seconds** without unplugging power for flash write and automatic reboot, then open `http://mfi-<last6mac>.local/` (wired LAN) or join the `mFi-Setup-XXXX` Wi-Fi AP (`http://10.10.10.10/`).
5. **Wi-Fi-only models (`mPower Mini`, `mPower 3-Port`, In-Wall):** Flash `*-squashfs-factory.bin` directly over Wi-Fi from stock Ubiquiti firmware using `/sbin/fwupdate.real -m` over SSH or the stock Web UI — see **[`docs/FLASHING.md` (Step 2B)](docs/FLASHING.md#step-2b-flash-over-wi-fi--lan-from-stock-ubiquiti-firmware-wi-fi-only-models)**.
6. **Future upgrades:** Upload **`*-squashfs-sysupgrade.bin`** in the Web UI (**System → Firmware**) with **Keep Settings** checked.

---

## License

All drivers, Device Trees, daemons, scripts, documentation, and web assets in this repository are licensed under the **GNU General Public License v2.0 or later (`GPL-2.0-or-later`)**.
