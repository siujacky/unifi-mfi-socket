# AI Engineering Handover, Lessons Learned & Hardware Recovery Playbook

This document is a direct engineering handover for the next AI agent (or developer) working on **`unifi-mfi-socket`** — the clean-room **GPL-2.0-or-later** OpenWrt (`v25.12.6`, Linux `6.12`, `ath79/tiny`) firmware and UniFi SmartPower (`mcalite`) bridge for Ubiquiti mFi AR9331 power strips, sockets, dimmers, and sensor hubs.

> **PLEASE READ CAREFULLY BEFORE DEPLOYING TO HARDWARE:**
> Real 120 V / 230 V AC equipment may be powered by the test strip! Always run **`./pre-deploy-check.sh`** on the host PC, verify **zero errors**, take a pre-change backup, and confirm relay states before and after every deployment.

---

## 1. Current System & Hardware State (As of 2026-12-23)

- **GitHub Repository:** `https://github.com/siujacky/unifi-mfi-socket` (`git@github.com:siujacky/unifi-mfi-socket.git`, branch `main`).
- **Build Target:** OpenWrt `v25.12.6` (`r33311-981c978eff`), Linux `6.12.112`, `ath79/tiny`, building all **8 Ubiquiti `MF.ar933x` profiles** (`ubnt_mpower-pro`, `ubnt_mpower-pro-eu`, `ubnt_mpower`, `ubnt_mpower-mini`, `ubnt_mfi-iwo2u`, `ubnt_mfi-iwd1u`, `ubnt_mport`, `ubnt_mport-serial`).
- **Prebuilt & Build Artifacts:**
  - `release/` *(tracked in Git)* — All 16 latest verified GPL images (`8 × *-squashfs-factory.bin` + `8 × *-squashfs-sysupgrade.bin`) and `release/SHA256SUMS`, ready to flash right after `git clone`.
  - `openwrt/bin/targets/ath79/tiny/` *(gitignored)* — Local OpenWrt build output directory (`./build.sh` copies verified outputs into `release/`).
- **Live Hardware Test Bench (when online on local LAN):**
  - **Device:** Ubiquiti **mPower Pro 8-Port US** (`ubnt_mpower-pro`), MAC `44:d9:e7:dc:0a:3f`.
  - **Discovery / IP:** `http://mfi-dc0a3f.local/` (latest wired DHCP lease `192.168.14.165`).
  - **UniFi Controller:** **UniFi Network Server `11.1.61`** at `http://192.168.14.1:8080/inform`.
  - **Adopted Mode:** Emulating **`USPPDUP` (USP PDU Pro)** (`adopted: true`, `HTTP 200`). Physical mFi outlets `1..8` map to **UniFi outlets `5..12`** with live `V`, `A`, `W`, `PF`, and total wattage; unpopulated USB ports `1..4` and AC ports `13..20` are permanently disabled (`outlet_caps: 0`, `relay_state: false`).

---

## 2. Repository Map & Source-of-Truth Rules

