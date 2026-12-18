#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Dynamic 10.10.10.10 fallback IP & isolated ESP32-style Wi-Fi AP Setup Mode manager
# for Ubiquiti mFi OpenWrt GPL firmware (AR9331 32 MiB RAM optimized).
#
# Architecture:
#  - ZERO UCI flash writes when entering or exiting Setup Mode (100% tmpfs ephemeral state!)
#  - Normal Mode (LAN or WWAN has a real IPv4 address, or Static LAN with Ethernet link up):
#      * 10.10.10.10/24 is REMOVED from br-lan (zero home-router IP collisions)
#      * Setup AP and captive dnsmasq are OFF
#  - Wired Fallback (Ethernet physical port 1..4 UP, no DHCP/static IP after grace):
#      * Assigns passive 10.10.10.10/24 on br-lan (NO DHCP/DNS server on br-lan — zero rogue LAN DHCP!)
#  - ESP32-Style AP Setup Mode (ONLY when BOTH hold, there is no override):
#        1. no Wi-Fi network is saved (a saved but disabled one counts as saved)
#        2. no DHCP or static address on the LAN
#      * Pauses wpad (~7 MiB RAM freed!) & stock dnsmasq
#      * Pre-scans nearby 2.4 GHz Wi-Fi on a clean temporary STA VIF -> /var/run/mfi-wifi-scan.json
#      * Creates isolated non-bridged phy0-ap0 (NEVER bridged to br-lan; firewall forward=REJECT)
#      * Runs lightweight standalone hostapd ("mFi-Setup-XXXX", Ch 6, open) + captive dnsmasq strictly on phy0-ap0
#      * Uses 10.10.10.10/24 (or 10.10.20.10/24 if br-lan holds passive wired fallback — zero duplicate routes!)
#      * Pulses amber status LED (honoring Locate and Stealth modes)
#  - Configured Wi-Fi STA Resilience:
#      * Never auto-opens an unauthenticated AP if a Wi-Fi STA SSID is already saved (prevents deauth->open AP).

PATH="${PATH:-/usr/sbin:/usr/bin:/sbin:/bin}:/usr/sbin:/usr/bin:/sbin:/bin"

FALLBACK_IP="${MFI_FALLBACK_IP:-10.10.10.10}"
FALLBACK_CIDR="${FALLBACK_IP}/24"
FALLBACK_BRD="${MFI_FALLBACK_BRD:-10.10.10.255}"
ALT_SETUP_IP="${MFI_ALT_SETUP_IP:-10.10.20.10}"

RUN_DIR="${MFI_RUN_DIR:-/var/run}"
VAR_ETC="${MFI_VAR_ETC:-/var/etc}"
SYS_NET="${MFI_SYS_NET:-/sys/class/net}"
LED_DIR="${MFI_LED_DIR:-/sys/class/leds}"
UCI_LOCK="${MFI_UCI_LOCK:-${RUN_DIR}/mfi-uci.lock}"

PID_FILE="${RUN_DIR}/mfi-netmgr.pid"
SETUP_FLAG="${RUN_DIR}/mfi-setup-mode"
EXIT_FLAG="${RUN_DIR}/mfi-setup-exit"
LOCATE_FLAG="${RUN_DIR}/mfi-locate"
SCAN_CACHE="${RUN_DIR}/mfi-wifi-scan.json"

HOSTAPD_CONF="${RUN_DIR}/mfi-setup-hostapd.conf"
HOSTAPD_PID="${RUN_DIR}/mfi-setup-hostapd.pid"
DNSMASQ_CONF="${VAR_ETC}/mfi-setup-dnsmasq.conf"
DNSMASQ_PID="${RUN_DIR}/mfi-setup-dnsmasq.pid"
DNSMASQ_LEASE="${RUN_DIR}/mfi-setup-dnsmasq.leases"

