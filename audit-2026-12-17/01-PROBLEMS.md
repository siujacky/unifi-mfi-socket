# 1. Problems found

Independent review of the mFi OpenWrt project (`openwrt/package/mfi/`) and of the device
(mPower Pro US 8-port, AR9331, 26 MB RAM). Date: 2026-12-17.

Severity: **Critical** = safety or loss of the device; **High** = wrong behaviour a user will hit;
**Medium** = wrong in some cases; **Low** = cosmetic or documentation.
Status: **Fixed** (verified as described in `04-TEST-RESULTS.md`), **Open**, **Limit** (by design, documented).

"Before" evidence is `evidence/01-api-before.txt` (8 of 30 checks passed on the system as found).

## A. Safety

| # | Sev. | Problem | Evidence | Status |
|---|---|---|---|---|
| A1 | Critical | A locked (over-current tripped) outlet that was OFF could be switched ON through the API. | T31 before: relay 1, HTTP 200 | Fixed |
| A2 | Critical | The ping watchdog or a user power cycle could turn a tripped outlet back ON. | code review, host test | Fixed |
| A3 | Critical | After a firmware file was uploaded but not flashed, the safety daemon `mfid` stayed stopped: no over-current protection. | code review | Fixed |
| A4 | Critical | The build that was on the strip at 13:30 was reset by the hardware watchdog again and again a few minutes after boot (load 8-10, 1-2 MB free, log: "Watchdog has previously reset the system"). | `evidence/09-old-build-boot-capture.txt` | Not reproduced on the new image, see 05 |
| A5 | High | Root has no password, SSH is open and the web page has no login by default. Anyone on the LAN can switch outlets or flash firmware. | `Auth succeeded with blank password` in the device log | Partly fixed: every page now shows a red warning with a button to the password form until a password is set. Setting the password itself is left to the owner |
| A6 | Medium | Lock and trip state were lost on reboot: a tripped outlet with boot default "on" came back ON. | code review | Fixed: saved in `/etc/mfi/outlet_lock.dat`; verified by a real reboot |

## B. API

| # | Sev. | Problem | Evidence (before) | Status |
|---|---|---|---|---|
| B1 | High | `/mfi/sensors.cgi` returned the shell source of the API instead of running it. | T01 | Fixed |
| B2 | High | A `POST` without the anti-CSRF header, or from another origin, was accepted. | T03, T04: HTTP 200 | Fixed (403) |
| B3 | High | Every invalid request answered `HTTP 200` with no error: outlet 9, `state=banana`, `lock=banana`, dimmer 500, dimmer/mPort/serial commands on a board without them, unknown parameters, bad schedule action, watchdog interval 99999999. | T20-T29 | Fixed (400 / 404) |
| B4 | High | Refused actions reported success: power-cycling an OFF outlet, switching a locked outlet. | T30, T32 | Fixed (409) |
| B5 | High | Every `GET` read the hardware itself: about 8 extra SPI transfers per request, competing with the polling daemon. | T10: 18 -> 51 msg/s | Fixed (KV store) |
| B6 | High | Status was never marked stale: with the daemon dead the API kept returning old values as current. | T70 | Fixed |
| B7 | High | Concurrent saves lost data: only 3 of 8 simultaneous renames were kept. | T40 | Fixed (lock) |
| B8 | Medium | Saving system settings unchanged cut the NTP server list from 4 to 1. | T51 | Fixed |
| B9 | Medium | Monthly energy was rounded (12345.678 -> 12350.0). | T41 | Fixed |
| B10 | Medium | The meter chip signature listed only part of the outlets. | T50 | Fixed |
| B11 | Medium | `sys_save` with an empty body, as BusyBox `wget --post-data` sends it (no Content-Length), was silently ignored and answered success. | manual | Fixed (400) |
| B12 | High | `auth_save` with an empty body would have switched web login off. | code review | Fixed (400) |
| B13 | Low | Changing the timezone restarted cron although crond follows `/tmp/TZ` by itself. | `evidence/04-timezone-schedules.txt` | Removed |
| B14 | Medium | `mfi-api?net=status` took 2.25 s per call (`iwinfo`, `swconfig`). | measured | Fixed: answer cached for 4 s (0.12 s), dropped on any change |
| B15 | Medium | uhttpd allows only 3 CGI requests at once; a slow request delays the page. | config | Limit |
| B16 | High | `?wifi=scan` held the radio for about 20 s and `?net=status` got no answer for that whole time, so the Network tab stalled. With no Wi-Fi saved there is no client interface and the scan returned an empty list: nothing to pick from exactly when a network has to be chosen. | owner's report; `evidence/16` item 1 | Fixed: one scan at a time, result kept 30 s, status answers from its last value during a scan, temporary scan interface when none exists. Verified on the strip |
| B17 | Low | Network status reported the strip's own Wi-Fi MAC as the access point (`bssid`). | `evidence/16` item 2 | Fixed: taken from the kernel link state. Verified on the strip |
| B18 | High | A firmware upload takes 50 to 73 s when Wi-Fi is connected (15 s without); the web server's 60 s script limit answered "Bad Gateway" although the image had arrived. | `evidence/16` item 3 | Fixed: limit raised to 180 s (a 72.7 s upload then answered 200). The upload was not made faster |
| B19 | High | The 15-minute clean-up timer of an upload that was cancelled or replaced kept running and deleted the next staged image, so a later install silently never started. | `evidence/16` item 4 | Fixed in the script (stamp per upload); the deletion case was not replayed |