| Path | Tracked in Git? | Purpose & Editing Rule |
| :--- | :---: | :--- |
| `openwrt-overlay/` | **YES** | **PRIMARY SOURCE OF TRUTH.** Contains all `package/mfi/*` kernel modules & userspace C/CGI/Web UI files plus `target/linux/ath79/*` Device Trees and kernel patches. **Always edit files here!** |
| `openwrt-patches/openwrt-v25.12.6-mfi.patch` | **YES** | **UPSTREAM PATCHES** applied once to OpenWrt `v25.12.6` (`common-ubnt.mk` 4 KB rootfs padding, `package/system/mtd/src/jffs2.c` 4 KB page-aligned JFFS2 writer, `02_network`). If you modify upstream OpenWrt files outside `openwrt-overlay/`, regenerate this patch! |
| `openwrt/` | No (`.gitignore`) | Cloned OpenWrt `v25.12.6` build tree. **`./build.sh` copies `openwrt-overlay/` into `openwrt/` on every run** — any manual edit made only in `openwrt/` will be overwritten! |
| `pre-deploy-check.sh` | **YES** | **MANDATORY PRE-DEPLOY GATE.** Runs drift checks, `sh -n`/`bash -n`/`py_compile`, `-Werror` + ASan/UBSan builds, 42-test `mfid` host suite, 20-port UniFi JSON assertions, 9-state `mfi-netmgr` tests, and firmware CRC checks. |
| `build.sh` | **YES** | Reproducible full firmware builder; runs `verify-firmware.py` and updates `release/` + `release/SHA256SUMS`. |
| `release/` | **YES** | Prebuilt verified `openwrt-25.12.6-ath79-tiny-ubnt_*-squashfs-{factory,sysupgrade}.bin` images for all 8 models + `SHA256SUMS`. |
| `flash-mfi.py` | **YES** | Cross-platform zero-dependency Python 3 U-Boot TFTP recovery flasher & factory image validator for all 8 models. |
| `verify-firmware.py` | **YES** | Validates `OPEN`/`UBNT` container magic, `PART` flash offsets (`0x9f050000` / `0x9f150000`), uImage CRCs, and SquashFS magic. |
| `audit-2026-12-17/` | **YES** (except `backup/` & `firmware/`) | Contains `deploy.sh` (live userspace overlay installer + `--rollback`), `pinned/` + `pinned.md5` (MIPS binaries deployed by `deploy.sh`), `tests/` (host & controller test suites), and Rounds 1–7 engineering logs. |
| `docs/` | **YES** | `FLASHING.md` (end-user flashing guide), `unifi-mcalite-protocol.md` / `.html` (complete UniFi SmartPower wire spec & ESP32 client), and `AI-HANDOVER.md` (this file). |

---

## 3. Mandatory Pre-Deploy Checklist (Zero-Error Gate)

**Never skip a step below before deploying to physical hardware:**

### Step 1 — Run `./pre-deploy-check.sh` on the Host PC
```bash
./pre-deploy-check.sh
```
This script verifies:
1. **Zero drift** between `openwrt-overlay/` and `openwrt/`.
2. **Zero syntax errors** across all POSIX `sh` CGIs/init scripts (`mfi-api.cgi`, `mfi-portal.cgi`, `mfi-netmgr.sh`, `99-mfi-defaults`, `95-mfi-netmgr.hotplug`), `bash` scripts, and Python scripts.
3. **Zero compiler warnings or memory errors** compiling `mfid.c`, `mfi-ctl.c`, `mfi-mcalite.c`, `unifi_proto.c`, and `unifi_gcm.c` with `gcc -std=c99 -Wall -Wextra -Werror -fsanitize=address,undefined`.
4. **UniFi JSON contract verification** (`UP6` 8-outlet & `USPPDUP` 20-outlet schema, verifying disabled ports `1..4` & `13..20` emit `outlet_caps: 0` and `relay_state: false`).
5. **42 host hardware-owner assertions** (`test_mfid_host.py` under ASan+UBSan: malformed/binary fuzzing, lock & over-current trip persistence across reboots, power-cycle crash recovery, 120 concurrent socket writers, mPort & dimmer boards).
6. **All 9 `mfi-netmgr` setup-AP truth-table cases** (`test_setup_ap_rule.sh`).
7. **All 8 firmware containers** (`verify-firmware.py` + `flash-mfi.py --model <m>`).

### Step 2 — Cross-Compile for MIPS (`ath79/tiny`)
- For a fast userspace-only compile check:
  ```bash
  make -C openwrt package/mfi/mfi-tools/clean package/mfi/mfi-tools/compile -j"$(nproc)" V=s
  ```
- For a full firmware build across all 8 hardware profiles (also updates `release/` + `SHA256SUMS`):
  ```bash
  ./build.sh
  ./pre-deploy-check.sh
  ```
