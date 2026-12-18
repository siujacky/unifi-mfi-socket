# 2. Fixes

All changes are in `openwrt/package/mfi/`. The files as found are kept in
`backup/repo-package-mfi-original/` (compare with `diff -ru`). Problem numbers refer to `01-PROBLEMS.md`.

## Changed files

| File | What changed | Problems |
|---|---|---|
| `mfi-tools/src/mfi_common.h` | Paths of the KV store and the socket; shared limits; stale rule. | B5, B6 |
| `mfi-tools/src/mfid.c` | Sole owner of the hardware. Publishes the KV store every poll (write to a temporary file, then rename). Listens on `/var/run/mfid.sock` and carries out every change itself. A locked or tripped outlet is refused. Watchdog and user power cycles skip tripped outlets. | A1, A2, B5, B6 |
| `mfi-tools/src/mfi-ctl.c` | Reads only the KV store. Writes go through the socket and return `ok` or `err <code> <text>`; `--cgi` turns that into an HTTP status. Direct hardware access only with `--direct` when the daemon is not running. | B3, B4, B5 |
| `mfi-tools/files/mfi-api.cgi` | Real HTTP status codes; anti-CSRF header and origin check; validation of every parameter; one lock around all UCI writes; NTP list kept; empty bodies refused; `/mfi/sensors.cgi` alias; UniFi model list and `unifi_follow8`; a model change clears the old adoption. | B1-B4, B7-B13, D4, D5 |
| `mfi-tools/files/index.html` | Outlets drawn once the model is known; a switch keeps the user's choice until the API confirms or refuses; error toasts; "Stale Ns" pill; "Outlet 8 in UniFi" choice; model "USP PDU Pro". | C1-C3, D4, D5 |
| `mfi-tools/src/mfi-mcalite.c` | Reads the KV store, writes through the socket (never the hardware). Accepts `enabled/disabled/true/false/on/off/1/0`. Reports the address really used to reach the controller. `--follow8 N`. Handles `set-adopt`, and `setdefault`/`reboot`/`upgrade` as reply types. Reports a local change once as `outlet_overrides`. Informs right after acting on a command. Keys hidden in the log. | D1-D6, D9 |
| `mfi-tools/src/unifi_proto.c`, `.h` | Metering capability bit; PDU Pro payload (outlets 5..12, short capability value, string readings, `port_table`, `ethernet_table`, totals, state 1/4); index mapping in both directions; new reply types. | D4-D6 |
| `mfi-tools/files/mfi-mcalite.init`, `mfi.config` | `follow8` option; inform interval 5 s. | D4, D7 |
| `mfi-tools/files/mfi-netmgr.sh` | (file by the other tool) Force-file override removed; a saved but disabled Wi-Fi counts as configured. Rule: open set-up network only with no saved Wi-Fi **and** no DHCP address on the LAN. | E1 |
| `mfi-tools/files/99-mfi-defaults` | uhttpd alias for `/mfi/sensors.cgi` put back after it had been dropped. | B1 |
| `kmod-mfi-power/src/mfi-power.c` | Full meter signature per outlet; precision of energy values. Built without warnings. | B9, B10 |
| `README.md`, `docs/unifi-mcalite-protocol.md`, `.html` | Required header, status codes, KV note, recovery-mode hint; protocol corrected against the real controller. | F1, F2, F5 |

## Second round (after the first report)

| File | What changed | Problems |
|---|---|---|
| `mfi-tools/src/mfid.c` | Locks and trips are saved to `/etc/mfi/outlet_lock.dat` when they change (never on a timer) and applied at boot before any boot default; a locked outlet is skipped by boot defaults. New option `--lock-file`. | A6 |
| `mfi-tools/files/mfi-api.cgi` | Network status cached for 4 s; cache dropped on every POST. | B14 |
| `mfi-tools/files/index.html` | In-page dialog instead of `confirm()`/`prompt()` (Enter, Escape, click outside; polling continues); correct message for a blank name; refused values are put back; reload once when the server has a newer page. | C5-C8 |
| `verify-firmware.py` | Default path relative to the script. | F3 |

These were installed on the strip by copying the programs (no flash). `firmware/` holds an image that
contains them; the image flashed at 15:14 is kept in `firmware/as-flashed-15h14/`.