## C. Web page

| # | Sev. | Problem | Status |
|---|---|---|---|
| C1 | High | Controls could be drawn before the model was known, and switches could jump back between polls. | Fixed; no flicker in Chrome test |
| C2 | High | Errors from the API were not shown (the API always said 200, see B3/B4). | Fixed; messages shown as toasts |
| C3 | Medium | No sign that data was old when the daemon had stopped. | Fixed; pill shows "Stale Ns" |
| C4 | Medium | Outlet names: only plain ASCII letters, digits and a few signs are accepted; "Café 魚" is refused. The message does not say which characters are allowed. | Limit |
| C5 | Low | A blank name answered "renamed" although it resets to the default name. | Fixed |
| C6 | Low | After a refused save the input kept the refused value (e.g. max amps 999). | Fixed |
| C7 | Low | Rename, All On/Off, reboot, reset and flash used browser `prompt()`/`confirm()` boxes, which freeze the page and its polling. | Fixed: in-page dialog |
| C8 | Medium | The web server sends no cache headers, so after an update a browser can show the old page against the new API (it happened during this audit). | Fixed: the page compares its date with the server's copy and reloads once |

## D. UniFi controller agent (`mfi-mcalite`)

| # | Sev. | Problem | Evidence | Status |
|---|---|---|---|---|
| D1 | High | The controller sends `outlet.N.relay_state=enabled/disabled`. The agent only knew `true/false`, so `enabled` was read as OFF: every click in UniFi switched outlets off. | live capture; relays 10010000 -> 01101001 after the fix | Fixed |
| D2 | High | The agent reported the bridge alias `192.168.1.1` as its address instead of the address used to reach the controller. | status file | Fixed |
| D3 | Medium | Each UniFi click re-sends the state of *all* outlets, so a local change was undone by the next click. | capture | Fixed for new changes: reported as `outlet_overrides` |
| D4 | Medium | The `UP6` page has 7 controls; the strip has 8 outlets. | UniFi UI | Fixed: outlet 8 can copy outlet 1-7 (`follow8`), or use model `USPPDUP` |
| D5 | Medium | No energy display in UniFi. The stock UP6 firmware has `"has_metering": false` hard-coded and no power fields at all. | `e950-UP6-2.2.6...bin` | New model `USPPDUP`. The real controller **adopted it** (status `adopted: true`, HTTP 200). Whether its page shows power per outlet must be read in UniFi by the owner |
| D10 | Low | In `USPPDUP` mode UniFi draws all 20 outlets of a PDU Pro; the 12 this strip does not have (USB 1-4, AC 13-20) were not reported. Found by the owner in the UniFi page. | UniFi UI | Fixed: reported as switched off; commands for them are ignored |
| D11 | Medium | UniFi's "power cycle on internet loss" could not work: the agent did not report `internet`, and `relayctl` with `timeout` (the PDU form) was not understood. | PDU Pro firmware, code | Fixed: the agent pings a host and reports it; `timeout` is honoured. The real controller answered a simulated loss only with `noop` (no outlet was marked for it in UniFi), so its side is **not confirmed**; the strip's own Ping Watchdog is the working way |
| D12 | Low | Screen brightness and night mode from UniFi were ignored; the older `locate` / `unlocate` names were not understood. | PDU Pro firmware, code | Fixed: applied to the status LED (on/off only). Key names not yet seen from the real controller |
| D13 | Medium | Verbose mode of the agent printed the controller's device password hash to the log. | capture on the device | Fixed: `password` keys are masked |
| F7 | **Critical** | Every firmware install with "keep settings" silently reset the strip to defaults (UniFi adoption, Wi-Fi, names, SSH key lost). The flash has 4 kB erase blocks but the image put the jffs2 marker on a 64 kB boundary, so the saved settings were written where the next boot never looks. | seen on the strip at 10:22; image dump | Fixed in the image rules (`pad-rootfs-4k`); one install then kept everything, but this was only half of the cause: see F8 |
| C9 | High | Network page: the Wi-Fi and LAN forms were overwritten by a status answer that arrives about 2 s after the tab opens, wiping what the owner typed; after a save the empty password box looked like "not saved". | owner's report, Chrome | Fixed: typed values are never overwritten; the box says when a password is stored |
| C10 | Medium | Dark theme: every drop-down list showed light text on the browser's white list. | owner's report | Fixed: colour scheme declared, list colours set |
| C11 | Medium | "Scan Nearby Wi-Fi" showed nothing for about 20 s and nothing at all if the request failed, which reads as "no networks". | owner's report | Fixed: the list says that a scan is running and says when it failed |
| E4 | Medium | The LAN address changed on some restarts and installs (.177, .178, .165), so the page and bookmarks lost the strip. | seen four times | Fixed two ways: the strip asks for its last address (DHCP option 50), and it now has a unique name `mfi-<mac>` announced by mDNS (`http://mfi-dc0a3f.local/`) |
| D6 | Medium | "Forget" in Network 11 arrives as a reply of type `setdefault`; the agent only handled it as a `cmd`. Adoption by `cmd: set-adopt` was not handled. | public protocol notes | Fixed |
| D7 | Low | STUN (UDP 3478) never answers on this gateway, so UniFi cannot push; commands wait for the next inform. | no reply from device or PC | Limit; interval set to 5 s |
| D8 | Low | Agent HTTP timeout is 10 s. | code | Limit: the agent is its own process, so a slow controller cannot delay polling or the API |
| D9 | Low | Verbose log printed keys and Wi-Fi passwords. | code | Fixed |

