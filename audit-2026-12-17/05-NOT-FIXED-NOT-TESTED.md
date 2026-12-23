# 5. What is still open, and what was not tested

## The strip is off the network (since 14:28 on 2026-12-18)

The install of the image with the latest fixes was accepted and the strip never answered again (F9).
What to do at the strip:

1. Unplug it, wait 5 seconds, plug it in. Give it 3 minutes. It should answer at `http://mfi-dc0a3f.local/`.
2. If it does not, use TFTP recovery: PC on the cable with an address in `192.168.1.x`; unplug the strip,
   hold reset while plugging it in and keep holding 10-15 s; then, in this folder, run
   `python3 tftp_flash.py firmware/openwrt-ath79-tiny-ubnt_mpower-pro-squashfs-factory.bin --send`
   (without `--send` the script only checks the file; recovery mode does not answer ping). This is the
   10:42 build, the last image that ran on the strip and is still on disk (checksum in `firmware/SHA256SUMS`,
   same file as in `release/`). It does not have the fixes of 2026-12-18 afternoon. Do not use the 14:23
   build in `openwrt/bin/targets/` for this: its install is the one that did not come back, its `/sbin/mtd`
   is the changed writer that wrote that install, and the next build there overwrites it.
3. Restore the settings in the System tab from `backup/strip-before-install-2026-12-18-1430.tar.gz`
   (Wi-Fi, UniFi adoption, names, SSH key).

Until the strip is back, these are **not verified on the device**: the F8 fix, the B19 fix, the whole
14:23 build as an installed system, and the code-review changes of 2026-12-19 (`02-FIXES.md`, sixth round). The backup files contain the Wi-Fi password; keep the folder private.

## Needs the owner

1. **Energy in UniFi (D5).** The controller has adopted the strip as model `USPPDUP`. Please look at its
   page in UniFi: are outlets 5-12 there, and do they show power? (Plug a load into an outlet that is on.)
   If the page is unusable, set the model back to `UP6` in the web page and "Outlet 8 in UniFi" to 7
   (the earlier choice), then Forget and Adopt again.
   Note: after adoption the controller switched our outlets 1 and 3 on. No load was measured on them.
2. **Wi-Fi.** Done by the owner on 2026-12-18; it is in the two backups of that day.
3. **Passwords (A5).** Set a root password and switch on the web login.
4. **`release/` (F6).** Done: it holds the final build; the old set is in `backup/release-12h02/` if you want it back.
5. **Two tools on one tree (F4).** Put the project under git and let only one session build and flash.

## Wi-Fi

Entered by the owner on 2026-12-18 and tested (connected, set-up network off). An install with "keep settings"
then lost it again (F8); it was put back from a backup, not typed by this audit.

## Needs a look in UniFi (third round)

- **Power cycle on internet loss through UniFi.** Mark an outlet for it in UniFi, then set the Ping Watchdog host
  in the strip's page to an address that never answers (for example `192.0.2.1`, watchdog itself left disabled).
  Within about a minute the strip reports `internet: false`. If the outlet restarts, the controller's half works.
  Put the host back afterwards.
  A first try without any outlet marked (150 s of `internet: false` to the real controller) brought only
  `noop` replies. A second try with an outlet marked gave the same, and the controller's reply never names the
  marked outlet. It seems to decide from the gateway's own WAN state, so only a real outage can confirm it.
  Use the Ping Watchdog.
- **Brightness and night mode.** Change them in UniFi and watch the strip's LED. The key names come from the PDU
  firmware, not from a capture; if the LED does not react, the controller uses other names.
- **Restart from UniFi** was tested for real through a test controller; the button in UniFi itself was not pressed.

## Open problems

| # | Problem | Why still open |
|---|---|---|
| A4 | Watchdog resets a few minutes after boot on the 13:30 build. | See below. |
| A5 | No root password, no web login. | The page now warns on every tab; the password itself must be set by the owner. |
| E4 | New DHCP address after an install. | Fixed (asks for its last address, and is reachable as `mfi-dc0a3f.local`). A reservation on the router is still the surest. |
| C4 | Outlet names limited to plain ASCII. | The name travels through shell and UCI; widening it safely is a separate job. |
| E2 | LAN and Wi-Fi client in the same subnet. | Network design of `mfi-netmgr`, by the other tool. |
| F4 | Two tools on one tree. | Version control now exists (two repositories, see `01-PROBLEMS.md`); letting only one session build and flash is up to the owner. |