GRACE_SEC="${MFI_GRACE_SEC:-30}"
FAST_GRACE_SEC="${MFI_FAST_GRACE_SEC:-5}"
POLL_SEC="${MFI_POLL_SEC:-5}"
FW_BUSY_MAX_SEC="${MFI_FW_BUSY_MAX_SEC:-960}"
RUN_ONCE="${MFI_ONCE:-0}"

IN_SETUP=0
WIRED_FALLBACK=0
ACTIVE_SETUP_IP="$FALLBACK_IP"
NO_IP_SINCE=0
BUSY_SINCE=0
WAKE=0
SLEEP_PID=""

log_msg() {
	if command -v logger >/dev/null 2>&1; then
		logger -t mfi-netmgr "$1" 2>/dev/null || true
	fi
}

now_sec() {
	local t=""
	if [ -r /proc/uptime ]; then
		t="$(awk '{print int($1)}' /proc/uptime 2>/dev/null || true)"
	fi
	[ -n "$t" ] || t="$(date +%s 2>/dev/null || echo 0)"
	printf '%s' "${t:-0}"
}

with_uci_lock() {
	mkdir -p "$(dirname "$UCI_LOCK")"
	if command -v flock >/dev/null 2>&1; then
		(
			flock 9
			"$@"
		) 9>"$UCI_LOCK"
	else
		"$@"
	fi
}

fw_upload_busy() {
	if [ -f /tmp/fw.uploading ] || [ -f /tmp/firmware.bin ]; then
		local now
		now="$(now_sec)"
		[ "$BUSY_SINCE" -eq 0 ] && BUSY_SINCE="$now"
		[ $(( now - BUSY_SINCE )) -lt "$FW_BUSY_MAX_SEC" ] && return 0
		return 1
	fi
	BUSY_SINCE=0
	return 1
}

get_setup_ssid() {
	local mac="" suf="" p
	for p in "${SYS_NET}/br-lan/address" "${SYS_NET}/eth0/address" /sys/class/ieee80211/phy0/macaddress; do
		if [ -r "$p" ]; then
			mac="$(cat "$p" 2>/dev/null | tr -d ':\r\n' | tr 'a-f' 'A-F')"
			[ "${#mac}" -ge 4 ] && break
		fi
	done
	if [ "${#mac}" -ge 4 ]; then
		suf="$(printf '%s' "$mac" | awk '{print substr($0, length($0)-3)}')"
	else
		suf="0000"
	fi
	printf 'mFi-Setup-%s' "$suf"
}

find_sta_section() {
	local sec
	sec="$(uci -q show wireless 2>/dev/null | sed -n 's/^wireless\.\([^.=]*\)=wifi-iface$/\1/p' | grep -vx 'mfi_setup' | head -n1)"
	printf '%s' "${sec:-default_radio0}"
}

_sanitize_stock_openwrt_ap_locked() {
	local sec mode ssid dis
	sec="$(find_sta_section)"
	mode="$(uci -q get "wireless.${sec}.mode" 2>/dev/null || true)"
	ssid="$(uci -q get "wireless.${sec}.ssid" 2>/dev/null || true)"
	dis="$(uci -q get "wireless.${sec}.disabled" 2>/dev/null || echo 0)"
	if [ "$mode" = "ap" ] && [ "$ssid" = "OpenWrt" ] && [ "$dis" != "1" ]; then
		uci -q set "wireless.${sec}.disabled=1"
		uci -q set "wireless.radio0.disabled=0"
		uci -q commit wireless
	fi
	# Clean any legacy wireless.mfi_setup left from older builds
	if uci -q get wireless.mfi_setup >/dev/null 2>&1; then
		uci -q delete wireless.mfi_setup
		uci -q commit wireless
	fi
}

sanitize_stock_openwrt_ap() {
	with_uci_lock _sanitize_stock_openwrt_ap_locked
}

