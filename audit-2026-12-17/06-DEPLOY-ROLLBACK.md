# 6. Install and roll back

## State of the strip now

- Address `192.168.14.177` (by DHCP on the cable; it was `.166` / `.167` before the flash).
- Firmware: `firmware/...sysupgrade.bin` (build of 2026-12-18 10:42), installed through the web API with settings kept.
- Address: `192.168.14.165`, and by name `http://mfi-dc0a3f.local/`.
- Settings: from `backup/strip-before-reset-tests.tar.gz`: UniFi agent on, `USPPDUP`, adopted, watchdog off,
  no root password. **No Wi-Fi saved** (see `05-NOT-FIXED-NOT-TESTED.md`). All eight outlets on.
- Images built before 2026-12-18 10:42 (including `firmware/as-flashed-15h14/` and `backup/release-12h02/`) lose all
  settings on a "keep settings" install. Do not use them for upgrades.

## Full flash (erases settings)

1. Unplug. Hold reset, plug in, keep holding 10-15 s. Cable connected; PC has an address in `192.168.1.x`.
2. `python3 tftp_flash.py firmware/openwrt-ath79-tiny-ubnt_mpower-pro-squashfs-factory.bin --send`
   The script refuses anything that is not an mPower Pro (US) factory image. It took 3 s here.
3. Do not unplug. The strip writes the image and restarts by itself (about 1-2 minutes).

Never flash `US.mt7628_7.2.123+16565.251002.1255.bin` (the real PDU Pro firmware, kept only as a
reference): it is for different hardware.

## Update the programs only (keeps settings, no flash)

```
./deploy.sh 192.168.14.177            # copies pinned/ to the device, restarts the three services
./deploy.sh 192.168.14.177 --rollback # puts back what the first run saved
```

The script prints the relay states before and after and warns if they differ.
It does not replace the kernel module; that needs the full image.

## Roll back

- To the image as published before this audit: flash
  `release/openwrt-25.12.6-ath79-tiny-ubnt_mpower-pro-squashfs-factory.bin` the same way.
- Source: `backup/repo-package-mfi-original/` is the package as found.
- Settings: `backup/device-as-found.tar.gz`, `backup/pre-deploy-192.168.14.166.tar.gz`,
  `backup/pre-flash-192.168.14.167.tar.gz` (this one contains the Wi-Fi password; file mode 600).
  Restore single files from them by hand; they come from different builds.

## Rebuild

```
cd openwrt && make package/mfi/mfi-tools/clean && make -j"$(nproc)"
python3 ../verify-firmware.py        # all 8 factory images must say PASS
```
