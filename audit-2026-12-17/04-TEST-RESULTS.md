# 4. Test results

Device: mPower Pro US 8-port. "Before" = the system as found in the morning. "After" = the new image
(flashed at 15:14 on 2026-12-17, at `192.168.14.177`) plus the second-round programs copied on top at 16:07.
The API and UniFi suites were run again after that: 29 of 29 for the API (last run 17:10 on the final files); the UniFi suites were run last at about 16:55 with the final agent: 22 of 22 and
28 of 28, while the strip was adopted by the real controller. Only outlets 7 and 8 were switched
in the automatic tests.

## Summary

| Test | Before | After | Evidence |
|---|---|---|---|
| API black-box suite on the device | 8 of 30 | **29 of 29** (one check was dropped as not meaningful) | `01-api-before.txt`, `03-api-after.txt` |
| Host tests of `mfid`/`mfi-ctl` with simulated hardware, address and undefined-behaviour checkers on | - | 43 of 43, no checker report | `02-host-tests.txt` |
| Cross-build for the device (MIPS), all 8 board images | - | builds, `verify-firmware.py` PASS for all 8 | build log |
| UniFi agent against a test controller, model `UP6` | toggles switched the wrong way (D1) | **22 of 22** | `06-unifi-agent.txt` |
| UniFi agent against a test controller, model `USPPDUP` | did not exist | **28 of 28** | `06-unifi-agent.txt` |
| Ping Watchdog on the strip (outlet 8, unreachable host) | not tested | cycled after 2 failed pings, again after the cooldown, other outlets untouched | `12-internet-loss-and-unifi-actions.txt` |
| All On, restore refusals, LAN static save and back to DHCP, no-password warning | not tested | all as expected; relays and the load on outlet 4 untouched | `13-remaining-page-functions.txt` |
| Real restart from the controller command path | not tested | strip restarted, outlets stayed on, still adopted | `14-real-restart-from-controller.txt` |
| Factory reset | not tested | settings back to defaults in 131 s, outlets stayed on, no watchdog reset | `13-remaining-page-functions.txt` |
| Real firmware install through the web page's API | not tested | final image installed, programs match, outlets stayed on | `13-remaining-page-functions.txt` |
| Restore of a real backup | not tested | settings, SSH key and UniFi adoption back; controller answers 200 | `13-remaining-page-functions.txt` |
| Real Wi-Fi: connect, setup network off, both addresses reachable, 9 min stable after a restart | not tested | all as expected, no watchdog reset | `15-real-wifi.txt` |
| Full rerun on the final installed image (2026-12-18 10:59, strip at .165) | n/a | API 29/29, UniFi agent UP6 22/22 and USPPDUP 28/28; strip still adopted afterwards | end of `03-api-after.txt`, `06-unifi-agent.txt` |
| Install with keep settings | lost everything (F7) | SSH key, adoption, names kept; same address (this install; a later one lost everything again, see F8) | `13-remaining-page-functions.txt` |
| Find the strip by name | not possible | `mfi-dc0a3f.local` resolves, page opens, HTTP service announced | `13-remaining-page-functions.txt` |
| Locate, LED, brightness, night mode, restart, forget | partly | all pass against the test controller | `12-internet-loss-and-unifi-actions.txt` |
| Payload shape for both models (PC) | - | passed | `tests/test_unifi_payload.c` |
| Web page in Chrome | not run | 14 checks passed; second round 12 of 12 on the dialogs, plus reboot and page-reload checks | `08-web-ui-chrome.txt` |
| Firmware upload page (no flash) | not run | 6 of 6: junk, wrong board, factory image and wrong checksum refused; right image verified; cancel clears | `10-firmware-upload-page.txt` |
| Backup, login refusals, Wi-Fi / LAN validation, network status cache | not run | all as expected | `11-other-page-functions.txt` |
| Locks survive a restart (real reboot from the page) | lost | kept: relay 0, lock 1 with boot default "on" | `11-other-page-functions.txt` |
| Open set-up Wi-Fi rule, 9 cases (PC, stubbed commands) | - | 9 of 9 | `07-setup-ap-rule.txt` |
| Schedules follow a timezone change | worked already | works without the cron restart | `04-timezone-schedules.txt` |
| Boot stability, new image | old build: repeated watchdog resets | no reset in two observed boots (10 and 8 minutes) | `05-NOT-FIXED-NOT-TESTED.md` |