has_saved_sta() {
	# Also true when the user switched that Wi-Fi off: that is a choice, not a missing setting
	local sec
	sec="$(find_sta_section)"
	[ "$(uci -q get "wireless.${sec}.mode" 2>/dev/null)" = "sta" ] && \
		[ -n "$(uci -q get "wireless.${sec}.ssid" 2>/dev/null)" ]
}

eth_link_up() {
	local out
	if command -v swconfig >/dev/null 2>&1; then
		out="$(swconfig dev switch0 show 2>/dev/null || true)"
		if [ -n "$out" ]; then
			# Ignore internal CPU port:0 (always link:up); check physical RJ45 ports 1..N
			printf '%s\n' "$out" | grep -Eq 'port:[1-9][0-9]* link:up' && return 0
			return 1
		fi
	fi
	if [ -r "${SYS_NET}/eth0/carrier" ] && [ "$(cat "${SYS_NET}/eth0/carrier" 2>/dev/null)" = "1" ]; then
		return 0
	fi
	return 1
}

has_real_ip() {
	local dev ips addr
	# 1. Check Wi-Fi STA interface first (independent of Ethernet cable state)
	for dev in phy0-sta0 wlan0; do
		[ -d "${SYS_NET}/${dev}" ] || continue
		ips="$(ip -4 addr show dev "$dev" 2>/dev/null | awk '/inet /{sub(/\/.*/, "", $2); print $2}')"
		for addr in $ips; do
			case "$addr" in
				""|"$FALLBACK_IP"|"$ALT_SETUP_IP"|127.*|169.254.*) ;;
				*) return 0 ;;
			esac
		done
	done

	# 2. Count wired br-lan (DHCP or explicit static) ONLY when physical Ethernet link is UP
	if eth_link_up; then
		if [ "$(uci -q get network.lan.proto 2>/dev/null || true)" = "static" ] && \
		   [ -n "$(uci -q get network.lan.ipaddr 2>/dev/null || true)" ]; then
			return 0
		fi
		if [ -d "${SYS_NET}/br-lan" ]; then
			ips="$(ip -4 addr show dev br-lan 2>/dev/null | awk '/inet /{sub(/\/.*/, "", $2); print $2}')"
			for addr in $ips; do
				case "$addr" in
					""|"$FALLBACK_IP"|"$ALT_SETUP_IP"|127.*|169.254.*) ;;
					*) return 0 ;;
				esac
			done
		fi
	fi
	return 1
}

set_setup_led() {
	local on="$1" led_en
	[ -f "$LOCATE_FLAG" ] && return 0
	led_en="$(uci -q get mfi.general.led_enabled 2>/dev/null || echo 1)"
	if [ "$on" = "1" ]; then
		[ "$led_en" = "0" ] && return 0
		[ -w "${LED_DIR}/blue:status/trigger" ] && printf 'none\n' > "${LED_DIR}/blue:status/trigger" 2>/dev/null || true
		[ -w "${LED_DIR}/blue:status/brightness" ] && printf '0\n' > "${LED_DIR}/blue:status/brightness" 2>/dev/null || true
		[ -w "${LED_DIR}/amber:status/trigger" ] && printf 'timer\n' > "${LED_DIR}/amber:status/trigger" 2>/dev/null || true
		[ -w "${LED_DIR}/amber:status/delay_on" ] && printf '600\n' > "${LED_DIR}/amber:status/delay_on" 2>/dev/null || true
		[ -w "${LED_DIR}/amber:status/delay_off" ] && printf '600\n' > "${LED_DIR}/amber:status/delay_off" 2>/dev/null || true
	else
		[ -w "${LED_DIR}/amber:status/trigger" ] && printf 'none\n' > "${LED_DIR}/amber:status/trigger" 2>/dev/null || true
		[ -w "${LED_DIR}/amber:status/brightness" ] && printf '0\n' > "${LED_DIR}/amber:status/brightness" 2>/dev/null || true
		[ -w "${LED_DIR}/blue:status/trigger" ] && printf 'none\n' > "${LED_DIR}/blue:status/trigger" 2>/dev/null || true
		[ -w "${LED_DIR}/blue:status/brightness" ] && printf '%s\n' "$([ "$led_en" = "0" ] && echo 0 || echo 1)" > "${LED_DIR}/blue:status/brightness" 2>/dev/null || true
	fi
}