- Check partition headroom in `verify-firmware.py` output:
  - `kernel_part` MUST stay `<= 1,048,576 B` (1024 KB).
  - `rootfs_part` MUST stay well below `6,684,672 B` (6528 KB — leave at least ~1.5 MB free for the JFFS2 `/overlay` filesystem!).

### Step 3 — Safe Hardware Deployment
1. **Verify target health & save backup first:**
   ```bash
   DEVICE="192.168.14.165"   # or mfi-dc0a3f.local
   curl -fsS -m 5 "http://${DEVICE}/cgi-bin/mfi-api" | head -c 200; echo
   ssh "root@${DEVICE}" 'cat /proc/power/relay[1-8] 2>/dev/null | tr -d "\n"; echo'
   ```
2. **Choose the least invasive deployment method:**
   - **Userspace-only update (preferred — zero NOR kernel/squashfs erase, 5-second rollback):**
     Update the 13 tracked files in `audit-2026-12-17/pinned/` from `openwrt/build_dir/target-mips_24kc_musl/mfi-tools-1.0.0/ipkg-mips_24kc/mfi-tools/` (**DO NOT copy `etc/config/mfi` or `lib/apk` into `pinned/`!**), regenerate `audit-2026-12-17/pinned.md5`, and run:
     ```bash
     ./audit-2026-12-17/deploy.sh "${DEVICE}"
     ```
     Confirm `relays before:` equals `relays after:` and `/cgi-bin/mfi-api` returns `HTTP 200` JSON.
   - **Testing UniFi protocol changes safely before touching production adoption:**
     ```bash
     python3 audit-2026-12-17/tests/fake_unifi_controller.py "${DEVICE}" USPPDUP
     ```
     *(Note: `fake_unifi_controller.py` switches outlets 7 and 8 during its test and restores them at exit — confirm nothing critical is plugged into outlets 7 & 8 before running it!)*
   - **Full image upgrade (required ONLY for kernel modules, Device Trees, or base OpenWrt packages):**
     Download a backup tarball first (`ssh root@${DEVICE} "sysupgrade -b -"` > `audit-2026-12-17/backup/pre-upgrade-$(date +%F-%H%M).tar.gz` and `chmod 600` it), then flash **`*-squashfs-sysupgrade.bin`** via Web UI (**System → Firmware**) or `sysupgrade -v /tmp/fw.bin`. Wait a full **90–120 seconds** for reboot.

---

## 4. Hard-Earned Lessons Learned (Do Not Repeat These Mistakes!)

Every item below comes from a real bug or outage encountered on real Ubiquiti mFi hardware during this project:

### Lesson 1: Never install flash/MTD/filesystem code on hardware before testing it on the host PC
- **What happened (`F8`/`F9`):** During Round 5, a modified `/sbin/mtd` (`jffs2.c`) was deployed and used to flash the strip *before* running a host simulation on the PC. The strip failed to come back onto the network after reboot and required physical intervention.
- **Rule:** Always test new C logic on the PC with `-Werror -fsanitize=address,undefined` (`./pre-deploy-check.sh`) before touching the device, and always test image upgrades on an Ethernet-equipped `mPower Pro` before any Wi-Fi-only `mPower Mini` / `mPower 3-Port`.

### Lesson 2: Ubiquiti U-Boot TFTP recovery (`192.168.1.20`) NEVER replies to `ping`
- **What happened:** Checking `ping 192.168.1.20` while holding Reset made it look like the strip never entered recovery mode, when U-Boot was actually ready and waiting the whole time.
- **Rule:** Ubiquiti AR9331 U-Boot only implements ARP and UDP port `69` (TFTP) — **zero ICMP echo**. Always detect recovery mode with `python3 flash-mfi.py --model <model> --send`. Also **turn off Wi-Fi on the recovery PC** if the PC's Wi-Fi network uses `192.168.1.x/24`, otherwise packets to `192.168.1.20` route over Wi-Fi instead of the Ethernet cable.