### A4 in detail

- Seen on the build that was on the strip at 13:30 (not built by this audit): the strip left the network
  about 3-4 minutes after power-on, again and again, and the next boot logged
  "Watchdog has previously reset the system". Load was 8-10 and 1-2 MB of memory were free.
  That build was also broken in another way (E3): every status poll failed and wrote a usage text to the log.
- With `mfi-netmgr` disabled, that build stayed up for more than 8 minutes. **One boot only**, with an SSH
  session open, so this is a hint and not a proof.
- On the new image the loop did **not** appear: about 10 minutes after the flash without a reset; then a
  reboot with a saved (made-up) Wi-Fi, 8 minutes, no reset, peak load 4.9, 2 MB free, no watchdog line;
  the same boot was still up after 14 minutes once the Wi-Fi settings were put back.
- **Not tested:** a Wi-Fi that really connects, in the same subnet as the cable. That was the state of the
  strip when the loop was seen. If the loop returns after the Wi-Fi is saved: enter recovery (hold reset
  while plugging in, 10-15 s) and flash again, or log in during the first two minutes and run
  `/etc/init.d/mfi-netmgr disable`.
- The margin is thin in any case: a 30 s hardware watchdog on a device that boots with a load of 5 and
  2 MB free. Starting fewer services at boot would help.

## Not tested

- Factory reset, restore of a real backup, a real firmware install through the web API and a real restart from
  the controller path were all run at the end, with the owner's permission (tested, see `04-TEST-RESULTS.md`).
- Saving a real Wi-Fi and switching the web login on (both need a password only the owner has).
  A static LAN address was saved and changed back to DHCP on the real network (tested).
  Their refusals were tested, and a made-up Wi-Fi was saved once.
- A real flash through the web page. Upload, verify, refuse and cancel were tested; the flash itself was done by TFTP.
  One `sysupgrade` over SSH on the old build did **not** take effect (the strip restarted with the old
  system); the cause was not found because the output was lost.
- Boards other than the mPower Pro US 8-port (mPower, mPower mini, EU, mPort, dimmers): host tests with
  simulated hardware only.
- Real over-current trip with a load. Trip handling is covered by host tests and by the lock tests.
- Long runs (days), energy counters across a month change, flash wear.
- UniFi: the real controller with the new agent build (only the test controller), firmware upgrade
  requests, STUN push.
- The open set-up Wi-Fi rule on the device in all 9 cases. Checked on the device: "LAN has DHCP, no Wi-Fi
  saved -> off" and "Wi-Fi saved -> off". The other cases ran on the PC with stubbed commands.

## Mistakes made during the audit

- **I installed the F8 fix on the strip before testing the changed writer on the PC.** The PC test was done
  afterwards and passed, but the order was wrong, and the strip did not return from that install (F9).
- **I called F7 "proven" after one good install.** "Keep settings" fails by timing; one success proved nothing.

- **My first `deploy.sh` run changed network settings on the strip.** It executed the repository's
  `99-mfi-defaults`, which the other tool had just rewritten, so `network`, `dhcp`, `firewall` and
  `uhttpd` settings changed. I restored them (file sizes matched the originals) and removed that step
  from `deploy.sh`.
- **I looked for recovery mode with ping.** The boot loader does not answer ping, so recovery mode was
  probably ready at least once without my noticing. `tftp_flash.py` does not depend on ping.
- **A 60 s limit cut off the first SSH upgrade**, so its output was lost.
- The first timezone test was invalid in its second half (the save was ignored). It was repeated, see
  `evidence/04-timezone-schedules.txt`.
- **A validation test saved a Wi-Fi by mistake.** I sent `enc=` instead of `encryption=`, so the request was
  valid and stored a test network "Test". I put the wireless settings back by hand and repeated the test.