pid_matches_tag() {
	local pid="$1" tag="$2"
	case "$pid" in ''|*[!0-9]*) return 1 ;; esac
	kill -0 "$pid" 2>/dev/null || return 1
	if [ -r "/proc/${pid}/cmdline" ]; then
		tr '\000' ' ' < "/proc/${pid}/cmdline" 2>/dev/null | grep -Fq "$tag" || return 1
	fi
	return 0
}

stop_tagged_pidfile() {
	local pf="$1" tag="$2" pid
	if [ -f "$pf" ]; then
		pid="$(cat "$pf" 2>/dev/null || true)"
		if pid_matches_tag "$pid" "$tag"; then
			kill "$pid" 2>/dev/null || true
			sleep 1
			pid_matches_tag "$pid" "$tag" && kill -9 "$pid" 2>/dev/null || true
		fi
		rm -f "$pf"
	fi
}

prescan_wifi() {
	# Scan nearby 2.4 GHz APs on a clean temporary STA VIF BEFORE starting hostapd
	# (avoids AR9331 ath9k AP-mode scan stalls and keeps phone sessions rock-steady).
	command -v iw >/dev/null 2>&1 || return 0
	command -v iwinfo >/dev/null 2>&1 || return 0
	iw dev phy0-scan del 2>/dev/null || true
	if iw phy phy0 interface add phy0-scan type managed 2>/dev/null; then
		ip link set dev phy0-scan up 2>/dev/null || true
		iwinfo phy0-scan scan 2>/dev/null | awk '
		function esc(s,   r, i, c) {
			r = ""
			for (i = 1; i <= length(s); i++) {
				c = substr(s, i, 1)
				if (c == "\\" || c == "\"") r = r "\\" c
				else if (c >= " ") r = r c
				else r = r " "
			}
			return r
		}
		function emit() {
			if (bssid != "" && ssid != "") {
				if (cnt > 0) printf ","
				printf "{\"ssid\":\"%s\",\"bssid\":\"%s\",\"channel\":%d,\"signal\":%d,\"encryption\":\"%s\"}", esc(ssid), esc(bssid), chan+0, sig+0, esc(enc)
				cnt++
			}
		}
		BEGIN { printf "{\"networks\":[" }
		/Cell [0-9]+ - Address:/ { emit(); bssid=$NF; ssid=""; chan=0; sig=-100; enc="none"; next }
		/ESSID:/ { s = $0; sub(/^.*ESSID: */, "", s); gsub(/^"|"$/, "", s); if (s != "unknown") ssid = s; next }
		/Channel:/ { if (match($0, /Channel: [0-9]+/)) chan = substr($0, RSTART+9, RLENGTH-9); next }
		/Signal:/ { if (match($0, /Signal: -?[0-9]+/)) sig = substr($0, RSTART+8, RLENGTH-8); next }
		/Encryption:/ { e = $0; sub(/^.*Encryption: */, "", e); enc = e; next }
		END { emit(); printf "]}\n" }' > "${SCAN_CACHE}.tmp" 2>/dev/null || true
		[ -s "${SCAN_CACHE}.tmp" ] && mv "${SCAN_CACHE}.tmp" "$SCAN_CACHE" || rm -f "${SCAN_CACHE}.tmp"
		ip link set dev phy0-scan down 2>/dev/null || true
		iw dev phy0-scan del 2>/dev/null || true
	fi
}

stop_setup_hostapd() {
	stop_tagged_pidfile "$HOSTAPD_PID" "mfi-setup-hostapd.conf"
	rm -f "$HOSTAPD_CONF"
	if [ -d "${SYS_NET}/phy0-ap0" ]; then
		ip link set dev phy0-ap0 down 2>/dev/null || true
	fi
	command -v iw >/dev/null 2>&1 && iw dev phy0-ap0 del 2>/dev/null || true
}

