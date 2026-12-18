# mFi OpenWrt: independent audit, 2026-12-17

Scope: `openwrt/package/mfi/` (daemon, CLI, web API, web page, UniFi agent, kernel module) and the
device, an mFi mPower Pro US 8-port. Reviewed as a third party; everything was tested on the real strip.

## Result in one page

- **55 problems written up** (`01-PROBLEMS.md`). All API and web page problems found are fixed and verified on
  the device, except two stated limits (ASCII-only outlet names, 3 parallel requests).
- **Hardware polling is now separate from API reads**: one daemon owns the hardware and publishes a
  key-value store in RAM; everything else reads that store (`03-KV-ARCHITECTURE.md`).
- **API tests: 8 of 30 before, 29 of 29 after.** UniFi agent: 22 of 22 and 28 of 28 against a test
  controller. Web page: checked in Chrome; the three small notes from the first pass are fixed too
  (`04-TEST-RESULTS.md`).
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
