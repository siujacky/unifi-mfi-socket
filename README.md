# Ubiquiti mFi OpenWrt GPL Firmware (`MF.ar933x` Clean-Room Rewrite)

A 100% open-source (**GPL-2.0-or-later**) OpenWrt (`v25.12.6`, Linux 6.12, `ath79/tiny`) rewrite of Ubiquiti's discontinued proprietary mFi AR933x firmware (`MF.ar933x.v2.1.11`).

Every proprietary kernel module and userspace binary from `firmware.bin` has been replaced with mainline Linux / OpenWrt drivers and clean-room GPL-2.0-or-later drivers and tools.

## Proprietary-to-GPL Replacement Map

| Original `firmware.bin` Component | Original License | OpenWrt GPL Replacement |
| :--- | :--- | :--- |
| Linux 2.6.32.29 (vendor fork) | GPL-2.0 (EOL) | OpenWrt Linux 6.12 (`ath79/tiny`) |
| `umac.ko`, `ath_dev.ko`, `ath_hal.ko`, `ath_rate_atheros.ko`, `asf.ko` | Proprietary | Mainline `ath9k` (`kmod-ath9k`) |
| `athrs_gmac.ko` | Dual BSD/GPL | Mainline `ag71xx` |
| `ubnthal.ko` | Proprietary | Device Tree `nvmem-layout` (`art` @ `0x7f0000`, cal @ `+0x1000`) |
| `powerdev.ko` | Proprietary | `kmod-mfi-power` (`package/mfi/kmod-mfi-power`, GPL-2.0-or-later) |
| `analogdev.ko` | Proprietary | `kmod-mfi-analog` (`package/mfi/kmod-mfi-analog`, GPL-2.0-or-later) |
| `gpiodev.ko` | Proprietary | Mainline `gpio-leds` / `gpio-keys` + `kmod-mfi-gpio` (`package/mfi/kmod-mfi-gpio`, GPL-2.0-or-later) |
| `mcad`, `mca-ctrl`, `mca-cli`, `ubntbox`, `cgi`, `/usr/www/*` | Proprietary | OpenWrt (`uci`, `procd`, `netifd`, `uhttpd`) + `mfi-tools` (`mfi-ctl`, `mfid`, REST API, local Web UI) |

## Supported Hardware Profiles (All 10 `MF.ar933x` Models)

| OpenWrt Device Profile | Ubiquiti Board(s) | Board SysID | Hardware Summary |
| :--- | :--- | :--- | :--- |
| `ubnt_mpower-mini` | mPower Mini (US/EU) | `0xe641`, `0xe651` | 1× PL7223 SPI outlet (`CS=GPIO19`), LEDs 26/27, Reset 12 |
| `ubnt_mpower` | mPower 3-Port (US/EU) | `0xe643`, `0xe653` | 3× PL7223 via 74HC138 mux (`A0=11, A1=21, A2=18, ~E=19`, map `{3,2,1}`) |
| `ubnt_mpower-pro-eu` | mPower Pro EU 6-Port | `0xe656` | 6× PL7223 via 74HC138 mux (map `{5,3,1,6,4,2}`), Ethernet |
| `ubnt_mpower-pro` | mPower Pro US 8-Port | `0xe648` | 8× PL7223 via 74HC138 mux (map `{7,5,3,1,8,6,4,2}`), Ethernet |
| `ubnt_mfi-iwo2u` | mFi In-Wall Outlet | `0xe662` | 2× PL7223 latching relays (`CS1=GPIO18`, `CS2=GPIO19`) |
| `ubnt_mfi-iwd1u` | mFi In-Wall Dimmer | `0xe671` | PIC18F25K22 dimmer MCU on `i2c-gpio` (`SDA=18, SCL=19, addr=0x13`) |
| `ubnt_mport` | mPort (M2M) | `0xe622` | MCP3424 18-bit ADC (`SDA=22, SCL=23, addr=0x68`), 24-bit 74HC595 SR (`DATA=7, CLK=27, LATCH=26`), 5 digital inputs/counters (`18,19,20,21,16`) |
| `ubnt_mport-serial` | mPort Serial (M2S) | `0xe632` | RS232/RS485 GPIO transceiver (`14,15,16,18,19,20,26`), LEDs 0/1, Reset 13 |

## Building & Verifying

```bash
./build.sh
```

Built UBNT-format `*-factory.bin` and OpenWrt `*-sysupgrade.bin` images are written to:
`openwrt/bin/targets/ath79/tiny/`

## Local Control (No Ubiquiti Controller Required)

- **Web Dashboard:** `http://<device-ip>/`
- **REST API:**
  - `GET /cgi-bin/mfi-api` (also aliased at `/mfi/sensors.cgi`)
  - Every `POST` must carry the header `X-HTTP-Method-Override: POST` (cross-site request protection), e.g.
    `curl -H 'X-HTTP-Method-Override: POST' -X POST 'http://<device-ip>/cgi-bin/mfi-api?outlet=1&state=on'`
  - Replies are JSON with a real HTTP status: `200` done, `400` bad request, `403` missing header / other origin,
    `404` not on this board, `409` refused (locked, tripped, outlet off), `503` polling daemon not running.
  - A `GET` never touches the hardware: `mfid` polls every 2 s and publishes a KV store in RAM
    (`/var/run/mfi-cache.json`, `.kv`); `"stale": true` means the daemon stopped updating it.
  - `POST /cgi-bin/mfi-api?outlet=1&state=on`
  - `POST /cgi-bin/mfi-api?outlet=1&dimmer=75&mode=dimmer`
  - `POST /cgi-bin/mfi-api?mport_output=output11&volts=12`
  - `POST /cgi-bin/mfi-api?serial=RS485&termination=true`
- **CLI:**
  ```sh
  mfi-ctl status --json
  mfi-ctl set-outlet 1 on
  mfi-ctl set-dimmer 1 50 dimmer
  mfi-ctl set-output output11 12
  mfi-ctl set-serial RS485 true
  ```

## Flashing onto Ubiquiti mFi Hardware

All `*-factory.bin` images are packed with `mkfwimage -B XM -v MF.ar933x.v2.1.11-...` matching the stock Ubiquiti U-Boot 8 MB NOR flash map (`0x9f050000` `kernel` 1024 KB + `0x9f150000` `rootfs` 6528 KB, preserving `u-boot`, `u-boot-env`, `cfg`, and `EEPROM`/`art`):

1. Hold the reset button while powering on (keep holding ~10-15 s) to enter Ubiquiti U-Boot TFTP recovery (`192.168.1.20`). In recovery the device answers ARP and TFTP but **not ping**. Without a `tftp` client, `audit-2026-12-17/tftp_flash.py IMAGE --send` does the same.
2. Transfer the matching board's `openwrt-ath79-tiny-ubnt_<board>-squashfs-factory.bin` via TFTP binary mode:
   ```bash
   tftp 192.168.1.20 -m binary -c put openwrt-ath79-tiny-ubnt_mpower-pro-squashfs-factory.bin
   ```
3. Subsequent upgrades can use standard OpenWrt `sysupgrade` with `*-squashfs-sysupgrade.bin`.

## License

All newly written drivers, Device Trees, tools, scripts, and web assets in this repository are licensed under **GNU General Public License v2.0 or later (`GPL-2.0-or-later`)**.
