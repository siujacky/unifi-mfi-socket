# mFi OpenWrt: independent audit, 2026-12-17

Scope: `openwrt/package/mfi/` (daemon, CLI, web API, web page, UniFi agent, kernel module) and the
device, an mFi mPower Pro US 8-port. Reviewed as a third party; everything was tested on the real strip.

## Status on 2026-12-23

- **Strip back online and adopted:** `192.168.14.165` (`http://mfi-dc0a3f.local/`, MAC `44:d9:e7:dc:0a:3f`) is running stably on both wired LAN and backup Wi-Fi (`phy0-sta0`), adopted in **UniFi Network 11.1.61** as `USPPDUP` (`HTTP 200`).
- **Unpopulated `USPPDUP` ports disabled:** USB ports `1–4` and AC ports `13–20` now report `outlet_caps: 0` (no relay/meter capability) and `relay_state: false`, and are pushed back as `false` in `outlet_overrides` (verified on `192.168.14.165` and in `pinned/usr/sbin/mfi-mcalite`).
- **Git repository & overlay:** Full clean-room GPL OpenWrt overlay (`openwrt-overlay/`) and patches (`openwrt-patches/`) are tracked in git and pushed to `https://github.com/siujacky/unifi-mfi-socket`.

## Earlier status on 2026-12-18, 14:45

**The strip is off the network.** An install at 14:28 was accepted and the strip did not come back (F9 in
`01-PROBLEMS.md`). It needs a power cycle, and TFTP recovery if that does not help
(`05-NOT-FIXED-NOT-TESTED.md`, first section). Found the same afternoon: "keep settings" loses the settings at
random (F8, cause proven from a flash dump, fix written and PC-tested, not yet proven on the strip), and five
API and page problems around the Wi-Fi scan and firmware upload (B16 to B19, C11). The lines below describe
the state before that install.

## Result in one page

- **62 problems written up** (`01-PROBLEMS.md`). All API and web page problems found are fixed and verified on
  the device, except two stated limits (ASCII-only outlet names, 3 parallel requests). Not yet verified on the
  device: the fixes for B19 and F8 and the code-review changes of 2026-12-19 (`05-NOT-FIXED-NOT-TESTED.md`).
- **Hardware polling is now separate from API reads**: one daemon owns the hardware and publishes a
  key-value store in RAM; everything else reads that store (`03-KV-ARCHITECTURE.md`).
- **API tests: 8 of 30 before, 29 of 29 after.** UniFi agent: 22 of 22 and 28 of 28 against a test
  controller. Web page: checked in Chrome; the three small notes from the first pass are fixed too
  (`04-TEST-RESULTS.md`).
- **One device throughout.** Every test in this audit ran on the same strip, hardware address `44:d9:e7:dc:0a:3f`. Only its DHCP address moved (.166, .167, .177, .178, .165, and .163 once after an install). Checked on 2026-12-18: nothing answers at `192.168.14.166` any more, and `192.168.14.165` answers with that hardware address.
- **Address.** The request named `192.168.14.166`; that is where the audit started. The TFTP flash erased the
  settings, and the strip has answered at `192.168.14.177` (DHCP) until the final install through the web page; it is at `192.168.14.165` now, and reachable by name as `http://mfi-dc0a3f.local/`. Same device, same MAC.
- **The strip runs the final image** (installed through the web page after a factory reset) at `192.168.14.165`, and the real UniFi controller
  has adopted it as a metered "USP PDU Pro".
- **Still open** (`05-NOT-FIXED-NOT-TESTED.md`):
  1. Whether the UniFi page actually shows power per outlet: the owner has to look.
  2. The watchdog reset loop seen on an earlier build did not come back on the new image, but the exact
     case (a Wi-Fi that really connects) is untested.
  3. No root password and no web login.
  4. Two tools edit and flash the same tree; there is no version control.

## Files

| File | Content |
|---|---|
| `01-PROBLEMS.md` | Every problem, with severity, evidence and status; disproved theories |
| `02-FIXES.md` | What was changed, file by file; the new UniFi model |
| `03-KV-ARCHITECTURE.md` | The KV store design and its measured effect |
| `04-TEST-RESULTS.md` | Before / after results and how to repeat them |
| `05-NOT-FIXED-NOT-TESTED.md` | Open items, untested areas, mistakes made during the audit |
| `06-DEPLOY-ROLLBACK.md` | State of the strip, flashing, deploy script, rollback |
| `tests/` | Test programs |
| `evidence/` | Raw output of the test runs |
| `firmware/` | The image that is on the strip, with checksums |
| `pinned/`, `pinned.md5` | The audited programs as built; `deploy.sh` installs them without flashing |
| `backup/` | Source and device settings as found |
| `tftp_flash.py` | Sends a factory image to recovery mode |