### Lesson 3: UniFi Network 11 `USPPDUP` sends all 20 outlets on every click and shows `"Getting Ready"`
- **What happened:** When the user toggled Socket 20 in UniFi Network `11.1.61`, two confusing things happened:
  1. UniFi generated a new `cfgversion` and entered **`"Getting Ready"`** (provisioning) for ~2–6 seconds until the next HTTP inform echoed `cfgversion` (because UDP `3478` STUN was not reachable to push an instant wakeup).
  2. UniFi re-sent its entire stored 20-port `system_cfg` (`outlet.1.relay_state=enabled|disabled` ... `outlet.20.relay_state=...`), and unpopulated ports `1..4` and `13..20` could appear enabled in UniFi UI.
- **Rule:**
  - In `USPPDUP` mode, physical outlets `1..N` map to UniFi `5..(4+N)`. Unpopulated ports (`1..4` and `(5+N)..20`) MUST report `outlet_caps: 0` and `relay_state: false`, ignore any switching commands outside `1..hw_outlets`, and push `outlet_overrides` back as `relay_state: false` if UniFi sends `enabled` for them.
  - Also remember UniFi Network 11 quirks: `relay_state` in `system_cfg` uses `"enabled"`/`"disabled"` (not `"true"`/`"false"`), adoption uses `"cmd": "set-adopt"` or `mgmt_cfg` without `"cmd": "adopt"`, and pre-adoption `/inform` returns `HTTP 404` while still showing the device in the UI!

### Lesson 4: Never execute `99-mfi-defaults` or overwrite `/etc/config/mfi` during live `deploy.sh`
- **What happened:** An early `deploy.sh` executed `/etc/uci-defaults/99-mfi-defaults` on the live strip, unexpectedly rewriting live `network`, `dhcp`, `firewall`, and `uhttpd` settings. Similarly, copying default `/etc/config/mfi` over a live device wipes its UniFi `inform_url` and watchdog settings.
- **Rule:** `99-mfi-defaults` is strictly for first-boot firmware initialization. `audit-2026-12-17/pinned/` must contain **only** the 13 stateless binaries/scripts/web assets listed in `audit-2026-12-17/pinned.md5`.

### Lesson 5: `uhttpd` terminates timed-out or closed CGI requests with `SIGKILL`
- **What happened (`B16`/`B19`):** Shell `trap cleanup EXIT INT TERM` inside `mfi-api.cgi` never ran when a browser tab closed or `uhttpd` hit its script timeout, because `uhttpd` sends uncatchable **`SIGKILL`**. Leftover temporary `wlan0-scan` interfaces stole the radio's MAC address and broke client Wi-Fi, and stopped services after a cancelled firmware upload stayed stopped.
- **Rule:** Any temporary state created by `mfi-api.cgi` (like temporary Wi-Fi scan VAPs or firmware upload service stops) MUST be cleaned up by an independent detached child process / timer that survives `SIGKILL` of the CGI parent.

### Lesson 6: One working `"Keep Settings"` upgrade does NOT prove JFFS2 flash alignment
- **What happened (`F7`/`F8`):** Kept settings (`sysupgrade.tgz`) vanished intermittently across reboots even after fixing `common-ubnt.mk` 4 KB rootfs padding (`-p 0x1000`), because OpenWrt's `/sbin/mtd` (`package/system/mtd/src/jffs2.c`) wrote JFFS2 `dirent`/`inode` records across 4096-byte page boundaries — which Linux's JFFS2 scanner treats as flash corruption/holes!
- **Rule:** **Never remove or weaken `openwrt-patches/openwrt-v25.12.6-mfi.patch`** (`common-ubnt.mk` 4 KB padding + `jffs2.c` 4096-byte page-boundary padding). Note that `mtd` runs from the *currently running* firmware during `sysupgrade`, so upgrading *from* a pre-2026-12-18 build can still lose settings once — always download a backup first!

### Lesson 7: Switching `mfi.unifi.model` (`UP6` ↔ `USPPDUP` ↔ `UP1`) requires Forgetting in UniFi first
- **Rule:** UniFi caches device model capabilities and outlet layout per MAC address on adoption. Always **Remove / Forget** the device in UniFi Network before changing `mfi.unifi.model` and re-adopting.