## API suite after the fixes (29 of 29)

- `/mfi/sensors.cgi` runs the API. POST without the header or from another origin: 403.
- Reads cause no SPI traffic: 17 msg/s idle and under load.
- Outlet 9, bad words, bad dimmer, missing hardware, unknown parameters, bad schedule, absurd watchdog
  interval: 400 or 404.
- Power cycle of an OFF outlet, switch of a locked outlet: 409. A locked OFF outlet stays OFF.
- Read right after a switch: 0 of 12 stale. Median switch time 51 ms, slowest 128 ms.
- 8 simultaneous renames: 8 kept. Monthly energy keeps 12345.678. Meter signature lists all outlets.
- NTP list stays at 4 servers. Schedule add, pause, delete work.
- Daemon killed: `stale: true`; daemon back: recovers.

## UniFi agent (test controller on the PC, reached through an SSH tunnel)

Both models: informs with 8 outlets from the KV store; adoption by `set-adopt` with a new key;
a change made on the CLI reported 1.6-2.6 s later and offered as `outlet_overrides`; controller ON and
OFF act on the right relay; a locked outlet cannot be switched; an unknown state word changes nothing;
`relayctl` power-cycles; "Forget" (`setdefault`) returns the agent to the default key.

- `UP6`: capability value 65539; writing UniFi outlet 7 also switches our outlet 8 (`follow8 7`) and the
  controller's own value for outlet 8 is ignored.
- `USPPDUP`: 20 outlets listed; ours are 5..12 with capability 3, no `has_*` flags and four readings each;
  USB 1..4 and AC 13..20 are reported off, and switching them ON changes no relay; switch tables present,
  no radio tables, state 1 before and 4 after adoption.

On the real controller: before the flash (model UP6) the owner confirmed that a click now switches the
outlet. After the flash the controller adopted the strip as `USPPDUP` (`adopted: true`, HTTP 200) and set
outlets 1 and 3 on. The power display in the UniFi page was not seen by this audit.

## Web page (Chrome, real device)

See `evidence/08-web-ui-chrome.txt`. In short: a real mouse click switches outlet 8 without flicker;
rapid clicks end in agreement between page and relay; lock, power cycle, boot state, schedule form,
tabs, error messages and the stale indicator behave correctly; unsafe names are refused and never
rendered as HTML; no script errors.

## 2026-12-18 afternoon: Wi-Fi scan, upload limit, "keep settings" (`evidence/16-wifi-scan-and-keep-settings.txt`)

| Check | Result |
|---|---|
| Owner's Wi-Fi saved by the owner in the Network tab | connected, own address, set-up network stayed off |
| Scan before the fix | 20.7 s; status had no answer during it |
| Scan after the fix | 5.4 s, 19 networks; status 0.84 s and sensors 0.14 s during the scan; repeat 0.15 s |
| Scan with no Wi-Fi interface (radio taken down for the test) | 8 networks found; radio back up and reconnected |
| Access point in status | was the strip's own MAC, now the real one |
| Upload of the image with Wi-Fi connected | "Bad Gateway" at 60 s before; HTTP 200 after 72.7 s with the 180 s limit |
| Install with "keep settings", 13:38 | settings kept (old writer, by luck as it turned out) |
| Install with "keep settings", 14:02 | **settings lost**; flash dump shows the cause (F8) |
| Restore of the 13:38 backup through the page's API | all settings back: same SSH key, Wi-Fi connected, UniFi adopted |
| Fixed writer on the PC, real archive and a 20 kB file, 4 kB and 64 kB blocks | no record crosses a page; file reassembles exactly |
| Install of the image with the F8 fix, 14:28 | **failed: the strip did not come back** (F9, open) |

Not repeated after these changes: the 29-check API suite and the two UniFi suites. The strip went off the
network before they could run. The numbers in the summary above are from the previous image.

## How to repeat

```
export MFI_SSH_OPTS="-o UserKnownHostsFile=<file>"     # optional
python3 tests/api_blackbox.py 192.168.14.177            # switches outlet 8 only
python3 tests/fake_unifi_controller.py 192.168.14.177 UP6
python3 tests/fake_unifi_controller.py 192.168.14.177 USPPDUP
python3 tests/test_mfid_host.py
bash    tests/test_setup_ap_rule.sh
```

`fake_unifi_controller.py` starts a second agent on the device with its own state files; the real agent
and its adoption are not touched. It needs the Python package `cryptography`.