start_setup_hostapd() {
	local ssid="$1" ip="$2" prefix="${2%.*}" cc
	stop_setup_hostapd
	mkdir -p "$RUN_DIR"

	cc="$(uci -q get wireless.radio0.country 2>/dev/null || echo US)"
	case "$cc" in [A-Z][A-Z]) ;; *) cc="US" ;; esac

	# Create isolated non-bridged AP VIF directly (NEVER bridged to br-lan!)
	if command -v iw >/dev/null 2>&1; then
		iw dev phy0-sta0 del 2>/dev/null || true
		iw dev phy0-ap0 del 2>/dev/null || true
		iw phy phy0 interface add phy0-ap0 type __ap 2>/dev/null || log_msg "iw add phy0-ap0 failed"
	fi

	cat > "$HOSTAPD_CONF" <<EOF
driver=nl80211
interface=phy0-ap0
country_code=${cc}
hw_mode=g
channel=6
ieee80211n=1
wmm_enabled=1
beacon_int=100
dtim_period=2
ssid=${ssid}
ignore_broadcast_ssid=0
wpa=0
EOF
	if command -v hostapd >/dev/null 2>&1; then
		hostapd "$HOSTAPD_CONF" </dev/null >/dev/null 2>&1 &
		printf '%s\n' "$!" > "$HOSTAPD_PID"
		sleep 1
	fi

	if [ -d "${SYS_NET}/phy0-ap0" ]; then
		ip link set dev phy0-ap0 up 2>/dev/null || true
		ip addr replace "${ip}/24" brd "${prefix}.255" dev phy0-ap0 2>/dev/null || true
	fi
}

stop_setup_dnsmasq() {
	stop_tagged_pidfile "$DNSMASQ_PID" "mfi-setup-dnsmasq.conf"
	rm -f "$DNSMASQ_CONF" "$DNSMASQ_LEASE"
}

start_setup_dnsmasq() {
	local ip="$1" prefix="${1%.*}"
	stop_setup_dnsmasq
	mkdir -p "$VAR_ETC" "$RUN_DIR"

	# Strictly bind ONLY to isolated Wi-Fi Setup AP (phy0-ap0), NEVER br-lan wired Ethernet!
	cat > "$DNSMASQ_CONF" <<EOF
interface=phy0-ap0
except-interface=lo
bind-dynamic
dhcp-authoritative
dhcp-range=${prefix}.100,${prefix}.150,255.255.255.0,2m
dhcp-option=3,${ip}
dhcp-option=6,${ip}
dhcp-leasefile=${DNSMASQ_LEASE}
address=/#/${ip}
no-resolv
no-hosts
pid-file=${DNSMASQ_PID}
EOF
	if command -v dnsmasq >/dev/null 2>&1; then
		dnsmasq -C "$DNSMASQ_CONF" >/dev/null 2>&1 || log_msg "Failed to start captive dnsmasq"
	fi
}

ensure_wired_fallback_ip() {
	[ -d "${SYS_NET}/br-lan" ] || return 0
	ip link set dev br-lan up 2>/dev/null || true
	if ! ip -4 addr show dev br-lan 2>/dev/null | grep -q "inet ${FALLBACK_IP}/"; then
		ip addr replace "$FALLBACK_CIDR" brd "$FALLBACK_BRD" dev br-lan 2>/dev/null || true
	fi
	WIRED_FALLBACK=1
}