## E. Network set-up (`mfi-netmgr`, written by another tool during the audit)

| # | Sev. | Problem | Status |
|---|---|---|---|
| E1 | High | The open set-up Wi-Fi ("mFi-Setup-XXXX") came up while a Wi-Fi was saved and the LAN had an address; a leftover `/var/run/mfi-setup-force` file kept it on. Wi-Fi reload loops drove the load to about 10. | Fixed: open network only when no Wi-Fi is saved **and** the LAN has no DHCP address |
| E2 | Medium | LAN and Wi-Fi client end up in the same subnet at the same time. | Limit: intended as a backup link; the wired side is preferred by route metric (10 against 20). Tested on 2026-12-18 with the owner's Wi-Fi: both addresses answered, each on its own interface, traffic left by the cable, nothing misbehaved (`evidence/15-real-wifi.txt`) |
| E3 | Medium | A build made while files were half edited was flashed: its `mfi-ctl` did not know `--cgi`, so the status API answered 502 and logged a usage text on every poll. | Process problem, see F4 |

## F. Project and documentation

| # | Sev. | Problem | Status |
|---|---|---|---|
| F1 | Medium | README did not mention the required `X-HTTP-Method-Override: POST` header; the example `curl` lines failed. | Fixed |
| F2 | Medium | `docs/unifi-mcalite-protocol.*` said `200 noop` before adoption (real: 404), `relay_state=true/false` (real: enabled/disabled), and that toggles send SIGUSR1. | Fixed |
| F3 | Low | `verify-firmware.py` had a hard-coded default path. | Fixed: relative to the script |
| F4 | High | The source tree and the device are edited and deployed by two tools at once (this audit and another agent session). Files changed under each other, and a mixed build reached the device. There is no version control. | Fixed in part: the mFi sources are committed in the `openwrt` clone on branch `mfi-gpl-firmware`, and docs, tools and this audit in a new repository at the project root. One deployer at a time remains a working rule for the owner |
| F5 | Low | README said recovery mode can be detected at 192.168.1.20; it answers ARP and TFTP but not ping. | Fixed in README |
| F6 | Medium | `release/` images (12:02) do not contain the later fixes (PDU model, `setdefault`, `outlet_overrides`). | Fixed: `release/` now holds the final build (16 images, checksums); the 12:02 set is kept in `backup/release-12h02/` |
| F8 | **Critical** | "Keep settings" still lost all settings at random (install at 14:02 on 2026-12-18: Wi-Fi, UniFi adoption and SSH key gone). The installer writes the saved-settings archive in records sized by the 4 kB erase block; the second record crosses a 4096-byte page boundary. The kernel's flash clean-up treats any such record as a hole and replaces it with zeroes, so the archive is corrupt when the first boot unpacks it. Timing decides: of the three such installs that day after the F7 fix, two kept the settings and one lost them (10:22 also had the F7 fault). Proven from a flash dump (`evidence/16` item 5). | Fixed in source (`package/system/mtd/src/jffs2.c`: no record crosses a page) and tested on the PC with the real archive. **Not yet proven on the strip**, see F9 |
| F9 | **Critical** | The install at 14:28 on 2026-12-18 (image with the F8 fix) was accepted, and the strip did not come back: no address, no answer on the recovery address either. Cause unknown; the image file checks out (kernel checksum good, identical kernel to the earlier image, file system unpacks). The install was written by the changed `mtd` (F8 fix), copied to the strip by hand beforehand, and the 14:23 image ships that same `mtd`: it is as much a suspect as the image. | **Open.** Needs the owner at the strip (power cycle, then TFTP recovery if needed) |

## Theories that testing disproved

Kept here so nobody repeats them:

- "crond keeps the old timezone after a change": false, the schedule fired without a restart.
- "The controller adopts only through a Wi-Fi vendor element": false, it adopted by inform.
- "My address fix made the controller adopt the strip": false, the adoption (18:37:38) was 26 s before the new binary (18:38:04).
- "`release/` holds the mismatched build": false, its `mfi-ctl` knows `--cgi`.
