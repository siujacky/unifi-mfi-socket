# Easy Flashing & First-Time Setup Guide (Ubiquiti mFi → OpenWrt + UniFi)

This guide walks you step-by-step through flashing OpenWrt GPL firmware onto any **Ubiquiti mFi** power strip, smart plug, in-wall outlet/dimmer, or sensor hub, connecting it to your network, and (optionally) adopting it into a **UniFi Network Server**.

> **Safe by Design:** Flashing touches only the `kernel` and `rootfs` partitions. Your device's `u-boot` bootloader, `u-boot-env` MAC addresses, and factory `art` Wi-Fi radio calibration data are **never modified**, so Ethernet-equipped models can always be recovered via U-Boot TFTP.

---

## Step 1: Identify Your mFi Hardware & Firmware File

Every model has **two** ready-to-flash firmware files included in **[`release/`](../release/)** (with checksums in [`release/SHA256SUMS`](../release/SHA256SUMS), or rebuilt locally via `./build.sh` — no compilation needed to flash!):

- **`*-squashfs-factory.bin`** — Use **ONLY when flashing from stock Ubiquiti mFi firmware or U-Boot TFTP recovery** (first-time install).
- **`*-squashfs-sysupgrade.bin`** — Use **later when upgrading an already-flashed OpenWrt mFi device** via the Web UI (**System → Firmware**) or `sysupgrade`.

| Physical Device Name | Outlets / Ports | Ethernet Port? | `--model` Name (`flash-mfi.py`) | First-Time Flash Image (`*-factory.bin`) |
| :--- | :--- | :---: | :--- | :--- |
| **mPower Pro (US)** (`mFi-MPower-Pro`) | 8 metered AC outlets | **Yes** (RJ45) | `mpower-pro` | `...-ubnt_mpower-pro-squashfs-factory.bin` |
| **mPower Pro (EU)** (`mFi-MPower-Pro-EU`) | 6 metered AC outlets | **Yes** (RJ45) | `mpower-pro-eu` | `...-ubnt_mpower-pro-eu-squashfs-factory.bin` |
| **mPower 3-Port** (US / EU) | 3 metered AC outlets | No (Wi-Fi only) | `mpower` | `...-ubnt_mpower-squashfs-factory.bin` |
| **mPower Mini** (US / EU) | 1 metered AC outlet | No (Wi-Fi only) | `mpower-mini` | `...-ubnt_mpower-mini-squashfs-factory.bin` |
| **mFi-MPW In-Wall Outlet** | 2 AC outlets (top metered) | No (Wi-Fi only) | `mfi-iwo2u` | `...-ubnt_mfi-iwo2u-squashfs-factory.bin` |
| **mFi-LD In-Wall Dimmer** | 1 dimmer / switch | No (Wi-Fi only) | `mfi-iwd1u` | `...-ubnt_mfi-iwd1u-squashfs-factory.bin` |
| **mPort** (`M2M`) | 2× RJ45 + terminal block | **Yes** (RJ45) | `mport` | `...-ubnt_mport-squashfs-factory.bin` |
| **mPort Serial** (`M2S`) | RS232 / RS485 DB9 + TB | **Yes** (RJ45) | `mport-serial` | `...-ubnt_mport-serial-squashfs-factory.bin` |

Which flashing method should you use?
- **Have an Ethernet port (`mPower Pro` 8-Port / 6-Port, `mPort`, `mPort Serial`)?** → Use **Method A (`flash-mfi.py` TFTP Recovery)** below. It takes ~2 minutes, requires no stock password or old browser, and works even on bricked/forgotten devices.
- **Have a Wi-Fi-only model (`mPower Mini`, `mPower 3-Port`, `In-Wall Outlet`, `In-Wall Dimmer`)?** → Jump to **Method B (Flash Over Wi-Fi from Stock Firmware)**.

---

## Step 2A: Easy TFTP Recovery Flash (`mPower Pro` 8-Port / 6-Port, `mPort`, `mPort Serial`)

[`flash-mfi.py`](../flash-mfi.py) is a zero-dependency Python 3 flasher that works on **Linux, macOS, and Windows**. Before sending a single byte, it verifies that you picked a valid `MF.ar933x` `*-factory.bin` image (rejecting `*-sysupgrade.bin` mistakes and checking every partition offset and CRC32 checksum), then automatically detects the power strip entering recovery mode and streams the firmware.

### 1. Connect Ethernet & Set Your Computer's IP to `192.168.1.2`