remove_wired_fallback_ip() {
	[ -d "${SYS_NET}/br-lan" ] || return 0
	# Never strip 10.10.10.10 if user explicitly configured it as static LAN IP
	if [ "$(uci -q get network.lan.proto 2>/dev/null || true)" = "static" ] && \
	   [ "$(uci -q get network.lan.ipaddr 2>/dev/null || true)" = "$FALLBACK_IP" ]; then
		WIRED_FALLBACK=0
		return 0
	fi
	if ip -4 addr show dev br-lan 2>/dev/null | grep -q "inet ${FALLBACK_IP}/"; then
		ip addr del "$FALLBACK_CIDR" dev br-lan 2>/dev/null || true
	fi
	WIRED_FALLBACK=0
}

enter_setup_mode() {
	local ssid ts setup_ip
	ssid="$(get_setup_ssid)"
	ts="$(date +%s 2>/dev/null || now_sec)"

	# Avoid duplicate 10.10.10.0/24 subnet routes if br-lan holds passive wired fallback
	if [ "$WIRED_FALLBACK" -eq 1 ]; then
		setup_ip="$ALT_SETUP_IP"
	else
		setup_ip="$FALLBACK_IP"
	fi
	ACTIVE_SETUP_IP="$setup_ip"

	log_msg "Entering isolated AP Setup Mode: SSID=${ssid}, IP=${setup_ip} (wired_fallback=${WIRED_FALLBACK})"

	# Cleanly scan nearby Wi-Fi BEFORE stopping wpad if phy0-sta0 is already up;
	# otherwise stop wpad first, ensure phy0 has no lingering VIFs, then scan cleanly.
	if [ -d "${SYS_NET}/phy0-sta0" ] && command -v iwinfo >/dev/null 2>&1; then
		iwinfo phy0-sta0 scan 2>/dev/null | awk '
		function esc(s,   r, i, c) {
			r = ""
			for (i = 1; i <= length(s); i++) {
				c = substr(s, i, 1)
				if (c == "\\" || c == "\"") r = r "\\" c
				else if (c >= " ") r = r c
				else r = r " "
			}
			return r
		}
		function emit() {
			if (bssid != "" && ssid != "") {
				if (cnt > 0) printf ","
				printf "{\"ssid\":\"%s\",\"bssid\":\"%s\",\"channel\":%d,\"signal\":%d,\"encryption\":\"%s\"}", esc(ssid), esc(bssid), chan+0, sig+0, esc(enc)
				cnt++
			}
		}
		BEGIN { printf "{\"networks\":[" }
		/Cell [0-9]+ - Address:/ { emit(); bssid=$NF; ssid=""; chan=0; sig=-100; enc="none"; next }
		/ESSID:/ { s = $0; sub(/^.*ESSID: */, "", s); gsub(/^"|"$/, "", s); if (s != "unknown") ssid = s; next }
		/Channel:/ { if (match($0, /Channel: [0-9]+/)) chan = substr($0, RSTART+9, RLENGTH-9); next }
		/Signal:/ { if (match($0, /Signal: -?[0-9]+/)) sig = substr($0, RSTART+8, RLENGTH-8); next }
		/Encryption:/ { e = $0; sub(/^.*Encryption: */, "", e); enc = e; next }
		END { emit(); printf "]}\n" }' > "${SCAN_CACHE}.tmp" 2>/dev/null || true
		[ -s "${SCAN_CACHE}.tmp" ] && mv "${SCAN_CACHE}.tmp" "$SCAN_CACHE" || rm -f "${SCAN_CACHE}.tmp"
	fi

	# Tell netifd to release radio0 first so wifi-scripts never tears down our standalone phy0-ap0!
	command -v wifi >/dev/null 2>&1 && wifi down radio0 >/dev/null 2>&1 || true
	# Pause wpad (~7 MiB RAM freed!) & stock dnsmasq (frees port 53) cleanly
	[ -x /etc/init.d/wpad ] && /etc/init.d/wpad stop >/dev/null 2>&1 || true
	[ -x /etc/init.d/dnsmasq ] && /etc/init.d/dnsmasq stop >/dev/null 2>&1 || true
	if command -v iw >/dev/null 2>&1; then
		sleep 2
		iw dev phy0-sta0 del 2>/dev/null || true
		iw dev phy0-ap0 del 2>/dev/null || true
		iw dev phy0-scan del 2>/dev/null || true
	fi

	# If we didn't have phy0-sta0 (factory default), run clean pre-scan on idle phy0 now
	if [ ! -s "$SCAN_CACHE" ]; then
		prescan_wifi
	fi

	mkdir -p "$RUN_DIR"
	printf '{"active":true,"ssid":"%s","ip":"%s","since":%s}\n' "$ssid" "$setup_ip" "$ts" > "${SETUP_FLAG}.tmp"
	mv "${SETUP_FLAG}.tmp" "$SETUP_FLAG"

	start_setup_hostapd "$ssid" "$setup_ip"
	start_setup_dnsmasq "$setup_ip"
	set_setup_led 1

	IN_SETUP=1
}