## Third round: internet loss and UniFi actions

| File | What changed | Problems |
|---|---|---|
| `mfi-tools/src/mfi-mcalite.c` | Pings a host every 30 s without blocking (child process), reports `internet` in PDU mode after 2 failures; brightness and night mode drive the status LED and are saved; restart is logged in test mode; passwords masked in verbose output. | D11-D13 |
| `mfi-tools/src/unifi_proto.c` | `internet` field; `relayctl` accepts `timeout` in seconds; `locate` / `unlocate`; 20 outlets in PDU mode. | D10-D12 |
| `mfi-tools/files/mfi-mcalite.init`, `mfi-api.cgi`, `index.html` | The Ping Watchdog host is also the agent's internet test host; saving a new host restarts the agent. | D11 |

Two ways to restart an outlet when the internet is lost:

1. **Ping Watchdog** in the web page (Controls tab). Works alone, one outlet, off 5 s. Tested on the strip.
2. **UniFi**: the strip reports `internet: false`; the controller is expected to answer with `relayctl` for the
   outlets marked for it. The strip's half is tested; the controller's half is not.

## Fourth round (2026-12-18)

| File | What changed | Problems |
|---|---|---|
| `target/linux/ath79/image/common-ubnt.mk` | jffs2 marker on the 4 kB boundary for all mFi images, so "keep settings" works. | F7 |
| `mfi-tools/files/index.html` | Forms keep what the user types; password hint; drop-down colours. | C9, C10 |
| `mfi-tools/files/mfi-api.cgi` | `has_key` in the network status. | C9 |
| `mfi-tools/files/95-mfi-netmgr.hotplug` | Remembers the LAN address and asks the DHCP server for it again. | E4 |
| `mfi-tools/files/99-mfi-defaults`, `mfi-umdns.json`, `Makefile` | Unique name `mfi-<last 6 of MAC>` (only if still "OpenWrt"), mDNS on LAN and Wi-Fi with an `_http._tcp` service. | E4 |

SNMP was considered for discovery and left out: mDNS is what printers use for name lookup, needs about 30 kB,
and works from any PC or phone without a tool.

## Behaviour after the fixes

- `GET` status: answered from RAM in about 40 ms, no hardware access.
- `POST`: `200` done, `400` bad value, `403` header missing or foreign origin, `404` function not on this
  board, `409` refused (locked, tripped, outlet off), `503` daemon not running.
- Switch an outlet: median 51 ms (142 ms before), and the next `GET` already shows the new state.
- UniFi: a click acts on the right outlet; a local change shows in UniFi within about 2 s of the next poll.

## New: metered model for UniFi (`USPPDUP`)

`UP6` cannot show power in UniFi. The agent can now present itself as a **USP PDU Pro**:

| | UP6 | USPPDUP |
|---|---|---|
| Our outlets 1..8 appear as | 1..8 (page shows 7) | 5..12 |
| Outlets the strip does not have | - | USB 1..4 and AC 13..20 are reported switched off ("Not fitted N"); switching them does nothing |
| Outlet 8 | copies outlet N (`follow8`) | own control |
| Per-outlet readings | not shown by UniFi | voltage, current, power, power factor |
| Payload shape | access-point style | switch style (`port_table`, `ethernet_table`) |

Set it in the web page (UniFi tab -> Model), then **Forget** the device in UniFi and **Adopt** it again.
It passes against the test controller, and the real controller (Network 11.1.61) **adopted** it at about 16:21:
the agent reports `adopted: true`, a config version and HTTP 200. Right after adoption the controller switched
our outlets 1 and 3 on (its stored outlet settings). The owner then saw the PDU page in UniFi (20 outlets) and
asked for the missing ones to be reported as off, which was added. Whether that page shows the power values
was not reported back to this audit.
The strip is not a real PDU: UniFi may offer functions (USB outlets 1-4, firmware updates) that do nothing.
Firmware upgrade requests from the controller are blocked by the agent.

## Not changed on purpose

- Root password, SSH and web login (A5): the owner's choice.
- `release/` images (F6): left as they are.
- No git commit was made (the folder is not a git repository).