1. **Important:** If your computer's Wi-Fi network also uses `192.168.1.x`, **turn Wi-Fi off temporarily** during the 2-minute flash so traffic to `192.168.1.20` goes out your Ethernet cable.
2. Plug an Ethernet cable directly between your computer (or a simple unmanaged switch) and the mFi device's **LAN / RJ45 port**. *(Note: on `mPort`, use the primary Ethernet LAN port, not Sensor Port 1/2.)*
3. Assign static IP **`192.168.1.2`** (subnet mask `255.255.255.0` / `/24`) to your computer's wired Ethernet adapter:

- **Linux** *(replace `eth0` with your adapter from `ip link`, e.g. `enp3s0`)*:
  ```bash
  sudo ip link set eth0 up
  sudo ip addr add 192.168.1.2/24 dev eth0
  ```
- **macOS** *(replace `en0` or `"USB 10/100/1000 LAN"` with your Ethernet service from `networksetup -listallnetworkservices`)*:
  ```bash
  sudo networksetup -setmanual "USB 10/100/1000 LAN" 192.168.1.2 255.255.255.0
  ```
- **Windows (Admin PowerShell or Command Prompt)**:
  ```powershell
  netsh interface ip set address name="Ethernet" static 192.168.1.2 255.255.255.0
  ```
  *(Or via Control Panel → Network Connections → right-click Ethernet → Properties → IPv4 → `192.168.1.2` / `255.255.255.0`.)*

### 2. Start `flash-mfi.py`

Run `flash-mfi.py` **before** powering on the strip so it is ready and waiting as soon as recovery mode starts:

```bash
# Auto-pick the built factory image by model name (e.g. mpower-pro or mpower-pro-eu):
python3 flash-mfi.py --model mpower-pro --send

# Or pass the path to any *-squashfs-factory.bin file directly:
python3 flash-mfi.py openwrt-25.12.6-ath79-tiny-ubnt_mpower-pro-squashfs-factory.bin --send
```
*(Run `python3 flash-mfi.py --list-models` to see all `--model` names, or omit `--send` to do a dry-run image integrity check.)*

### 3. Put the Power Strip into U-Boot Recovery Mode

1. **Unplug AC power** from the mFi power strip (leave the Ethernet cable plugged in).
2. Insert a paperclip into the recessed **Reset** pinhole and **hold the Reset button down**.
3. While continuing to hold **Reset**, **plug AC power back in**.
4. Keep holding **Reset** for **~12–15 seconds** until the status LED begins **flashing alternating Blue and Amber (Orange)**, then **release Reset**.
5. Within 1–2 seconds, `flash-mfi.py` connects to `192.168.1.20:69` and uploads the firmware in ~3–5 seconds:
   ```text
   Connected to mFi bootloader at 192.168.1.20:3941! Sending 11137 blocks ...
     Progress: [100%] 11137/11137 blocks

   [SUCCESS] Firmware uploaded in 3.4s!
   ```
6. **DO NOT UNPLUG POWER!** Wait **~90 seconds** while the power strip erases and writes NOR flash. Its LED will stop alternating, go dark briefly, and reboot automatically into OpenWrt.

### 4. Restore Your Computer's Network Adapter Back to DHCP

- **Linux:** `sudo ip addr del 192.168.1.2/24 dev eth0` *(and re-enable Wi-Fi if you turned it off)*
- **macOS:** `sudo networksetup -setdhcp "USB 10/100/1000 LAN"`
- **Windows:** `netsh interface ip set address name="Ethernet" dhcp`

<details>
<summary><b>Alternative: Manual <code>tftp</code> CLI (without Python)</b></summary>

If you prefer a standard OS `tftp` client, put the strip into alternating Blue/Amber LED recovery mode first, wait 3 seconds for Ethernet link up, and send the `*-squashfs-factory.bin` in **binary (`octet`)** mode:

- **Linux (`tftp-hpa`):**
  ```bash
  tftp 192.168.1.20 -m binary -c put openwrt-25.12.6-ath79-tiny-ubnt_mpower-pro-squashfs-factory.bin
  ```
- **macOS:**
  ```bash
  printf "binary\nput openwrt-25.12.6-ath79-tiny-ubnt_mpower-pro-squashfs-factory.bin\nquit\n" | tftp 192.168.1.20
  ```
- **Windows (`tftp.exe` optional feature):**
  ```powershell
  tftp -i 192.168.1.20 PUT openwrt-25.12.6-ath79-tiny-ubnt_mpower-pro-squashfs-factory.bin
  ```
</details>

---

## Step 2B: Flash Over Wi-Fi / LAN from Stock Ubiquiti Firmware (Wi-Fi-Only Models)

Wi-Fi-only devices (**mPower Mini**, **mPower 3-Port**, **In-Wall Outlet**, **In-Wall Dimmer**) have no external Ethernet jack. Because our `*-squashfs-factory.bin` images carry a stock-compatible `OPENMF.ar933x.v2.1.11-...` firmware container header and CRC32 partition table, Ubiquiti's stock firmware updater (`/sbin/fwupdate.real`) accepts and flashes them directly over Wi-Fi!