exit_setup_mode() {
	local reason="${1:-ip_acquired}"
	log_msg "Exiting AP Setup Mode (${reason})"

	rm -f "$SETUP_FLAG" "$SCAN_CACHE"
	stop_setup_dnsmasq
	stop_setup_hostapd

	# Restore stock dnsmasq (local DNS forwarder only; dhcp.lan.ignore=1)
	if [ -x /etc/init.d/dnsmasq ] && /etc/init.d/dnsmasq enabled >/dev/null 2>&1; then
		/etc/init.d/dnsmasq start >/dev/null 2>&1 || true
	fi

	# Restore wpad & Wi-Fi STA if enabled
	if [ -x /etc/init.d/wpad ] && /etc/init.d/wpad enabled >/dev/null 2>&1; then
		/etc/init.d/wpad start >/dev/null 2>&1 || true
		if has_saved_sta; then
			command -v wifi >/dev/null 2>&1 && wifi up radio0 >/dev/null 2>&1 || true
		fi
	fi

	set_setup_led 0
	IN_SETUP=0
}

check_setup_health() {
	local prefix="${ACTIVE_SETUP_IP%.*}"
	# Verify standalone hostapd stayed alive
	if [ -f "$HOSTAPD_CONF" ] && command -v hostapd >/dev/null 2>&1; then
		local hpid
		hpid="$(cat "$HOSTAPD_PID" 2>/dev/null || true)"
		if ! pid_matches_tag "$hpid" "mfi-setup-hostapd.conf"; then
			log_msg "Setup hostapd stopped unexpectedly; restarting"
			start_setup_hostapd "$(get_setup_ssid)" "$ACTIVE_SETUP_IP"
		fi
	fi
	# Ensure phy0-ap0 still has ACTIVE_SETUP_IP
	if [ -d "${SYS_NET}/phy0-ap0" ]; then
		if ! ip -4 addr show dev phy0-ap0 2>/dev/null | grep -q "inet ${ACTIVE_SETUP_IP}/"; then
			ip link set dev phy0-ap0 up 2>/dev/null || true
			ip addr replace "${ACTIVE_SETUP_IP}/24" brd "${prefix}.255" dev phy0-ap0 2>/dev/null || true
		fi
	fi
	# Verify captive dnsmasq stayed alive
	if [ -f "$DNSMASQ_CONF" ] && command -v dnsmasq >/dev/null 2>&1; then
		local dpid
		dpid="$(cat "$DNSMASQ_PID" 2>/dev/null || true)"
		if ! pid_matches_tag "$dpid" "mfi-setup-dnsmasq.conf"; then
			log_msg "Captive dnsmasq stopped unexpectedly; restarting"
			start_setup_dnsmasq "$ACTIVE_SETUP_IP"
		fi
	fi
}

sleep_interruptible() {
	local secs="$1"
	if [ "$WAKE" -eq 1 ]; then
		WAKE=0
		return 0
	fi
	sleep "$secs" &
	SLEEP_PID=$!
	wait "$SLEEP_PID" 2>/dev/null || true
	if [ -n "$SLEEP_PID" ]; then
		kill "$SLEEP_PID" 2>/dev/null || true
		wait "$SLEEP_PID" 2>/dev/null || true
		SLEEP_PID=""
	fi
	WAKE=0
}

