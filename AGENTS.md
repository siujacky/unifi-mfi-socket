# Instructions & Safety Rules for AI Coding Agents (`AGENTS.md`)

> **CRITICAL MESSAGE TO THE NEXT AI AGENT — READ THIS ENTIRE FILE BEFORE EDITING OR DEPLOYING ANYTHING**
>
> You are working on firmware and daemons that control **real mains-voltage (120 V / 230 V AC) Ubiquiti mFi smart sockets and 8-port power strips** with live network equipment plugged into them.
>
> **NEVER deploy unverified C code, shell/CGI scripts, MTD flash changes, or `.bin` firmware images directly to hardware.** Every mistake on an embedded AR9331 (8 MB NOR flash, 32–64 MB RAM, 30 s hardware watchdog) can switch off live AC relays, corrupt kept settings across reboot, or knock the strip off the network.
>
> For full background, real incident history, and step-by-step recovery commands, read **[`docs/AI-HANDOVER.md`](docs/AI-HANDOVER.md)** before starting work.

---

## 1. Non-Negotiable Rules

1. **`openwrt-overlay/` is the ONLY source of truth for mFi packages & Device Trees.**
   - `openwrt/` is gitignored and **`./build.sh` copies `openwrt-overlay/` over `openwrt/` on every run**.
   - If you edit files inside `openwrt/package/mfi/` without editing `openwrt-overlay/package/mfi/`, `./build.sh` will silently overwrite and destroy your edits!
   - Upstream OpenWrt build/tool diffs live in `openwrt-patches/openwrt-v25.12.6-mfi.patch`.
2. **Run `./pre-deploy-check.sh` BEFORE touching any hardware — zero exceptions.**
   - `./pre-deploy-check.sh` must finish with **`ALL PRE-DEPLOY CODE & IMAGE CHECKS PASSED (ZERO ERRORS)`** before you run `deploy.sh`, `scp`, `sysupgrade`, or `flash-mfi.py --send`.
3. **Preserve the `mfid` single-owner hardware architecture.**
   - **ONLY `/usr/sbin/mfid`** may open `/proc/power/*`, `/proc/analog/*`, or `/proc/gpio/*`. Concurrent SPI reads on the AR9331 corrupt PL7223 metering registers.
   - All readers (`mfi-ctl`, `mfi-api.cgi`, `mfi-mcalite`) MUST read the atomic tmpfs caches (`/var/run/mfi-cache.json`, `/var/run/mfi-cache.kv`, `/var/run/mfi-sys.kv`), and all writers MUST send commands via `/var/run/mfid.sock`.
   - Locked or over-current-tripped outlets (`/etc/mfi/outlet_lock.dat`) MUST always be refused (`err 409`) across every entry point (Web UI, REST API, cron, Ping Watchdog, boot defaults, and UniFi `setparam`/`relayctl`).
4. **Never preserve or glitch unintended relay states during deploy or UniFi sync.**
   - Always check relay states (`cat /proc/power/relay[1-8]`) before and after deployment (`audit-2026-12-17/deploy.sh` checks this automatically).
   - Never run `99-mfi-defaults` or overwrite `/etc/config/mfi` on an already-configured live strip!
   - Never flash reference firmware binaries (`US.mt7628_*.bin` or `e950-UP6-*.bin`) — those are MT7628/ESP32 reference files for protocol study only and will brick AR9331 hardware.
5. **Never commit secrets, device backups, or proprietary reference `.bin` files to Git.**
   - `backup-*/`, `audit-2026-12-17/backup/`, and `*.tar.gz` contain live Wi-Fi passwords, SSH host keys, and UniFi `authkey` secrets. Keep them gitignored (`chmod 600`).
   - Proprietary reference binaries (`/*.bin` such as `firmware.bin`, `US.mt7628_*.bin`, `e950-UP6-*.bin`) must stay gitignored; only verified clean-room GPL builds in `release/openwrt-*.bin` + `release/SHA256SUMS` belong in Git.