### 1. Connect to Stock Ubiquiti mFi

- **If your mFi plug/strip is already on your Wi-Fi:** Find its IP address in your router's DHCP table (default stock credentials are **`ubnt` / `ubnt`**, unless changed by an old mFi controller).
- **If you don't know its password or old Wi-Fi:**
  1. Plug the mFi socket/strip into wall power and wait ~45 seconds for it to finish booting stock firmware.
  2. Press and hold the **Reset** button (while running) for **~10 seconds** until the LED flashes rapidly, then release to factory-reset stock mFi.
  3. After rebooting (~45 seconds), connect your laptop to the open stock Ubiquiti setup Wi-Fi network (`mFi <MAC>`), where the device sits at **`192.168.2.20`** with default login **`ubnt`** / **`ubnt`**.

### 2. Flash `*-squashfs-factory.bin` Over SSH (Recommended) or Stock Web UI

**Option 1 — Via SSH (`scp` + `fwupdate.real`, avoids old TLS 1.0 browser blocks):**

Stock 2014 Ubiquiti Dropbear uses legacy `ssh-rsa` / `diffie-hellman-group1-sha1`, so pass the legacy flags below on modern macOS / Linux / Windows OpenSSH (password is `ubnt`):

```bash
MFI_IP="192.168.2.20"   # or your mFi device's current LAN Wi-Fi IP
IMAGE="openwrt-25.12.6-ath79-tiny-ubnt_mpower-mini-squashfs-factory.bin"   # match your exact model!

SSH_OPTS="-oHostKeyAlgorithms=+ssh-rsa -oPubkeyAcceptedAlgorithms=+ssh-rsa -oKexAlgorithms=+diffie-hellman-group1-sha1"

# 1. Copy the factory image into RAM (/tmp/fwupdate.bin):
scp -O $SSH_OPTS "$IMAGE" "ubnt@${MFI_IP}:/tmp/fwupdate.bin"

# 2. Validate & flash to NOR flash (device reboots automatically when finished):
ssh $SSH_OPTS "ubnt@${MFI_IP}" "/sbin/fwupdate.real -m"
```
Wait **~90 seconds** without unplugging power while the socket flashes and reboots into OpenWrt!

**Option 2 — Via Stock Ubiquiti Web UI:**
1. Browse to `https://<mfi-ip>/` (or `http://192.168.2.20/`) and sign in (`ubnt` / `ubnt`). *(Note: stock `v2.1.11` uses self-signed TLS 1.0; if Chrome/Safari blocks TLS 1.0, use Option 1 over SSH above.)*
2. Open the **System** tab → **Upload Firmware** → choose the matching **`*-squashfs-factory.bin`** → click **Update** → confirm and wait ~90 seconds.

---

## Step 3: First Boot & Connecting to Your Network

Once OpenWrt finishes its first boot (~60–90 seconds):

### Case 1: Plugged into Your Router via Ethernet (`mPower Pro` / `mPort`)
1. Plug the mFi power strip's Ethernet port into your LAN router or switch.
2. It automatically obtains an IP via DHCP and announces itself over mDNS using the last 6 hex characters of its MAC address:
   - Open **`http://mfi-<last6mac>.local/`** in your browser *(for example, if the label MAC is `44:D9:E7:DC:0A:3F`, open `http://mfi-dc0a3f.local/`)*, **or** look up `mfi-xxxxxx` in your router / UniFi client list and browse to `http://<device-ip>/`.

### Case 2: Wi-Fi Setup Mode (No Ethernet Cable Connected)
1. Whenever no Wi-Fi network is saved **and** no wired DHCP lease is active, the device automatically starts an open setup access point named **`mFi-Setup-XXXX`** (where `XXXX` is the last 4 digits of its MAC).
2. Connect your phone or laptop to **`mFi-Setup-XXXX`**.
3. A setup page pops up automatically — or open **`http://10.10.10.10/`** in your browser.
4. Go to the **Network** tab → click **Scan** → pick your **2.4 GHz Wi-Fi** network, enter your Wi-Fi password, and click **Save & Apply**.
5. As soon as the strip connects to your Wi-Fi, **`mFi-Setup-XXXX` turns off automatically**, and you can access the dashboard on your home LAN at **`http://mfi-<last6mac>.local/`** (or its new Wi-Fi IP).

### Set Your Admin Password
On first visit to the Web UI, open **System → Admin Password** to set a password. This sets the Linux `root` password for SSH (`ssh root@<device-ip>`) and lets you optionally require password login for the local Web UI.

---

## Step 4: Adopt into UniFi Network Server (Optional)