cleanup_and_exit() {
	if [ -n "$SLEEP_PID" ]; then
		kill "$SLEEP_PID" 2>/dev/null || true
	fi
	if [ "$IN_SETUP" -eq 1 ] || [ -f "$SETUP_FLAG" ]; then
		exit_setup_mode "shutdown"
	fi
	remove_wired_fallback_ip
	rm -f "$PID_FILE"
	exit 0
}

trap 'WAKE=1' USR1
trap 'cleanup_and_exit' TERM INT

mkdir -p "$RUN_DIR"
printf '%s\n' "$$" > "$PID_FILE"

# Startup sanitization (only writes once on factory-reset stock OpenWrt dummy AP)
sanitize_stock_openwrt_ap
if [ -f "$SETUP_FLAG" ] || [ -f "$HOSTAPD_PID" ]; then
	exit_setup_mode "boot_cleanup"
fi

# Main supervision loop
while :; do
	if fw_upload_busy; then
		[ "$RUN_ONCE" = "1" ] && break
		sleep_interruptible "$POLL_SEC"
		continue
	fi

	if [ -f "$EXIT_FLAG" ]; then
		rm -f "$EXIT_FLAG"
		if [ "$IN_SETUP" -eq 1 ] || [ -f "$SETUP_FLAG" ]; then
			exit_setup_mode "user_saved_config"
		fi
		remove_wired_fallback_ip
		# Give newly saved Wi-Fi/LAN credentials a full grace window before any fallback
		NO_IP_SINCE="$(now_sec)"
	elif has_real_ip; then
		NO_IP_SINCE=0
		if [ "$IN_SETUP" -eq 1 ] || [ -f "$SETUP_FLAG" ]; then
			exit_setup_mode "dhcp_or_static_active"
		fi
		remove_wired_fallback_ip
	else
		NOW="$(now_sec)"
		[ "$NO_IP_SINCE" -eq 0 ] && NO_IP_SINCE="$NOW"
		ELAPSED=$(( NOW - NO_IP_SINCE ))
		LINK_UP=0
		eth_link_up && LINK_UP=1
		SAVED_STA=0
		has_saved_sta && SAVED_STA=1

		# Fast onboarding when factory default & Ethernet unplugged
		NEED="$GRACE_SEC"
		if [ "$LINK_UP" -eq 0 ] && [ "$SAVED_STA" -eq 0 ]; then
			NEED="$FAST_GRACE_SEC"
		fi

		if [ "$ELAPSED" -ge "$NEED" ]; then
			# Passive wired fallback 10.10.10.10/24 (NO DHCP server on br-lan) if Ethernet is plugged in
			if [ "$LINK_UP" -eq 1 ]; then
				ensure_wired_fallback_ip
			else
				remove_wired_fallback_ip
			fi

			# Open AP Setup Mode ONLY on factory-default (unconfigured) units (prevents deauth->open AP!)
			if [ "$SAVED_STA" -eq 0 ]; then
				if [ "$IN_SETUP" -eq 0 ]; then
					enter_setup_mode
				else
					WANT_IP="$FALLBACK_IP"
					[ "$WIRED_FALLBACK" -eq 1 ] && WANT_IP="$ALT_SETUP_IP"
					if [ "$WANT_IP" != "$ACTIVE_SETUP_IP" ]; then
						enter_setup_mode
					else
						check_setup_health
					fi
				fi
			elif [ "$IN_SETUP" -eq 1 ]; then
				exit_setup_mode "saved_sta_configured"
			fi
		fi
	fi

	[ "$RUN_ONCE" = "1" ] && break
	sleep_interruptible "$POLL_SEC"
done

rm -f "$PID_FILE"