### Lesson 8: AR9331 has a 30-second hardware watchdog and tight RAM/CPU margins (`A4`)
- **What happened:** At boot, OpenWrt on AR9331 hits a load average of ~5 with ~2 MB free RAM while a 30-second hardware watchdog ticks. An early build with a broken polling loop drove load to 8–10 and triggered watchdog resets every 3–4 minutes (`Watchdog has previously reset the system`).
- **Rule:** Keep `mfid` single-threaded, non-blocking (pings and power-cycles must never block the main poll/socket loop), and lightweight; avoid spawning heavy shell pipelines every second.

### Lesson 9: Never mix `*-factory.bin` and `*-sysupgrade.bin`
- **`*-squashfs-factory.bin`** has a `268`-byte `OPENMF.ar933x...` container + `PART` headers for **U-Boot TFTP recovery (`flash-mfi.py`)** and **stock Ubiquiti `fwupdate.real`**.
- **`*-squashfs-sysupgrade.bin`** is a raw `uImage + SquashFS + 4 KB JFFS2 EOF marker` for **OpenWrt Web UI (**System → Firmware**) and `sysupgrade`**.

### Lesson 10: Do not run two agents or two build/flash sessions concurrently (`F4`)
- Only one terminal/agent may run `./build.sh`, `deploy.sh`, or `flash-mfi.py` at a time, and all persistent edits must be made in `openwrt-overlay/` and committed cleanly.

---

## 5. Hardware Recovery Playbook (4 Levels)

If a deployment misbehaves, escalate cleanly from Level 1 to Level 4:

### Level 1: Instant Userspace Rollback (~5 Seconds — SSH Reachable)
If a `deploy.sh` update introduced a bug in `mfid`, `mfi-ctl`, `mfi-mcalite`, `mfi-netmgr`, `mfi-api.cgi`, or `index.html`:
```bash
./audit-2026-12-17/deploy.sh <device-ip> --rollback
```
- Restores the saved pre-deploy tarball (`audit-2026-12-17/backup/pre-deploy-<device-ip>.tar.gz`), restarts `mfid`, `mfi-mcalite`, and `uhttpd`, verifies relay states did not change, and confirms `/cgi-bin/mfi-api` responds with `HTTP 200`.

### Level 2: Network / Config Lockout or Watchdog Loop Recovery (OpenWrt Still Boots)
1. **Check mDNS first:** DHCP IP may have changed after reboot — try `ping -c2 mfi-<last6mac>.local` (e.g. `http://mfi-dc0a3f.local/`).
2. **Force Setup Wi-Fi AP (`mFi-Setup-XXXX`):** If no Wi-Fi is saved and Ethernet lost DHCP, unplug the Ethernet cable, wait ~30 seconds, join the open **`mFi-Setup-XXXX`** Wi-Fi AP on a laptop/phone, and open **`http://10.10.10.10/`**.
3. **Stop a boot-looping service in the early SSH window:** If a bad Wi-Fi/LAN subnet conflict causes a reset after 2–3 minutes, SSH in during the first 60 seconds after power-on and run:
   ```bash
   /etc/init.d/mfi-netmgr stop && /etc/init.d/mfi-netmgr disable
   ```
4. **Reset OpenWrt `/overlay` settings to clean defaults (`firstboot`):**
   - Over SSH: `firstboot -y && reboot`
   - Physically (no SSH needed): Wait until OpenWrt has finished booting (~60 s after power-on), then press and hold the **Reset** pinhole button for **6–10 seconds** and release. OpenWrt wipes JFFS2 `/overlay` and reboots to fresh factory defaults.