Your mFi strip works completely standalone via its local Web UI, schedules, ping watchdog, and REST API — or you can adopt it directly into **UniFi Network Server** (tested on **UniFi Network 11.x**):

1. Open the mFi Web UI (`http://<device-ip>/`) and select the **UniFi** tab.
2. Toggle **Enable UniFi Agent** ON.
3. Enter your **Controller Inform URL**:
   ```text
   http://<your-unifi-controller-ip>:8080/inform
   ```
   *(For example, `http://192.168.1.1:8080/inform` for a Cloud Gateway / UDM.)*
4. Choose the **Emulated UniFi SmartPower Model**:
   - **`USPPDUP` *(Recommended for Power Strips & Metered Outlets)*** — Emulates **USP PDU Pro**. UniFi displays live **Voltage (V), Current (A), Active Power (W), Power Factor, and Total Watts**!
     - **Port numbering in UniFi:** Because `USP-PDU-Pro` has 4 USB ports (`1–4`) followed by 16 AC outlets (`5–20`), your physical mFi outlets **`1..N` appear as Outlets `5..(4+N)`** in UniFi (e.g., physical outlets **`1–8` map to UniFi Outlets `5–12`** on an 8-port mPower Pro). Unpopulated ports (`1–4` and `(5+N)..20`) are automatically marked disabled.
   - **`UP6`** — Emulates **UniFi SmartPower Strip** (`1..6` mapped 1:1; clean 6-outlet graphic, no per-port wattage in UniFi UI; 8-port strips can mirror an outlet onto port 8 via `follow8`).
   - **`UP1`** — Emulates **UniFi SmartPower Plug** (single socket on/off + modem auto-power-cycle for `mPower Mini`).
5. Click **Save & Restart**.
6. Open **UniFi Network → UniFi Devices**, locate the new SmartPower device marked **Ready to Adopt**, and click **Adopt**!

> **Note on `"Getting Ready"` in UniFi:** When you toggle an outlet in UniFi, UniFi pushes a full `setparam` configuration update (`cfgversion`) and briefly shows **`Getting Ready`** for ~1–5 seconds until the strip confirms the new `cfgversion` on its next inform cycle, then returns to **Online**.

---

## Step 5: Easy 1-Click Future Upgrades (Keep All Settings)

Once running OpenWrt, you never need TFTP or paperclips again:

1. Open `http://<device-ip>/` → **System** tab → **Firmware Upgrade**.
2. Choose the **`*-squashfs-sysupgrade.bin`** file for your model *(NOT `*-factory.bin`)*.
3. Leave **Keep Current Settings** checked (preserves Wi-Fi credentials, outlet names, boot states, locks, cron schedules, and UniFi adoption keys).
4. Click **Upload & Verify**, check the displayed SHA-256 hash, and click **Flash Firmware**. The device reboots onto the new build in ~60 seconds.

*(Or via SSH: `scp -O openwrt-*-sysupgrade.bin root@<device-ip>:/tmp/fw.bin && ssh root@<device-ip> "sysupgrade -v /tmp/fw.bin"`.)*

---

## Troubleshooting

| Symptom | Cause & Quick Fix |
| :--- | :--- |
| **`ping 192.168.1.20` gets 100% packet loss in recovery mode** | **Normal!** Ubiquiti's U-Boot bootloader answers ARP and UDP port `69` (TFTP) only — it **does not implement ICMP ping**. Run `python3 flash-mfi.py --model <model> --send` instead of pinging. |
| **`flash-mfi.py` times out waiting for `192.168.1.20:69`** | 1. Turn **off Wi-Fi** on your PC temporarily if your home Wi-Fi also uses `192.168.1.x`.<br>2. Confirm your wired adapter actually has IP `192.168.1.2/24` and link is UP.<br>3. Hold **Reset** while plugging AC power in and keep holding **~12–15 s** until the LED alternates **Blue / Amber**. |
| **`flash-mfi.py` says `is an OpenWrt sysupgrade image`** | You selected `*-squashfs-sysupgrade.bin`. Use **`*-squashfs-factory.bin`** for first-time TFTP / stock flashing. |
| **Don't see `mFi-Setup-XXXX` Wi-Fi after flashing** | Wait a full 90 seconds after upload; if an Ethernet cable is plugged into a router with DHCP, `mfi-netmgr` intentionally keeps the setup AP **off** because the device is already online on your wired LAN (`http://mfi-<last6mac>.local/`). |
| **Switched UniFi model (`UP6` ↔ `USPPDUP`) and UniFi looks odd** | In UniFi Network, click the device → **Settings → Remove / Forget** first, switch the model in the mFi Web UI (**UniFi** tab), and click **Adopt** again so UniFi rebuilds the outlet table cleanly. |