---

## 2. Mandatory Pre-Deploy Workflow

Before deploying **any** change to a physical mFi strip or socket:

```bash
# Step 1: Run all host static checks, -Werror + ASan/UBSan builds, and host unit tests
./pre-deploy-check.sh

# Step 2: Cross-compile MIPS packages / images & verify all 8 factory containers
./build.sh

# Step 3: Re-run pre-deploy check to confirm overlay sync & verify built release/*.bin images
./pre-deploy-check.sh
```

- **For userspace-only changes (`mfid`, `mfi-ctl`, `mfi-mcalite`, `mfi-netmgr`, `mfi-api.cgi`, `index.html`):**
  1. Copy only the 13 tracked runtime files from `openwrt/build_dir/target-mips_24kc_musl/mfi-tools-1.0.0/ipkg-mips_24kc/mfi-tools/` into `audit-2026-12-17/pinned/` (**never** copy `etc/config/mfi` or `lib/apk` into `pinned/`!) and update `audit-2026-12-17/pinned.md5`.
  2. Deploy atomically with automatic pre-deploy backup and relay-state verification:
     ```bash
     ./audit-2026-12-17/deploy.sh <device-ip>
     ```
  3. If testing `mfi-mcalite` protocol changes, run `python3 audit-2026-12-17/tests/fake_unifi_controller.py <device-ip> USPPDUP` (uses isolated `/tmp/mca-test.*` over an SSH tunnel without disturbing real adoption) before restarting the production UniFi agent.
- **For kernel (`kmod-mfi-*`), Device Tree (`.dts`/`.dtsi`), or `mtd` changes:**
  1. Download a config backup from **System → Backup** (or `sysupgrade -b /tmp/backup.tar.gz`) first.
  2. Upgrade an OpenWrt-running device using **`*-squashfs-sysupgrade.bin`** (NEVER pass `*-factory.bin` to `sysupgrade`, and NEVER pass `*-sysupgrade.bin` to U-Boot TFTP!).
  3. Test on an Ethernet-equipped `mPower Pro` (recoverable via TFTP) before ever flashing a Wi-Fi-only `mPower Mini` / `mPower 3-Port` / In-Wall unit.

---

## 3. Quick Emergency Recovery Cheat Sheet

Full details are in **[`docs/AI-HANDOVER.md` §5](docs/AI-HANDOVER.md#5-hardware-recovery-playbook-4-levels)** and **[`docs/FLASHING.md`](docs/FLASHING.md)**:

1. **Userspace regression (SSH still works):**
   ```bash
   ./audit-2026-12-17/deploy.sh <device-ip> --rollback
   ```
2. **Bad network / Wi-Fi / overlay config (device booted, LAN unreachable):**
   - Look for mDNS `http://mfi-<last6mac>.local/`, or unplug Ethernet to trigger the `mFi-Setup-XXXX` Wi-Fi AP (`http://10.10.10.10/`), or hold **Reset** for `> 5 s` while OpenWrt is booted to trigger `firstboot` factory reset.
3. **Device completely unreachable / bad flash / bootloop (Bare-Metal U-Boot TFTP Recovery — always works on Ethernet models):**
   - Turn off PC Wi-Fi if it uses `192.168.1.x/24`, plug Ethernet directly into the strip, set PC Ethernet IP to **`192.168.1.2/24`**, and run:
     ```bash
     python3 flash-mfi.py --model mpower-pro --send
     ```
   - Unplug strip AC power → hold **Reset** with a paperclip → plug AC power in → hold **~12–15 s** until LED alternates **Blue / Amber** → release. *(U-Boot recovery NEVER answers `ping 192.168.1.20`; `flash-mfi.py` detects UDP `:69` automatically.)*
   - **Wait 90–120 seconds without unplugging power** while NOR flash writes and reboots.