### Level 3: Clean Re-Flash via OpenWrt `sysupgrade` (SSH or Web UI Reachable)
If kernel modules or rootfs files need a clean slate while OpenWrt is reachable:
```bash
scp -O release/openwrt-25.12.6-ath79-tiny-ubnt_mpower-pro-squashfs-sysupgrade.bin root@<device-ip>:/tmp/fw.bin
# Keep settings:
ssh root@<device-ip> "sysupgrade -v /tmp/fw.bin"
# Or wipe corrupted settings cleanly (-n):
ssh root@<device-ip> "sysupgrade -n -v /tmp/fw.bin"
```
*(Note: `sysupgrade` terminates SSH as it switches to RAM — do NOT treat the closed SSH connection as an error! Wait **90–120 seconds** before reconnecting.)*

### Level 4: Bare-Metal U-Boot TFTP Recovery (100% Brick-Proof on Ethernet Models)
If the device will not boot Linux at all, never answers HTTP/SSH, or lost power mid-flash:
Ubiquiti's `u-boot` partition (`0x9f000000`) is write-protected and untouched, so **U-Boot TFTP recovery always works** on Ethernet-equipped models (`mPower Pro` 8-Port US, `mPower Pro` 6-Port EU, `mPort`, `mPort Serial`).

1. **Prepare your PC's network interface:**
   - **Disable Wi-Fi temporarily** if your Wi-Fi network uses `192.168.1.x/24`!
   - Plug an Ethernet cable directly from your PC (or an unmanaged switch) to the mFi device's RJ45 LAN port.
   - Assign static IP **`192.168.1.2/24`** to your PC's wired adapter:
     ```bash
     # Linux (replace eth0 with your wired interface name, e.g. enp3s0):
     sudo ip link set eth0 up
     sudo ip addr add 192.168.1.2/24 dev eth0
     ```
2. **Start `flash-mfi.py` BEFORE powering on the strip:**
   ```bash
   # Auto-selects & CRC-verifies release/*ubnt_<model>-squashfs-factory.bin:
   python3 flash-mfi.py --model mpower-pro --send
   ```
   *(Match `--model` to the exact hardware: `mpower-pro`, `mpower-pro-eu`, `mport`, or `mport-serial`.)*
3. **Enter U-Boot TFTP Recovery on the device:**
   - Unplug AC power from the mFi device.
   - Hold down the recessed **Reset** button with a paperclip.
   - While holding **Reset**, plug AC power back in.
   - Keep holding **Reset** for **~12–15 seconds** until the status LED flashes **alternating Blue and Amber (Orange)**, then release **Reset**.
   - *(Do NOT run `ping 192.168.1.20` — recovery mode does not answer ping. `flash-mfi.py` probes UDP `192.168.1.20:69` and uploads all ~11,137 blocks in ~3–5 seconds.)*
4. **Wait for NOR flash write & automatic reboot:**
   - Once `flash-mfi.py` prints `[SUCCESS] Firmware uploaded`, **DO NOT UNPLUG POWER!**
   - Wait **90–120 seconds** while U-Boot erases and programs NOR flash and reboots into OpenWrt.
5. **Clean up & restore configuration:**
   - Remove the temporary static IP on your PC (`sudo ip addr del 192.168.1.2/24 dev eth0`) and re-enable Wi-Fi.
   - Plug the mFi strip back into your normal LAN switch/router.
   - Open `http://mfi-<last6mac>.local/` (e.g. `http://mfi-dc0a3f.local/`), verify `/cgi-bin/mfi-api`, and restore your saved configuration archive in **System → Backup / Restore** if needed.

> **Special Warning for Wi-Fi-Only Models (`mPower Mini`, `mPower 3-Port`, `In-Wall Outlet`, `In-Wall Dimmer`):**
> Because Wi-Fi-only models do not expose an external RJ45 Ethernet port, recovering from a non-booting kernel/rootfs requires opening the enclosure (high-voltage mains hazard — **unplug from AC mains completely!**) and attaching a 3.3 V UART serial console / SPI programmer. **Never flash an experimental kernel or unverified image onto a Wi-Fi-only model first** — always validate with `./pre-deploy-check.sh` and on an Ethernet-equipped `mPower Pro` first!
