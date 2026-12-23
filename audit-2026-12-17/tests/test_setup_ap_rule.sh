#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Truth table for the open setup network: ON only if no Wi-Fi is saved AND the LAN has no address.
# Runs mfi-netmgr on this PC with fake uci/ip/swconfig; nothing real is touched.
ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
if [ -d "${ROOT_DIR}/openwrt-overlay/package/mfi/mfi-tools/files" ]; then
	SCRIPT="${ROOT_DIR}/openwrt-overlay/package/mfi/mfi-tools/files/mfi-netmgr.sh"
else
	SCRIPT="${ROOT_DIR}/openwrt/package/mfi/mfi-tools/files/mfi-netmgr.sh"
fi
fails=0
t() { # name, ssid, sta_disabled, lan_ip, link, force, expected
	local d; d=$(mktemp -d); mkdir -p "$d/bin" "$d/run" "$d/net/br-lan" "$d/etc"
	echo 44:d9:e7:dc:0a:3f > "$d/net/br-lan/address"
	cat > "$d/bin/uci" <<X
#!/bin/sh
case "\$*" in
 *"show wireless"*) echo "wireless.default_radio0=wifi-iface";;
 *default_radio0.mode*) echo sta;; *default_radio0.ssid*) [ -n "$2" ] && echo "$2";;
 *default_radio0.disabled*) echo $3;; *lan.proto*) echo dhcp;; *) exit 1;; esac
X
	printf '#!/bin/sh\ncase "$*" in *"show dev br-lan"*) [ -n "%s" ] && echo "    inet %s/24 scope global";; esac\nexit 0\n' "$4" "$4" > "$d/bin/ip"
	printf '#!/bin/sh\necho "port:0 link:up"; echo "port:1 link:%s"\n' "$5" > "$d/bin/swconfig"
	for c in iw iwinfo hostapd dnsmasq logger wifi; do printf '#!/bin/sh\nexit 0\n' > "$d/bin/$c"; done
	chmod +x "$d"/bin/*; [ "$6" = 1 ] && touch "$d/run/mfi-setup-force"
	PATH="$d/bin:$PATH" MFI_RUN_DIR="$d/run" MFI_VAR_ETC="$d/etc" MFI_SYS_NET="$d/net" MFI_LED_DIR="$d/led" \
		MFI_GRACE_SEC=0 MFI_FAST_GRACE_SEC=0 MFI_ONCE=1 timeout 20 sh "$SCRIPT" >/dev/null 2>&1
	local got=off; [ -f "$d/run/mfi-setup-mode" ] && got=on
	[ "$got" = "$7" ] && echo "[PASS] $1 -> $got" || { echo "[FAIL] $1 -> $got, expected $7"; fails=$((fails+1)); }
	rm -rf "$d"
}
#  case                                         ssid disabled lan_ip         link force expect
t "no Wi-Fi saved, no cable"                    ""   0 ""             down 0 on
t "no Wi-Fi saved, cable but no DHCP"           ""   0 ""             up   0 on
t "no Wi-Fi saved, LAN has DHCP"                ""   0 192.168.14.166 up   0 off
t "Wi-Fi saved, no LAN address"                 Home 0 ""             down 0 off
t "Wi-Fi saved, cable but no DHCP"              Home 0 ""             up   0 off
t "Wi-Fi saved, LAN has DHCP"                   Home 0 192.168.14.166 up   0 off
t "Wi-Fi saved but switched off, no LAN"        Home 1 ""             down 0 off
t "only the 10.10.10.10 fallback on the LAN"    ""   0 10.10.10.10    up   0 on
t "leftover force file, Wi-Fi saved, LAN DHCP"  Home 0 192.168.14.166 up   1 off
exit $fails
