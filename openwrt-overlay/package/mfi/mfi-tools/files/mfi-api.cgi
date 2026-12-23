#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Clean-room GPL REST API for Ubiquiti mFi OpenWrt firmware
#
# Security & OpenWrt/BusyBox hardening:
#  - Zero-fork fast path for GET status polling
#  - uhttpd-native CSRF defense: requires X-HTTP-Method-Override: POST (exported by
#    uhttpd/proc.c as HTTP_X_HTTP_METHOD_OVERRIDE), plus strict same-origin check when
#    an Origin header is present
#  - Errors use real HTTP status codes (400, 403, 404, 409, 502, 503) with a JSON body
#  - Passwords and Wi-Fi PSKs are read ONLY from POST body, never URL query strings
#  - Config backup is POST-only; restore validates every tar member (regular files/dirs
#    strictly under etc/, no "..", no leading "/", no symlinks/hardlinks/devices)
#  - Firmware upload checks free RAM, exact byte length, MIPS uImage magic (0x27051956)
#    + MIPS arch byte (0x05 at offset 29), rejects OPEN/UBNT factory images, runs
#    sysupgrade -T, and confirms SHA-256 on flash

# Hardware isolation: this script never opens /proc/power, /proc/analog or /proc/gpio.
#   reads  -> KV store published by mfid (/var/run/mfi-cache.*), via "mfi-ctl --cgi status --json"
#   writes -> "mfi-ctl --cgi <command>", executed by mfid, acknowledged once the KV store is fresh
CTL="/usr/bin/mfi-ctl --cgi"
KV_FILE="/var/run/mfi-cache.kv"

# fail <http code> <message>: the only way this script reports an error
fail() {
	local txt="Bad Request"
	case "$1" in
		403) txt="Forbidden" ;;
		405) txt="Method Not Allowed" ;;
		409) txt="Conflict" ;;
		500) txt="Internal Server Error" ;;
	esac
	printf 'Status: %s %s\r\nContent-Type: application/json; charset=utf-8\r\nCache-Control: no-store\r\n\r\n' "$1" "$txt"
	printf '{"ok":false,"error":"%s"}\n' "$(printf '%s' "$2" | tr '\000-\037' ' ' | sed 's/\\/\\\\/g; s/"/\\"/g')"
	exit 0
}

json_hdr() {
	printf "Content-Type: application/json; charset=utf-8\r\nCache-Control: no-store\r\n\r\n"
}

# uhttpd only exports a fixed list of request headers; X-HTTP-Method-Override is the one
# a cross-site form or image cannot set.
check_csrf() {
	[ "$HTTP_X_HTTP_METHOD_OVERRIDE" = "POST" ] || \
		fail 403 "CSRF check failed: send the header X-HTTP-Method-Override: POST"
	if [ -n "$HTTP_ORIGIN" ] && [ -n "$HTTP_HOST" ]; then
		case "$HTTP_ORIGIN" in
			"http://$HTTP_HOST"|"https://$HTTP_HOST") ;;
			*) fail 403 "CSRF check failed: cross-origin request" ;;
		esac
	fi
}

# Fast paths: the 2 s dashboard poll and the outlet switch need no further parsing
case "$REQUEST_METHOD" in
	GET|HEAD)
		[ -z "$QUERY_STRING" ] && exec $CTL status --json
		;;
	POST|PUT)
		check_csrf
		case "$QUERY_STRING" in
			outlet=[1-8]'&state='on|outlet=[1-8]'&state='off|outlet=[1-8]'&state='toggle|outlet=all'&state='on|outlet=all'&state='off)
				FP_OUT="${QUERY_STRING#outlet=}"
				exec $CTL set-outlet "${FP_OUT%%&*}" "${QUERY_STRING##*state=}"
				;;
		esac
		;;
	*)
		fail 405 "Use GET to read and POST to change"
		;;
esac

FW_TMP="/tmp/firmware.bin"
FW_MIN_BYTES=1572864
FW_MAX_BYTES=7733248
NAMES_CONF="/etc/mfi/outlet_names.conf"
DEFAULTS_CONF="/etc/mfi/outlet_defaults.conf"
CRON_FILE="/etc/crontabs/root"
LOCATE_FLAG="/var/run/mfi-locate"

urldecode() {
	printf '%s' "$1" | awk '
	BEGIN {
		for (i = 0; i < 256; i++) hex[sprintf("%02X", i)] = sprintf("%c", i)
		for (i = 0; i < 256; i++) hex[sprintf("%02x", i)] = sprintf("%c", i)
	}
	{
		gsub(/\+/, " ")
		out = ""
		n = length($0)
		for (i = 1; i <= n; i++) {
			c = substr($0, i, 1)
			if (c == "%" && i + 2 <= n) {
				code = substr($0, i + 1, 2)
				if (code in hex) {
					ch = hex[code]
					if (ch != "\r" && ch != "\n" && ch != "\0")
						out = out ch
					i += 2
					continue
				}
			}
			out = out c
		}
		printf "%s", out
	}'
}

parse_kv() {
	local src="&$1&" key="$2" raw
	case "$src" in
		*"&${key}="*)
			raw="${src#*"&${key}="}"
			raw="${raw%%&*}"
			;;
		*)
			return 0
			;;
	esac
	case "$raw" in
		*%*|*+*) urldecode "$raw" ;;
		*) printf '%s' "$raw" ;;
	esac
}

parse_param() {
	parse_kv "$QUERY_STRING" "$1"
}

read_post_body() {
	local cl="${CONTENT_LENGTH:-0}"
	is_uint "$cl" || cl=0
	if [ "$cl" -le 0 ]; then
		printf ''
		return
	fi
	if [ "$cl" -gt 4096 ]; then
		cl=4096
	fi
	dd bs=1 count="$cl" 2>/dev/null
}

# Read exact binary stream up to $1 bytes into $2 (uhttpd closes CGI stdin at CONTENT_LENGTH)
read_exact_file() {
	local want="$1" dst="$2"
	rm -f "$dst"
	cat > "$dst" 2>/dev/null || true
	local got
	got="$(wc -c < "$dst" 2>/dev/null | tr -d ' ')"
	[ "${got:-0}" -eq "$want" ]
}

json_esc() {
	printf '%s' "$1" | tr '\000-\037' ' ' | sed 's/\\/\\\\/g; s/"/\\"/g'
}

# --- Strict Allowlist Validators ---

is_uint() {
	case "$1" in
		''|*[!0-9]*) return 1 ;;
	esac
	[ "${#1}" -le 8 ] || return 1
	return 0
}

norm_uint() {
	awk -v v="$1" 'BEGIN { printf "%d", v + 0 }'
}

norm_float() {
	awk -v v="$1" 'BEGIN { printf "%.6g", v + 0 }'
}

kv() {
	awk -F= -v k="$1" '$1 == k { print substr($0, length(k) + 2); exit }' "$KV_FILE" 2>/dev/null
}

# Valid number AND present on this board (1..8 while mfid has not reported yet)
is_outlet() {
	case "$1" in
		1|2|3|4|5|6|7|8) ;;
		*) return 1 ;;
	esac
	[ -n "$OUTLET_COUNT" ] || OUTLET_COUNT="$(kv count)"
	[ "$1" -le "${OUTLET_COUNT:-8}" ]
}

in_range() {
	is_uint "$1" && [ "$1" -ge "$2" ] && [ "$1" -le "$3" ]
}

is_bool() {
	case "$1" in
		0|1) return 0 ;;
		*) return 1 ;;
	esac
}

is_float() {
	[ "${#1}" -le 10 ] || return 1
	printf '%s' "$1" | grep -Eq '^[0-9]+(\.[0-9]{1,4})?$'
}

is_ipv4() {
	printf '%s' "$1" | awk -F. '
	NF != 4 { exit 1 }
	{
		for (i = 1; i <= 4; i++) {
			if ($i !~ /^[0-9]+$/ || length($i) > 3 || $i + 0 < 0 || $i + 0 > 255) exit 1
		}
		exit 0
	}'
}

is_netmask() {
	is_ipv4 "$1" || return 1
	printf '%s' "$1" | awk -F. '
	{
		v = (($1+0)*16777216) + (($2+0)*65536) + (($3+0)*256) + ($4+0)
		if (v == 0 || v == 4294967295) exit 1
		inv = 4294967295 - v
		# Valid contiguous netmask iff (inv + 1) is a power of 2
		p = inv + 1
		while (p > 1 && (p % 2) == 0) p = p / 2
		exit (p == 1 ? 0 : 1)
	}'
}

is_host() {
	local s="$1"
	[ -n "$s" ] && [ "${#s}" -le 120 ] || return 1
	case "$s" in -*) return 1 ;; esac
	printf '%s' "$s" | grep -Eq '^[A-Za-z0-9._:-]+$'
}

is_label() {
	local s="$1"
	[ "${#s}" -le 31 ] || return 1
	[ -z "$s" ] && return 0
	printf '%s' "$s" | grep -Eq '^[A-Za-z0-9 _.()/#-]+$'
}

is_http_url() {
	local s="$1"
	[ "${#s}" -ge 8 ] && [ "${#s}" -le 150 ] || return 1
	printf '%s' "$s" | grep -Eq '^http://[A-Za-z0-9._:/?&=%+-]+$'
}

is_hhmm() {
	printf '%s' "$1" | awk -F: '
	NF != 2 { exit 1 }
	$1 ~ /^[0-9]{2}$/ && $2 ~ /^[0-9]{2}$/ && ($1+0) <= 23 && ($2+0) <= 59 { exit 0 }
	{ exit 1 }'
}

is_cron_days() {
	[ "$1" = "*" ] && return 0
	printf '%s' "$1" | grep -Eq '^[0-6](,[0-6])*$'
}

is_tz() {
	local s="$1"
	[ -n "$s" ] && [ "${#s}" -le 48 ] || return 1
	printf '%s' "$s" | grep -Eq '^[A-Za-z0-9_+:/,.<>-]+$'
}

# --- Handle POST binary backup download BEFORE JSON headers ---
SYS_ACT_Q="$(parse_param sys_action)"
if [ "$REQUEST_METHOD" = "POST" ] && [ "$SYS_ACT_Q" = "backup" ]; then
	HOST_FN="$(cat /proc/sys/kernel/hostname 2>/dev/null | tr -cd 'A-Za-z0-9._-')"
	[ -z "$HOST_FN" ] && HOST_FN="mfi"
	printf "Content-Type: application/gzip\r\n"
	printf "Content-Disposition: attachment; filename=\"%s-backup.tar.gz\"\r\n" "$HOST_FN"
	printf "Cache-Control: no-store\r\n\r\n"
	/sbin/sysupgrade -b - 2>/dev/null
	exit 0
fi

# --- Config file helpers ---

kv_get() {
	local file="$1" key="$2" def="$3" val
	if [ -f "$file" ]; then
		val="$(awk -F= -v k="$key" '$1 == k { print substr($0, length(k)+2); exit }' "$file")"
	fi
	if [ -n "$val" ]; then
		printf '%s' "$val"
	else
		printf '%s' "$def"
	fi
}

kv_set() {
	local file="$1" key="$2" val="$3" tmp
	mkdir -p "$(dirname "$file")"
	tmp="${file}.tmp.$$"
	if [ -f "$file" ]; then
		awk -F= -v k="$key" '$1 != k { print }' "$file" > "$tmp"
	else
		: > "$tmp"
	fi
	[ -n "$val" ] && printf '%s=%s\n' "$key" "$val" >> "$tmp"
	mv "$tmp" "$file"
}

apply_leds() {
	local mode="$1" led_en
	led_en="$(uci -q get mfi.general.led_enabled || echo 1)"
	if [ "$mode" = "locate_on" ]; then
		mkdir -p /var/run
		printf '1\n' > "$LOCATE_FLAG"
		[ -w /sys/class/leds/blue:status/trigger ] && printf 'timer\n' > /sys/class/leds/blue:status/trigger 2>/dev/null
		[ -w /sys/class/leds/blue:status/delay_on ] && printf '150\n' > /sys/class/leds/blue:status/delay_on 2>/dev/null
		[ -w /sys/class/leds/blue:status/delay_off ] && printf '150\n' > /sys/class/leds/blue:status/delay_off 2>/dev/null
		[ -w /sys/class/leds/amber:status/trigger ] && printf 'timer\n' > /sys/class/leds/amber:status/trigger 2>/dev/null
		[ -w /sys/class/leds/amber:status/delay_on ] && printf '300\n' > /sys/class/leds/amber:status/delay_on 2>/dev/null
		[ -w /sys/class/leds/amber:status/delay_off ] && printf '300\n' > /sys/class/leds/amber:status/delay_off 2>/dev/null
	else
		[ "$mode" = "locate_off" ] && rm -f "$LOCATE_FLAG"
		[ -f "$LOCATE_FLAG" ] && return 0
		[ -w /sys/class/leds/amber:status/trigger ] && printf 'none\n' > /sys/class/leds/amber:status/trigger 2>/dev/null
		[ -w /sys/class/leds/amber:status/brightness ] && printf '0\n' > /sys/class/leds/amber:status/brightness 2>/dev/null
		[ -w /sys/class/leds/blue:status/trigger ] && printf 'none\n' > /sys/class/leds/blue:status/trigger 2>/dev/null
		[ -w /sys/class/leds/blue:status/brightness ] && printf '%s\n' "$([ "$led_en" = "0" ] && echo 0 || echo 1)" > /sys/class/leds/blue:status/brightness 2>/dev/null
	fi
}

# --- JSON Emitters ---

emit_outlets_meta() {
	json_hdr
	local max_amps kwh_cost led_en loc
	max_amps="$(uci -q get mfi.general.max_amps || echo 16)"
	kwh_cost="$(uci -q get mfi.general.kwh_cost || echo 0.15)"
	led_en="$(uci -q get mfi.general.led_enabled || echo 1)"
	loc="false"; [ -f "$LOCATE_FLAG" ] && loc="true"
	awk -v max_a="${max_amps:-16}" -v kwh_c="${kwh_cost:-0.15}" \
	    -v led_e="$([ "$led_en" = "0" ] && echo false || echo true)" \
	    -v loc="$loc" -v nf="$NAMES_CONF" -v df="$DEFAULTS_CONF" -v kvf="$KV_FILE" '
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
	BEGIN {
		for (p = 1; p <= 8; p++) { nm[p] = "Outlet " p; pon[p] = "unset"; wh[p] = 0 }
		while ((getline line < nf) > 0) {
			eq = index(line, "=")
			if (eq > 1) { k = substr(line, 1, eq-1)+0; if (k >= 1 && k <= 8) nm[k] = substr(line, eq+1) }
		}
		close(nf)
		while ((getline line < df) > 0) {
			eq = index(line, "=")
			if (eq > 1) { k = substr(line, 1, eq-1)+0; if (k >= 1 && k <= 8) pon[k] = substr(line, eq+1) }
		}
		close(df)
		while ((getline line < kvf) > 0) {
			if (split(line, a, /[.=]/) >= 4 && a[1] == "outlet" && a[3] == "monthly_wh" && a[2] >= 1 && a[2] <= 8)
				wh[a[2]+0] = substr(line, index(line, "=") + 1) + 0
		}
		close(kvf)
		printf "{\"max_amps\":%.6g,\"kwh_cost\":%.6g,\"led_enabled\":%s,\"locating\":%s,\"names\":{", max_a+0, kwh_c+0, led_e, loc
		for (p = 1; p <= 8; p++) printf "%s\"%d\":\"%s\"", (p>1?",":""), p, esc(nm[p])
		printf "},\"power_on\":{"
		for (p = 1; p <= 8; p++) printf "%s\"%d\":\"%s\"", (p>1?",":""), p, esc(pon[p])
		printf "},\"monthly_wh\":{"
		for (p = 1; p <= 8; p++) printf "%s\"%d\":%.3f", (p>1?",":""), p, wh[p]
		printf "}}\n"
	}'
}

emit_schedules() {
	json_hdr
	printf '{"schedules":['
	if [ -f "$CRON_FILE" ]; then
		awk '
		/# mfi-sched-[A-Za-z0-9_-]+$/ {
			en = ($0 ~ /^#DISABLED /) ? "false" : "true"
			line = $0
			sub(/^#DISABLED /, "", line)
			split(line, parts, "# mfi-sched-")
			id = parts[2]
			gsub(/[^A-Za-z0-9_-]/, "", id)
			nf = split(parts[1], f, /[ \t]+/)
			mm = f[1]; hh = f[2]; days = f[5]
			outlet = ""; action = ""
			for (i = 6; i <= nf; i++) {
				if (f[i] == "set-outlet") {
					outlet = f[i+1]
					action = f[i+2]
					break
				}
			}
			if (outlet ~ /^[1-8]$/ && (action == "on" || action == "off")) {
				if (cnt > 0) printf ","
				printf "{\"id\":\"%s\",\"outlet\":%d,\"action\":\"%s\",\"time\":\"%02d:%02d\",\"days\":\"%s\",\"enabled\":%s}", id, outlet+0, action, hh+0, mm+0, days, en
				cnt++
			}
		}' "$CRON_FILE"
	fi
	printf ']}\n'
}

emit_watchdog_status() {
	json_hdr
	local en target outlet interval fails cooldown live
	en="$(uci -q get mfi.watchdog.enabled || echo 0)"
	target="$(json_esc "$(uci -q get mfi.watchdog.target || echo '1.1.1.1')")"
	outlet="$(norm_uint "$(uci -q get mfi.watchdog.outlet || echo 1)")"
	interval="$(norm_uint "$(uci -q get mfi.watchdog.interval || echo 30)")"
	fails="$(norm_uint "$(uci -q get mfi.watchdog.max_fails || echo 3)")"
	cooldown="$(norm_uint "$(uci -q get mfi.watchdog.cooldown || echo 300)")"
	if [ -f /var/run/mfi-watchdog.status ]; then
		live="$(cat /var/run/mfi-watchdog.status)"
	else
		live='{"enabled":false,"state":"disabled","consecutive_fails":0,"trip_count":0,"last_ok":0,"last_trip":0}'
	fi
	printf '{"config":{"enabled":%s,"target":"%s","outlet":%s,"interval":%s,"max_fails":%s,"cooldown":%s},"live":%s}\n' \
		"$([ "$en" = "1" ] && echo true || echo false)" \
		"$target" "${outlet:-1}" "${interval:-30}" "${fails:-3}" "${cooldown:-300}" "$live"
}

emit_unifi_status() {
	json_hdr
	local enabled url model metering interval live follow8
	enabled="$(uci -q get mfi.unifi.enabled || echo 0)"
	url="$(json_esc "$(uci -q get mfi.unifi.inform_url || echo 'http://unifi:8080/inform')")"
	model="$(json_esc "$(uci -q get mfi.unifi.model || echo 'UP6')")"
	metering="$(uci -q get mfi.unifi.metering || echo 1)"
	interval="$(norm_uint "$(uci -q get mfi.unifi.interval || echo 10)")"
	follow8="$(norm_uint "$(uci -q get mfi.unifi.follow8 || echo 0)")"
	if [ -f /var/run/mfi-mcalite.status ]; then
		live="$(cat /var/run/mfi-mcalite.status)"
	else
		live='{"adopted":false,"last_http_rc":0,"last_error":"Idle","blocked_upgrades":0,"last_blocked_url":""}'
	fi
	printf '{"config":{"enabled":%s,"inform_url":"%s","model":"%s","metering":%s,"interval":%s,"follow8":%s},"live":%s}\n' \
		"$([ "$enabled" = "1" ] && echo true || echo false)" \
		"$url" "$model" \
		"$([ "$metering" = "1" ] && echo true || echo false)" \
		"${interval:-10}" "${follow8:-0}" "$live"
}

find_wifi_iface_section() {
	local sec
	sec="$(uci -q show wireless | sed -n 's/^wireless\.\([^.=]*\)=wifi-iface$/\1/p' | grep -vx 'mfi_setup' | head -n1)"
	printf '%s' "${sec:-default_radio0}"
}

# iwinfo and swconfig are slow on this CPU: several open pages must not each run them.
NET_CACHE="/var/run/mfi-net-status.cache"
SCAN_LOCK="/var/run/mfi-scan.lock"
SCAN_RESULT="/var/run/mfi-wifi-scan-live.json"
emit_net_status_cached() {
	local now ts
	now="$(date +%s)"; ts="$(date -r "$NET_CACHE" +%s 2>/dev/null || echo 0)"
	if [ -s "$NET_CACHE" ] && [ "$((now - ts))" -ge 0 ] && [ "$((now - ts))" -lt 4 ]; then
		cat "$NET_CACHE"
		return
	fi
	# A Wi-Fi scan holds the radio for several seconds and iwinfo blocks behind it:
	# answer with the last known status instead of stalling every open page, if it is recent.
	if [ -s "$NET_CACHE" ] && [ "$((now - ts))" -ge 0 ] && [ "$((now - ts))" -lt 60 ] &&
		! ( exec 7>"$SCAN_LOCK"; flock -n 7 ) 2>/dev/null; then
		cat "$NET_CACHE"
		return
	fi
	# Built by a child process: uhttpd ends this script with SIGKILL when the browser goes away
	# (no trap runs then), and the child still renames or removes its temporary file.
	if ( emit_net_status > "$NET_CACHE.$$" && mv -f "$NET_CACHE.$$" "$NET_CACHE" || { rm -f "$NET_CACHE.$$"; exit 1; } ) </dev/null >/dev/null 2>&1; then
		cat "$NET_CACHE"
	fi
}

emit_net_status() {
	json_hdr
	local lan_proto lan_ip lan_mask lan_gw lan_dns lan_mac lan_live_ip lan_link
	local wsec w_dis w_ssid w_enc w_cc w_mode w_dev w_live_ip w_mac w_sig w_chan w_bssid w_conn
	local setup_mode setup_ssid fallback_ip
	lan_proto="$(uci -q get network.lan.proto || echo dhcp)"
	lan_ip="$(uci -q get network.lan.ipaddr || echo '10.10.10.10')"
	lan_mask="$(uci -q get network.lan.netmask || echo '255.255.255.0')"
	lan_gw="$(uci -q get network.lan.gateway || echo '')"
	lan_dns="$(uci -q get network.lan.dns || echo '')"
	lan_mac="$(cat /sys/class/net/br-lan/address 2>/dev/null || cat /sys/class/net/eth0/address 2>/dev/null || echo '')"
	lan_live_ip="$(ip -4 addr show dev br-lan 2>/dev/null | awk '/inet /{sub(/\/.*/, "", $2); s = (s ? s ", " : "") $2} END{print s}')"
	lan_link="down"
	if command -v swconfig >/dev/null 2>&1; then
		local sw_out
		sw_out="$(swconfig dev switch0 show 2>/dev/null || true)"
		if [ -n "$sw_out" ]; then
			# Ignore internal CPU port:0 (always link:up); match physical ports 1..N
			lan_link="$(printf '%s\n' "$sw_out" | awk '/port:[1-9][0-9]* link:up/{for(i=1;i<=NF;i++) if($i~/^link:up/){print $i; exit}}')"
			[ -z "$lan_link" ] && lan_link="down"
		elif [ -f /sys/class/net/eth0/carrier ] && [ "$(cat /sys/class/net/eth0/carrier 2>/dev/null)" = "1" ]; then
			lan_link="up"
		fi
	elif [ -f /sys/class/net/eth0/carrier ] && [ "$(cat /sys/class/net/eth0/carrier 2>/dev/null)" = "1" ]; then
		lan_link="up"
	fi

	setup_mode="false"
	setup_ssid=""
	fallback_ip="10.10.10.10"
	if [ -f /var/run/mfi-setup-mode ]; then
		setup_mode="true"
		setup_ssid="$(sed -n 's/.*"ssid":"\([^"]*\)".*/\1/p' /var/run/mfi-setup-mode 2>/dev/null | head -n1)"
		local s_ip
		s_ip="$(sed -n 's/.*"ip":"\([0-9.]*\)".*/\1/p' /var/run/mfi-setup-mode 2>/dev/null | head -n1)"
		[ -n "$s_ip" ] && fallback_ip="$s_ip"
		[ -z "$setup_ssid" ] && setup_ssid="$(uci -q get wireless.mfi_setup.ssid 2>/dev/null || echo 'mFi-Setup')"
	fi

	wsec="$(find_wifi_iface_section)"
	w_dis="$(uci -q get wireless.radio0.disabled || echo 0)"
	w_cc="$(uci -q get wireless.radio0.country || echo US)"
	w_ssid="$(uci -q get "wireless.${wsec}.ssid" || echo '')"
	w_enc="$(uci -q get "wireless.${wsec}.encryption" || echo 'psk2')"
	w_mode="$(uci -q get "wireless.${wsec}.mode" || echo 'sta')"
	# Hide OpenWrt's stock factory dummy AP values in the STA form
	if [ "$w_mode" = "ap" ] && [ "$w_ssid" = "OpenWrt" ]; then
		w_ssid=""
		w_enc="psk2"
		w_mode="sta"
	fi
	w_dev=""
	for d in phy0-sta0 wlan0; do
		if [ -d "/sys/class/net/$d" ]; then
			w_dev="$d"
			break
		fi
	done
	w_live_ip=""
	w_mac=""
	if [ -n "$w_dev" ]; then
		w_live_ip="$(ip -4 addr show dev "$w_dev" 2>/dev/null | awk '/inet /{print $2; exit}' | cut -d/ -f1)"
		w_mac="$(cat "/sys/class/net/${w_dev}/address" 2>/dev/null || echo '')"
	fi
	w_sig=""
	w_chan=""
	w_bssid=""
	w_conn="false"
	if command -v iwinfo >/dev/null 2>&1 && [ -d "/sys/class/net/$w_dev" ]; then
		local info
		info="$(iwinfo "$w_dev" info 2>/dev/null)"
		# iwinfo prints the strip's own MAC as "Access Point" on this driver: ask the kernel instead.
		w_bssid="$(iw dev "$w_dev" link 2>/dev/null | awk '/^Connected to /{print toupper($3); exit}')"
		w_sig="$(printf '%s\n' "$info" | awk '/Signal:/{print $2; exit}')"
		w_chan="$(printf '%s\n' "$info" | awk '/Channel:/{print $4; exit}')"
		[ -n "$w_bssid" ] && [ "$w_bssid" != "00:00:00:00:00:00" ] && [ "$w_bssid" != "unknown" ] && w_conn="true"
		# "Connected to" shows as soon as the strip associates, before the router has accepted the
		# password; wpa_supplicant only sets the link "up" once it has (it is "dormant" until then).
		case "$(cat "/sys/class/net/$w_dev/operstate" 2>/dev/null)" in up|unknown) ;; *) w_conn="false" ;; esac
	fi

	printf '{"setup_mode":%s,"setup_ssid":"%s","fallback_ip":"%s","lan":{"proto":"%s","ipaddr":"%s","netmask":"%s","gateway":"%s","dns":"%s","mac":"%s","live_ip":"%s","link":"%s"},' \
		"$setup_mode" "$(json_esc "$setup_ssid")" "$(json_esc "$fallback_ip")" \
		"$(json_esc "$lan_proto")" "$(json_esc "$lan_ip")" "$(json_esc "$lan_mask")" \
		"$(json_esc "$lan_gw")" "$(json_esc "$lan_dns")" "$(json_esc "$lan_mac")" \
		"$(json_esc "$lan_live_ip")" "$(json_esc "$lan_link")"
	printf '"wifi":{"has_key":%s,"disabled":%s,"ssid":"%s","encryption":"%s","country":"%s","mode":"%s","iface":"%s","mac":"%s","live_ip":"%s","connected":%s,"bssid":"%s","signal":"%s","channel":"%s"}}\n' \
		"$([ "$w_mode" = "sta" ] && [ -n "$(uci -q get "wireless.${wsec}.key")" ] && echo true || echo false)" \
		"$([ "$w_dis" = "1" ] && echo true || echo false)" \
		"$(json_esc "$w_ssid")" "$(json_esc "$w_enc")" "$(json_esc "$w_cc")" \
		"$(json_esc "$w_mode")" "$(json_esc "$w_dev")" "$(json_esc "$w_mac")" \
		"$(json_esc "$w_live_ip")" "$w_conn" "$(json_esc "$w_bssid")" \
		"$(json_esc "$w_sig")" "$(json_esc "$w_chan")"
}

emit_wifi_scan() {
	json_hdr
	# During isolated AP Setup Mode, serve the clean pre-scan cache captured before hostapd started
	# (instant 5 ms response; avoids AR9331 ath9k AP-mode scan stalls or dropping phone sessions).
	if [ -f /var/run/mfi-setup-mode ] && [ -s /var/run/mfi-wifi-scan.json ]; then
		cat /var/run/mfi-wifi-scan.json
		return 0
	fi
	local dev="" d tmpidx="" n wsec out rc now ts
	scan_fresh() {
		now="$(date +%s)"; ts="$(date -r "$SCAN_RESULT" +%s 2>/dev/null || echo 0)"
		[ -s "$SCAN_RESULT" ] && [ "$((now - ts))" -ge 0 ] && [ "$((now - ts))" -lt 30 ]
	}
	if scan_fresh; then cat "$SCAN_RESULT"; return 0; fi
	# One scan at a time: a second request waits for the first and reuses its result.
	exec 7>"$SCAN_LOCK"
	flock 7
	if scan_fresh; then cat "$SCAN_RESULT"; return 0; fi
	# The scan and its clean-up run in a child process. uhttpd ends this script with SIGKILL when the
	# browser goes away; the child still finishes, removes its temporary interface (it carries the
	# radio's own MAC address) and its temporary file, and keeps the lock until then.
	# It exits 0 with a list in $SCAN_RESULT (kept for 30 s), 1 if the scan found nothing, 2 if no
	# scan could be made. Only a list with networks in it is kept: anything else is retried next time.
	(
		for d in phy0-sta0 wlan0 radio0; do
			if [ -d "/sys/class/net/$d" ]; then
				dev="$d"
				break
			fi
		done
		# No Wi-Fi configured yet means no client interface: scan on a temporary one,
		# otherwise the list is empty exactly when the user needs it to pick a network.
		if [ -z "$dev" ] && [ -d /sys/class/ieee80211/phy0 ] && command -v iw >/dev/null 2>&1; then
			# phy0-scan is also mfi-netmgr's pre-scan interface, and netmgr does not take this lock:
			# let a running pre-scan finish instead of deleting its interface (an aborted pre-scan
			# leaves the set-up network with an empty list), and never scan next to the set-up
			# network that netmgr starts right after it.
			n=0
			while [ -d /sys/class/net/phy0-scan ] && [ "$n" -lt 10 ]; do sleep 1; n=$((n + 1)); done
			[ "$n" -gt 0 ] && sleep 1
			[ -f /var/run/mfi-setup-mode ] && exit 2
			# A saved client network means its interface is starting (right after "Save"): it must
			# get the radio's own MAC address, which a temporary interface would take.
			wsec="$(find_wifi_iface_section)"
			if [ "$(uci -q get wireless.radio0.disabled)" != 1 ] && [ "$(uci -q get "wireless.${wsec}.mode")" = sta ] &&
				[ "$(uci -q get "wireless.${wsec}.disabled")" != 1 ] && [ -n "$(uci -q get "wireless.${wsec}.ssid")" ]; then
				exit 2
			fi
			iw dev phy0-scan del 2>/dev/null || true
			if iw phy phy0 interface add phy0-scan type managed 2>/dev/null; then
				tmpidx="$(cat /sys/class/net/phy0-scan/ifindex 2>/dev/null)"
				ip link set dev phy0-scan up 2>/dev/null || true
				dev="phy0-scan"
			fi
		fi
		[ -n "$dev" ] && command -v iwinfo >/dev/null 2>&1 || exit 2
		# iwinfo prints a failed scan ("busy", timed out, aborted) on stdout and exits 1: keep its
		# exit status, so a failure is not reported as "no networks".
		out="$(iwinfo "$dev" scan 2>/dev/null)"; rc=$?
		# Remove the temporary interface only while it is still ours: netmgr may have replaced it.
		if [ -n "$tmpidx" ] && [ "$(cat /sys/class/net/phy0-scan/ifindex 2>/dev/null)" = "$tmpidx" ]; then
			ip link set dev phy0-scan down 2>/dev/null || true
			iw dev phy0-scan del 2>/dev/null || true
		fi
		[ "$rc" -eq 0 ] || exit 2
		{
		printf '{"networks":['
		printf '%s\n' "$out" | awk '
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
		/Cell [0-9]+ - Address:/ { emit(); bssid=$NF; ssid=""; chan=0; sig=-100; enc="none"; next }
		/ESSID:/ {
			s = $0; sub(/^.*ESSID: */, "", s); gsub(/^"|"$/, "", s)
			if (s != "unknown") ssid = s
			next
		}
		/Channel:/ {
			if (match($0, /Channel: [0-9]+/)) chan = substr($0, RSTART+9, RLENGTH-9)
			next
		}
		/Signal:/ {
			if (match($0, /Signal: -?[0-9]+/)) sig = substr($0, RSTART+8, RLENGTH-8)
			next
		}
		/Encryption:/ {
			e = $0; sub(/^.*Encryption: */, "", e)
			enc = e
			next
		}
		END { emit() }'
		printf ']}\n'
		} > "$SCAN_RESULT.$$"
		if grep -q '"ssid"' "$SCAN_RESULT.$$" && mv -f "$SCAN_RESULT.$$" "$SCAN_RESULT"; then
			exit 0
		fi
		rm -f "$SCAN_RESULT.$$"
		exit 1
	) </dev/null >/dev/null 2>&1
	case $? in
	0)	cat "$SCAN_RESULT" ;;
	1)	printf '{"networks":[]}\n' ;;
	*)	# No scan was made. In set-up mode netmgr's list is the answer; otherwise the page offers a retry.
		if [ -f /var/run/mfi-setup-mode ] && [ -s /var/run/mfi-wifi-scan.json ]; then
			cat /var/run/mfi-wifi-scan.json
		else
			printf '{"networks":[],"failed":true}\n'
		fi ;;
	esac
}

has_root_password() {
	local pw_hash
	pw_hash="$(awk -F: '$1=="root"{print $2; exit}' /etc/shadow 2>/dev/null)"
	[ -n "$pw_hash" ] && [ "$pw_hash" != "!" ] && [ "$pw_hash" != "*" ] && [ "$pw_hash" != "!!" ]
}

emit_logs_json() {
	printf '['
	if [ -x /sbin/logread ]; then
		/sbin/logread -l 35 2>/dev/null
	else
		dmesg 2>/dev/null | tail -n 35
	fi | tr '\000-\011\013-\037' ' ' | sed 's/\\/\\\\/g; s/"/\\"/g' | awk '
	{
		if (NR > 1) printf ","
		printf "\"%s\"", $0
	}'
	printf ']'
}

emit_sys_info() {
	json_hdr
	local ntp_en ntp_srv tz led_en loc web_auth has_pw kernel
	kernel="$(uname -r 2>/dev/null || echo unknown)"
	ntp_en="$(uci -q get system.ntp.enabled || echo 1)"
	ntp_srv="$(uci -q get system.ntp.server 2>/dev/null)"
	ntp_srv="${ntp_srv%% *}"
	[ -z "$ntp_srv" ] && ntp_srv="0.openwrt.pool.ntp.org"
	tz="$(uci -q get system.@system[0].timezone || echo UTC)"
	led_en="$(uci -q get mfi.general.led_enabled || echo 1)"
	loc="false"; [ -f "$LOCATE_FLAG" ] && loc="true"
	web_auth="false"
	case "$(uci -q get uhttpd.main.httpauth 2>/dev/null)" in *mfi_auth*) web_auth="true" ;; esac
	has_pw="false"
	has_root_password && has_pw="true"

	awk -v kernel="$kernel" -v ntp_en="$([ "$ntp_en" = "0" ] && echo false || echo true)" \
	    -v ntp_srv="$ntp_srv" -v tz="$tz" \
	    -v led_en="$([ "$led_en" = "0" ] && echo false || echo true)" \
	    -v loc="$loc" -v web_auth="$web_auth" -v has_pw="$has_pw" '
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
	function rd1(p, def,   l) { l = def; if ((getline l < p) > 0) close(p); else close(p); return l }
	BEGIN {
		# System KV store published by mfid
		have_kv = 0
		while ((getline l < "/var/run/mfi-sys.kv") > 0) {
			eq = index(l, "=")
			if (eq > 1) { kv[substr(l, 1, eq-1)] = substr(l, eq+1); have_kv = 1 }
		}
		close("/var/run/mfi-sys.kv")
		rel = "OpenWrt mFi GPL"
		while ((getline l < "/etc/os-release") > 0) {
			if (l ~ /^PRETTY_NAME="/) { sub(/^PRETTY_NAME="/, "", l); sub(/"$/, "", l); rel = l; break }
		}
		close("/etc/os-release")
		host = rd1("/proc/sys/kernel/hostname", "OpenWrt")
		if (have_kv) {
			model = kv["model"]; board = kv["board"]
			up = kv["uptime_sec"] + 0; load = kv["load"]
			mt = kv["mem_total_kb"] + 0; ma = kv["mem_avail_kb"] + 0
			spi_err = kv["spi_err_counter"] + 0; ic = kv["meter_ic_ver"]
		} else {
			model = rd1("/tmp/sysinfo/model", "Ubiquiti mFi")
			board = rd1("/tmp/sysinfo/board_name", "unknown")
			up_s = rd1("/proc/uptime", "0 0"); split(up_s, u, " "); up = int(u[1] + 0)
			ld_s = rd1("/proc/loadavg", "0 0 0"); split(ld_s, la, " "); load = la[1] " " la[2] " " la[3]
			mt = 0; ma = 0
			while ((getline l < "/proc/meminfo") > 0) {
				if (l ~ /^MemTotal:/) { split(l, a, /[ \t]+/); mt = a[2] + 0 }
				if (l ~ /^MemAvailable:/) { split(l, a, /[ \t]+/); ma = a[2] + 0 }
			}
			close("/proc/meminfo")
			spi_err = 0; ic = ""
		}
		printf "{\"hostname\":\"%s\",\"model\":\"%s\",\"board\":\"%s\",\"kernel\":\"%s\",\"version\":\"%s\",\"uptime_sec\":%d,\"load\":\"%s\",\"mem_total_kb\":%d,\"mem_avail_kb\":%d,\"spi_err_counter\":%d,\"meter_ic_ver\":\"%s\",\"ntp_enabled\":%s,\"ntp_server\":\"%s\",\"timezone\":\"%s\",\"led_enabled\":%s,\"locating\":%s,\"web_auth\":%s,\"has_password\":%s,\"logs\":", \
			esc(host), esc(model), esc(board), esc(kernel), esc(rel), up, esc(load), mt, ma, spi_err, esc(ic), ntp_en, esc(ntp_srv), esc(tz), led_en, loc, web_auth, has_pw
	}'
	emit_logs_json
	printf '}\n'
}

emit_fw_info() {
	json_hdr
	local board model kernel rel avail_kb staged sz sha
	board="$(json_esc "$(cat /tmp/sysinfo/board_name 2>/dev/null || echo unknown)")"
	model="$(json_esc "$(cat /tmp/sysinfo/model 2>/dev/null || echo 'Ubiquiti mFi')")"
	kernel="$(json_esc "$(uname -r 2>/dev/null || echo unknown)")"
	rel="$(json_esc "$(sed -n 's/^PRETTY_NAME="\(.*\)"/\1/p' /etc/os-release 2>/dev/null | head -n1)")"
	[ -z "$rel" ] && rel="OpenWrt mFi GPL"
	avail_kb="$(awk '/MemAvailable:/{print $2}' /proc/meminfo 2>/dev/null || echo 0)"
	staged="false"
	sz=0
	sha=""
	if [ -f "$FW_TMP" ]; then
		staged="true"
		sz="$(wc -c < "$FW_TMP" 2>/dev/null | tr -d ' ')"
		sha="$(sha256sum "$FW_TMP" 2>/dev/null | awk '{print $1}')"
	fi
	printf '{"board":"%s","model":"%s","kernel":"%s","version":"%s","avail_kb":%s,"max_bytes":%s,"unifi_upgrade_blocked":true,"staged":%s,"staged_bytes":%s,"staged_sha256":"%s"}\n' \
		"$board" "$model" "$kernel" "$rel" "${avail_kb:-0}" "$FW_MAX_BYTES" "$staged" "${sz:-0}" "$sha"
}

# Start services again, but never one the user has disabled
start_services() {
	local svc
	for svc in "$@"; do
		/etc/init.d/$svc enabled && /etc/init.d/$svc start
	done >/dev/null 2>&1
}

restore_fw_services() {
	start_services mfid log dnsmasq odhcpd sysntpd cron mfi-mcalite
	if [ -f /tmp/mfi-fw-wifi-paused ]; then
		rm -f /tmp/mfi-fw-wifi-paused
		(
			sleep 3
			[ -f /tmp/fw.uploading ] || [ -f "$FW_TMP" ] && exit 0
			/etc/init.d/wpad start >/dev/null 2>&1 || true
		) </dev/null >/dev/null 2>&1 &
	fi
}

# The 15-minute clean-up of a firmware upload or flash belongs to the request that armed it: every
# later upload, flash or cancel replaces the stamp in /tmp/fw.stage, and a timer whose stamp is gone
# does nothing. A timer that fires drops the staged image and starts the stopped services again, also
# after an upload that uhttpd killed half way (SIGKILL: none of this script's own clean-up runs then).
arm_fw_timer() {
	local stamp="$$.$(date +%s)"
	echo "$stamp" > /tmp/fw.stage
	(
		sleep 900
		[ "$(cat /tmp/fw.stage 2>/dev/null)" = "$stamp" ] || exit 0
		rm -f "$FW_TMP" /tmp/fw.stage /tmp/fw.uploading
		restore_fw_services
	) </dev/null >/dev/null 2>&1 &
}

check_uimage_header() {
	local hf="$1" magic arch
	magic="$(hexdump -n 4 -e '4/1 "%02x"' "$hf" 2>/dev/null)"
	if [ "$magic" = "4f50454e" ] || [ "$magic" = "55424e54" ]; then
		echo "Factory image detected (OPEN/UBNT header). Please upload the *-sysupgrade.bin image instead."
		return 1
	fi
	if [ "$magic" != "27051956" ]; then
		echo "Rejected: invalid uImage magic (0x${magic:-00000000}). Wrong architecture or corrupted file."
		return 1
	fi
	arch="$(hexdump -s 29 -n 1 -e '1/1 "%02x"' "$hf" 2>/dev/null)"
	if [ "$arch" != "05" ]; then
		echo "Rejected: uImage architecture 0x${arch:-00} is not MIPS (expected 0x05)."
		return 1
	fi
	return 0
}

verify_firmware_file() {
	local f="$1" sz hdr_err meta board diag
	[ -f "$f" ] || { echo "No uploaded firmware file found"; return 1; }
	sz="$(wc -c < "$f" 2>/dev/null | tr -d ' ')"
	if ! is_uint "$sz" || [ "$sz" -lt "$FW_MIN_BYTES" ] || [ "$sz" -gt "$FW_MAX_BYTES" ]; then
		echo "Invalid firmware size (${sz:-0} bytes; expected ${FW_MIN_BYTES}..${FW_MAX_BYTES} bytes)"
		return 1
	fi
	hdr_err="$(check_uimage_header "$f")" || { echo "$hdr_err"; return 1; }
	# Lightweight board-metadata check via 8 KiB fwtool C binary (avoids 32 MiB OOM from sysupgrade -T)
	if [ -x /usr/bin/fwtool ]; then
		meta="$(/usr/bin/fwtool -i /dev/stdout "$f" 2>/dev/null)"
		if [ $? -ne 0 ] || [ -z "$meta" ]; then
			echo "Rejected: missing OpenWrt board compatibility metadata (fwtool)."
			return 1
		fi
		board="$(cat /tmp/sysinfo/board_name 2>/dev/null | tr -d '\r\n')"
		if [ -n "$board" ] && ! printf '%s' "$meta" | grep -Fq "\"$board\""; then
			echo "Rejected: firmware is for a different board (this device is $board)."
			return 1
		fi
	else
		diag="$(/sbin/sysupgrade -T "$f" 2>&1)"
		if [ $? -ne 0 ]; then
			echo "Rejected by sysupgrade check: ${diag:-incompatible board or missing metadata}"
			return 1
		fi
	fi
	return 0
}

validate_restore_archive() {
	local f="$1" listing
	listing="$(tar -tzvf "$f" 2>/dev/null)" || return 1
	[ -n "$listing" ] || return 1
	# Reject symlinks, hardlinks, devices, absolute paths, '..', or anything outside etc/
	printf '%s\n' "$listing" | awk '
	BEGIN { ok = 0; bad = 0 }
	{
		mode = substr($1, 1, 1)
		if (mode != "-" && mode != "d") { bad = 1; exit 1 }
		path = $NF
		if (path ~ /^\// || path ~ /(^|\/)\.\.(\/|$)/) { bad = 1; exit 1 }
		if (path !~ /^(\.\/)?etc(\/|$)/) { bad = 1; exit 1 }
		ok = 1
	}
	END { exit (ok == 1 && bad == 0 ? 0 : 1) }'
}

# --- GET Routes ---
if [ "$REQUEST_METHOD" = "GET" ]; then
	case "$(parse_param outlets)" in
		meta) emit_outlets_meta; exit 0 ;;
	esac
	case "$(parse_param schedules)" in
		list) emit_schedules; exit 0 ;;
	esac
	case "$(parse_param watchdog)" in
		status) emit_watchdog_status; exit 0 ;;
	esac
	case "$(parse_param unifi)" in
		status) emit_unifi_status; exit 0 ;;
	esac
	case "$(parse_param net)" in
		status) emit_net_status_cached; exit 0 ;;
	esac
	case "$(parse_param wifi)" in
		scan) emit_wifi_scan; exit 0 ;;
	esac
	case "$(parse_param sys)" in
		info) emit_sys_info; exit 0 ;;
		logs) json_hdr; printf '{"logs":'; emit_logs_json; printf '}\n'; exit 0 ;;
	esac
	case "$(parse_param fw)" in
		info) emit_fw_info; exit 0 ;;
	esac
fi

# --- POST / PUT Routes ---
if [ "$REQUEST_METHOD" = "POST" ] || [ "$REQUEST_METHOD" = "PUT" ]; then
	rm -f /var/run/mfi-net-status.cache	# a change must show at once
	# 1. Firmware Upload / Flash / Cancel
	FW_ACT="$(parse_param fw_action)"
	if [ "$FW_ACT" = "cancel" ]; then
		rm -f "$FW_TMP" /tmp/fw.hdr /tmp/fw.uploading /tmp/fw.stage
		restore_fw_services
		json_hdr
		printf '{"ok":true,"staged":false}\n'
		exit 0
	fi

	if [ "$FW_ACT" = "upload" ]; then
		touch /tmp/fw.uploading
		# The stamp of an earlier upload stays until this one arms its own timer below: if this
		# upload is refused, the earlier timer still brings back the services that upload stopped.
		rm -f "$FW_TMP" /tmp/fw.hdr
		cl="${CONTENT_LENGTH:-0}"
		if ! is_uint "$cl" || [ "$cl" -lt "$FW_MIN_BYTES" ] || [ "$cl" -gt "$FW_MAX_BYTES" ]; then
			rm -f /tmp/fw.uploading
			cat > /dev/null 2>&1
			fail 400 "Invalid upload size ($cl bytes; expected $FW_MIN_BYTES..$FW_MAX_BYTES bytes)"
		fi
		# 1. Inspect first 64 bytes BEFORE allocating 5.5 MiB in tmpfs (instant zero-RAM rejection!)
		dd bs=1 count=64 of=/tmp/fw.hdr 2>/dev/null || true
		hdr_err="$(check_uimage_header /tmp/fw.hdr)"
		if [ $? -ne 0 ]; then
			rm -f /tmp/fw.hdr /tmp/fw.uploading
			# Drain remaining upload to /dev/null so HTTP client gets clean JSON response
			cat > /dev/null 2>/dev/null || true
			fail 400 "$hdr_err"
		fi
		# From here on services are stopped: arm the clean-up first, so it also runs if this
		# upload never finishes (tab closed, time limit), and an earlier timer stands down.
		arm_fw_timer
		# 2. Stop procd-managed non-essential daemons cleanly (</dev/null so stdin is untouched!)
		{
			/etc/init.d/mfid stop || true
			/etc/init.d/mfi-mcalite stop || true
			/etc/init.d/odhcpd stop || true
			/etc/init.d/dnsmasq stop || true
			/etc/init.d/sysntpd stop || true
			/etc/init.d/cron stop || true
			/etc/init.d/log stop || true
			# When uploading over wired LAN (br-lan), stop wpad (hostapd+wpa_supplicant) via procd
			S_IP="${SERVER_ADDR#::ffff:}"
			if [ -n "$S_IP" ] && ip -4 addr show dev br-lan | grep -q "inet ${S_IP}/"; then
				touch /tmp/mfi-fw-wifi-paused
				/etc/init.d/wpad stop || true
			fi
			sync
			echo 3 > /proc/sys/vm/drop_caches || true
		} </dev/null >/dev/null 2>&1

		# 3. Stream header + remaining stdin directly into /tmp/firmware.bin
		(cat /tmp/fw.hdr; cat) > "$FW_TMP" 2>/dev/null || true
		rm -f /tmp/fw.hdr
		sz="$(wc -c < "$FW_TMP" 2>/dev/null | tr -d ' ')"
		if [ "${sz:-0}" -ne "$cl" ]; then
			rm -f "$FW_TMP" /tmp/fw.uploading /tmp/fw.stage
			restore_fw_services
			fail 400 "Truncated firmware upload (${sz:-0} of $cl bytes)"
		fi
		err="$(verify_firmware_file "$FW_TMP")"
		if [ $? -ne 0 ]; then
			rm -f "$FW_TMP" /tmp/fw.uploading /tmp/fw.stage
			restore_fw_services
			fail 400 "$err"
		fi
		rm -f /tmp/fw.uploading
		# Over-current protection and schedules must not stay off while the image waits
		# for the user. Everything else comes back if it is not flashed within 15 minutes
		# (timer armed above).
		start_services mfid cron
		set -- $(sha256sum "$FW_TMP" 2>/dev/null)
		sha="$1"
		board="unknown"
		[ -r /tmp/sysinfo/board_name ] && read -r board < /tmp/sysinfo/board_name
		json_hdr
		printf '{"ok":true,"valid":true,"size":%s,"sha256":"%s","board":"%s"}\n' "$sz" "$sha" "$board"
		exit 0
	fi

	if [ "$FW_ACT" = "flash" ]; then
		err="$(verify_firmware_file "$FW_TMP")"
		if [ $? -ne 0 ]; then
			rm -f "$FW_TMP" /tmp/fw.stage
			restore_fw_services
			fail 400 "$err"
		fi
		EXP_SHA="$(parse_param sha256)"
		CUR_SHA="$(sha256sum "$FW_TMP" | awk '{print $1}')"
		if [ -n "$EXP_SHA" ] && [ "$EXP_SHA" != "$CUR_SHA" ]; then
			fail 409 "Staged firmware SHA-256 changed; please re-upload"
		fi
		# The upload's timer must not delete the image while sysupgrade reads it: start the
		# 15 minutes again. They only run out if the install does not happen.
		arm_fw_timer
		KEEP="$(parse_param keep)"
		UPG_ARGS=""
		[ "$KEEP" = "0" ] && UPG_ARGS="-n"
		json_hdr
		printf '{"ok":true,"flashing":true,"keep":%s,"sha256":"%s"}\n' \
			"$([ "$KEEP" = "0" ] && echo false || echo true)" "$CUR_SHA"
		(
			sleep 2
			/sbin/sysupgrade $UPG_ARGS "$FW_TMP"
		) </dev/null >/dev/null 2>&1 &
		exit 0
	fi

	# Config files, crontab and UCI are read-modify-write: one request at a time.
	# Background jobs below close fd 9 so they do not keep the lock.
	exec 9>"${MFI_LOCK_FILE:-/var/run/mfi-api.lock}"
	flock 9

	# 2. System Actions (Restore / Reboot / Factory Reset)
	if [ "$SYS_ACT_Q" = "restore" ]; then
		cl="${CONTENT_LENGTH:-0}"
		if ! is_uint "$cl" || [ "$cl" -lt 100 ] || [ "$cl" -gt 524288 ]; then
			fail 400 "Invalid backup archive size ($cl bytes)"
		fi
		RST_TMP="/tmp/mfi-restore.tar.gz"
		if ! read_exact_file "$cl" "$RST_TMP"; then
			rm -f "$RST_TMP"
			fail 400 "Truncated backup archive upload"
		fi
		if ! validate_restore_archive "$RST_TMP"; then
			rm -f "$RST_TMP"
			fail 400 "Rejected backup archive: only regular files under etc/ are allowed (no symlinks or path traversal)"
		fi
		json_hdr
		printf '{"ok":true,"restoring":true}\n'
		(
			sleep 1
			/sbin/sysupgrade -r "$RST_TMP" >/dev/null 2>&1
			rm -f "$RST_TMP"
			reboot
		) </dev/null >/dev/null 2>&1 9>&- &
		exit 0
	fi

	if [ "$SYS_ACT_Q" = "reboot" ]; then
		json_hdr
		printf '{"ok":true,"rebooting":true}\n'
		( sleep 2; reboot ) </dev/null >/dev/null 2>&1 9>&- &
		exit 0
	fi

	if [ "$SYS_ACT_Q" = "factory_reset" ]; then
		json_hdr
		printf '{"ok":true,"resetting":true}\n'
		( sleep 2; firstboot -y >/dev/null 2>&1; reboot ) </dev/null >/dev/null 2>&1 9>&- &
		exit 0
	fi

	# 3. Locate LED Blink
	LOC_Q="$(parse_param locate)"
	if [ -n "$LOC_Q" ]; then
		is_bool "$LOC_Q" || fail 400 "locate must be 0 or 1"
		if [ "$LOC_Q" = "1" ]; then
			apply_leds locate_on
			json_hdr
			printf '{"ok":true,"locating":true}\n'
		else
			apply_leds locate_off
			json_hdr
			printf '{"ok":true,"locating":false}\n'
		fi
		exit 0
	fi

	# 4. General Settings (validate ALL before writing UCI)
	if [ "$(parse_param general)" = "1" ]; then
		MAX_A="$(parse_param max_amps)"
		KWH_C="$(parse_param kwh_cost)"
		LED_E="$(parse_param led_enabled)"
		if [ -n "$MAX_A" ]; then
			if ! is_float "$MAX_A" || ! awk -v v="$MAX_A" 'BEGIN{exit (v+0 >= 1 && v+0 <= 20 ? 0 : 1)}'; then
				fail 400 "max_amps must be between 1 and 20 A"
			fi
			MAX_A="$(norm_float "$MAX_A")"
		fi
		if [ -n "$KWH_C" ]; then
			if ! is_float "$KWH_C" || ! awk -v v="$KWH_C" 'BEGIN{exit (v+0 >= 0 && v+0 <= 10 ? 0 : 1)}'; then
				fail 400 "kwh_cost must be between 0 and 10"
			fi
			KWH_C="$(norm_float "$KWH_C")"
		fi
		if [ -n "$LED_E" ] && ! is_bool "$LED_E"; then
			fail 400 "Invalid led_enabled value"
		fi
		RESTART_MFID=0
		if [ -n "$MAX_A" ]; then uci -q set "mfi.general.max_amps=$MAX_A"; RESTART_MFID=1; fi
		if [ -n "$KWH_C" ]; then uci -q set "mfi.general.kwh_cost=$KWH_C"; fi
		if [ -n "$LED_E" ]; then uci -q set "mfi.general.led_enabled=$LED_E"; apply_leds stealth_apply; RESTART_MFID=1; fi
		uci -q commit mfi
		[ "$RESTART_MFID" -eq 1 ] && /etc/init.d/mfid restart >/dev/null 2>&1 || true
		emit_outlets_meta
		exit 0
	fi

	# 5. Schedules (Cron - exact end-of-line tag match)
	SCHED_ACT="$(parse_param sched_action)"
	if [ -n "$SCHED_ACT" ]; then
		mkdir -p /etc/crontabs
		touch "$CRON_FILE"
		if [ "$SCHED_ACT" = "add" ]; then
			S_OUT="$(parse_param outlet)"
			S_ACT="$(parse_param action)"
			S_TIME="$(parse_param time)"
			S_DAYS="$(parse_param days)"
			[ -z "$S_DAYS" ] && S_DAYS="*"
			if ! is_outlet "$S_OUT" || ! { [ "$S_ACT" = "on" ] || [ "$S_ACT" = "off" ]; } || ! is_hhmm "$S_TIME" || ! is_cron_days "$S_DAYS"; then
				fail 400 "Invalid schedule parameters"
			fi
			S_HH="$(norm_uint "$(printf '%s' "$S_TIME" | cut -d: -f1)")"
			S_MM="$(norm_uint "$(printf '%s' "$S_TIME" | cut -d: -f2)")"
			S_ID="$(date +%s)$$""$S_OUT"
			printf '%s %s * * %s /usr/bin/mfi-ctl set-outlet %s %s # mfi-sched-%s\n' \
				"$S_MM" "$S_HH" "$S_DAYS" "$S_OUT" "$S_ACT" "$S_ID" >> "$CRON_FILE"
		elif [ "$SCHED_ACT" = "del" ]; then
			S_ID="$(parse_param id)"
			if ! printf '%s' "$S_ID" | grep -Eq '^[A-Za-z0-9_-]{1,32}$'; then
				fail 400 "Invalid schedule id"
			fi
			grep -q "# mfi-sched-${S_ID}\$" "$CRON_FILE" || fail 400 "No such schedule"
			awk -v tag="# mfi-sched-${S_ID}" '
			{
				tl = length(tag)
				if (length($0) < tl || substr($0, length($0) - tl + 1) != tag) print
			}' "$CRON_FILE" > "${CRON_FILE}.tmp.$$" && mv "${CRON_FILE}.tmp.$$" "$CRON_FILE"
		elif [ "$SCHED_ACT" = "toggle" ]; then
			S_ID="$(parse_param id)"
			if ! printf '%s' "$S_ID" | grep -Eq '^[A-Za-z0-9_-]{1,32}$'; then
				fail 400 "Invalid schedule id"
			fi
			grep -q "# mfi-sched-${S_ID}\$" "$CRON_FILE" || fail 400 "No such schedule"
			awk -v tag="# mfi-sched-${S_ID}" '
			{
				tl = length(tag)
				if (length($0) >= tl && substr($0, length($0) - tl + 1) == tag) {
					if ($0 ~ /^#DISABLED /) sub(/^#DISABLED /, "")
					else $0 = "#DISABLED " $0
				}
				print
			}' "$CRON_FILE" > "${CRON_FILE}.tmp.$$" && mv "${CRON_FILE}.tmp.$$" "$CRON_FILE"
		else
			fail 400 "sched_action must be add, del or toggle"
		fi
		/etc/init.d/cron enable >/dev/null 2>&1 || true
		/etc/init.d/cron restart >/dev/null 2>&1 || true
		emit_schedules
		exit 0
	fi

	# 6. Ping Watchdog Settings
	if [ "$(parse_param wd_save)" = "1" ]; then
		W_EN="$(parse_param enabled)"
		W_TGT="$(parse_param target)"
		W_OUT="$(parse_param outlet)"
		W_INT="$(parse_param interval)"
		W_FAIL="$(parse_param max_fails)"
		W_COOL="$(parse_param cooldown)"
		is_bool "$W_EN" || fail 400 "enabled must be 0 or 1"
		is_host "$W_TGT" || fail 400 "Invalid watchdog target host or IP"
		is_outlet "$W_OUT" || fail 400 "Invalid outlet"
		in_range "$W_INT" 10 3600 || fail 400 "interval must be 10..3600 seconds"
		in_range "$W_FAIL" 1 100 || fail 400 "max_fails must be 1..100"
		in_range "$W_COOL" 30 86400 || fail 400 "cooldown must be 30..86400 seconds"
		W_INT="$(norm_uint "$W_INT")"
		W_FAIL="$(norm_uint "$W_FAIL")"
		W_COOL="$(norm_uint "$W_COOL")"
		W_OLD_TGT="$(uci -q get mfi.watchdog.target || true)"
		uci -q set mfi.watchdog=watchdog
		uci -q set "mfi.watchdog.enabled=$W_EN"
		uci -q set "mfi.watchdog.target=$W_TGT"
		uci -q set "mfi.watchdog.outlet=$W_OUT"
		uci -q set "mfi.watchdog.interval=$W_INT"
		uci -q set "mfi.watchdog.max_fails=$W_FAIL"
		uci -q set "mfi.watchdog.cooldown=$W_COOL"
		uci -q commit mfi
		/etc/init.d/mfid restart >/dev/null 2>&1 || true
		# The UniFi agent reports "internet" from the same host: let it pick up a new one
		if [ "$W_TGT" != "$W_OLD_TGT" ] && [ "$(uci -q get mfi.unifi.enabled)" = "1" ]; then
			( /etc/init.d/mfi-mcalite restart >/dev/null 2>&1 ) </dev/null >/dev/null 2>&1 &
		fi
		emit_watchdog_status
		exit 0
	fi

	# 7. Wi-Fi Settings (POST body ONLY; attaches STA to separate wwan DHCP interface)
	if [ "$(parse_param wifi_save)" = "1" ]; then
		BODY="$(read_post_body)"
		W_DIS="$(parse_kv "$BODY" disabled)"
		W_SSID="$(parse_kv "$BODY" ssid)"
		W_KEY="$(parse_kv "$BODY" key)"
		W_ENC="$(parse_kv "$BODY" encryption)"
		W_CC="$(parse_kv "$BODY" country)"
		[ -z "$W_DIS" ] && W_DIS=0
		[ -z "$W_ENC" ] && W_ENC="psk2"
		[ -z "$W_CC" ] && W_CC="US"
		if ! is_bool "$W_DIS"; then
			fail 400 "Invalid Wi-Fi enabled flag"
		fi
		if ! printf '%s' "$W_CC" | grep -Eq '^[A-Z]{2}$'; then
			fail 400 "Invalid country code (use 2 uppercase letters)"
		fi
		case "$W_ENC" in
			none|psk|psk2|sae|sae-mixed) ;;
			*) fail 400 "Invalid encryption type" ;;
		esac
		WSEC="$(find_wifi_iface_section)"
		OLD_KEY="$(uci -q get "wireless.${WSEC}.key" || true)"
		OLD_SSID="$(uci -q get "wireless.${WSEC}.ssid" || true)"
		if [ "$(printf '%s' "$W_SSID$W_KEY" | tr -d '\000-\037\177')" != "$W_SSID$W_KEY" ]; then
			fail 400 "SSID and passphrase must not contain control characters"
		fi
		if [ "$W_DIS" = "0" ]; then
			if [ -z "$W_SSID" ] || [ "${#W_SSID}" -gt 32 ]; then
				fail 400 "SSID must be 1..32 characters"
			fi
			if [ "$W_ENC" != "none" ]; then
				if [ -z "$W_KEY" ]; then
					if [ -z "$OLD_KEY" ] || [ "$W_SSID" != "$OLD_SSID" ]; then
						fail 400 "Passphrase required for secured Wi-Fi network"
					fi
				fi
				if [ -n "$W_KEY" ]; then
					# Accept 8..63 ASCII passphrase (plus 64-hex raw PSK only for WPA/WPA2-PSK)
					if [ "${#W_KEY}" -eq 64 ] && { [ "$W_ENC" = "psk" ] || [ "$W_ENC" = "psk2" ]; }; then
						if ! printf '%s' "$W_KEY" | grep -Eq '^[0-9A-Fa-f]{64}$'; then
							fail 400 "64-char PSK must be valid hexadecimal"
						fi
					elif [ "${#W_KEY}" -lt 8 ] || [ "${#W_KEY}" -gt 63 ]; then
						fail 400 "Wi-Fi passphrase must be 8..63 characters"
					fi
				fi
			fi
		fi
		(
			flock 8
			# Ensure dedicated wwan DHCP interface exists (metric 20 so wired LAN metric 10 is preferred)
			if ! uci -q get network.wwan >/dev/null 2>&1; then
				uci -q set network.wwan=interface
				uci -q set network.wwan.proto='dhcp'
			fi
			uci -q set network.wwan.metric='20'
			uci -q commit network || exit 1
			uci -q set "wireless.radio0.disabled=$W_DIS"
			uci -q set "wireless.radio0.country=$W_CC"
			uci -q set "wireless.${WSEC}=wifi-iface"
			uci -q set "wireless.${WSEC}.device=radio0"
			uci -q set "wireless.${WSEC}.mode=sta"
			uci -q set "wireless.${WSEC}.network=wwan"
			uci -q set "wireless.${WSEC}.disabled=$W_DIS"
			[ -n "$W_SSID" ] && uci -q set "wireless.${WSEC}.ssid=$W_SSID"
			uci -q set "wireless.${WSEC}.encryption=$W_ENC"
			if [ "$W_ENC" = "none" ]; then
				uci -q delete "wireless.${WSEC}.key"
			elif [ -n "$W_KEY" ]; then
				uci -q set "wireless.${WSEC}.key=$W_KEY"
			fi
			uci -q delete wireless.mfi_setup
			uci -q commit wireless || exit 1
			touch /var/run/mfi-setup-exit
		) 8>"${MFI_UCI_LOCK:-/var/run/mfi-uci.lock}" || fail 500 "Failed to commit Wi-Fi configuration"
		json_hdr
		printf '{"ok":true,"reloading":true}\n'
		(
			sleep 1
			# A scan on a temporary interface holds the radio's own MAC address: let it finish
			# first, or the client interface comes up with another address.
			( exec 7>"$SCAN_LOCK"; flock -w 20 7 ) 2>/dev/null || true
			if [ -r /var/run/mfi-netmgr.pid ]; then
				NM_PID="$(cat /var/run/mfi-netmgr.pid 2>/dev/null)"
				[ -n "$NM_PID" ] && kill -USR1 "$NM_PID" >/dev/null 2>&1 || true
			fi
			/etc/init.d/network reload >/dev/null 2>&1
		) </dev/null >/dev/null 2>&1 9>&- &
		exit 0
	fi

	# 8. LAN IPv4 Settings (POST body, strict netmask validation)
	if [ "$(parse_param lan_save)" = "1" ]; then
		BODY="$(read_post_body)"
		L_PROTO="$(parse_kv "$BODY" proto)"
		L_IP="$(parse_kv "$BODY" ipaddr)"
		L_MASK="$(parse_kv "$BODY" netmask)"
		L_GW="$(parse_kv "$BODY" gateway)"
		L_DNS="$(parse_kv "$BODY" dns)"
		if [ "$L_PROTO" = "dhcp" ]; then
			:
		elif [ "$L_PROTO" = "static" ]; then
			if ! is_ipv4 "$L_IP" || ! is_netmask "$L_MASK"; then
				fail 400 "Invalid IPv4 address or contiguous subnet mask"
			fi
			if [ -n "$L_GW" ] && ! is_ipv4 "$L_GW"; then
				fail 400 "Invalid gateway IPv4"
			fi
			if [ -n "$L_DNS" ] && ! is_ipv4 "$L_DNS"; then
				fail 400 "Invalid DNS server IPv4"
			fi
		else
			fail 400 "Protocol must be dhcp or static"
		fi
		(
			flock 8
			if [ "$L_PROTO" = "dhcp" ]; then
				uci -q set network.lan.proto='dhcp'
				uci -q set network.lan.metric='10'
				uci -q delete network.lan.ipaddr
				uci -q delete network.lan.netmask
				uci -q delete network.lan.gateway
				uci -q delete network.lan.dns
				uci -q delete network.lan_static
			else
				uci -q set network.lan.proto='static'
				uci -q set network.lan.metric='10'
				uci -q set "network.lan.ipaddr=$L_IP"
				uci -q set "network.lan.netmask=$L_MASK"
				if [ -n "$L_GW" ]; then uci -q set "network.lan.gateway=$L_GW"; else uci -q delete network.lan.gateway; fi
				if [ -n "$L_DNS" ]; then uci -q set "network.lan.dns=$L_DNS"; else uci -q delete network.lan.dns; fi
				uci -q delete network.lan_static
			fi
			uci -q commit network || exit 1
			touch /var/run/mfi-setup-exit
		) 8>"${MFI_UCI_LOCK:-/var/run/mfi-uci.lock}" || fail 500 "Failed to commit LAN configuration"
		json_hdr
		printf '{"ok":true,"reloading":true}\n'
		(
			sleep 1
			if [ -r /var/run/mfi-netmgr.pid ]; then
				NM_PID="$(cat /var/run/mfi-netmgr.pid 2>/dev/null)"
				[ -n "$NM_PID" ] && kill -USR1 "$NM_PID" >/dev/null 2>&1 || true
			fi
			/etc/init.d/network reload >/dev/null 2>&1
		) </dev/null >/dev/null 2>&1 9>&- &
		exit 0
	fi

	# 9. System Identity & Time Settings (validate ALL before writing UCI)
	if [ "$(parse_param sys_save)" = "1" ]; then
		BODY="$(read_post_body)"
		S_HOST="$(parse_kv "$BODY" hostname)"
		S_TZ="$(parse_kv "$BODY" timezone)"
		S_NTP_EN="$(parse_kv "$BODY" ntp_enabled)"
		S_NTP_SRV="$(parse_kv "$BODY" ntp_server)"
		[ -z "$S_HOST$S_TZ$S_NTP_EN$S_NTP_SRV" ] && fail 400 "Nothing to save: empty request body (is Content-Length set?)"
		if [ -n "$S_HOST" ] && ! printf '%s' "$S_HOST" | grep -Eq '^[A-Za-z0-9][A-Za-z0-9-]{0,31}$'; then
			fail 400 "Invalid hostname (letters, digits, hyphen, max 32)"
		fi
		if [ -n "$S_TZ" ] && ! is_tz "$S_TZ"; then
			fail 400 "Invalid timezone string"
		fi
		if [ -n "$S_NTP_EN" ] && ! is_bool "$S_NTP_EN"; then
			fail 400 "Invalid ntp_enabled"
		fi
		if [ -n "$S_NTP_SRV" ] && ! is_host "$S_NTP_SRV"; then
			fail 400 "Invalid NTP server hostname"
		fi
		if [ -n "$S_HOST" ]; then
			uci -q set "system.@system[0].hostname=$S_HOST"
			printf '%s\n' "$S_HOST" > /proc/sys/kernel/hostname 2>/dev/null || true
		fi
		[ -n "$S_TZ" ] && uci -q set "system.@system[0].timezone=$S_TZ"
		[ -n "$S_NTP_EN" ] && uci -q set "system.ntp.enabled=$S_NTP_EN"
		# The form edits the first server only; keep the others
		OLD_SRV="$(uci -q get system.ntp.server)"
		if [ -n "$S_NTP_SRV" ] && [ "$S_NTP_SRV" != "${OLD_SRV%% *}" ]; then
			uci -q delete system.ntp.server
			uci -q add_list "system.ntp.server=$S_NTP_SRV"
			case "$OLD_SRV" in
				*" "*) for srv in ${OLD_SRV#* }; do
					[ "$srv" = "$S_NTP_SRV" ] || uci -q add_list "system.ntp.server=$srv"
				done ;;
			esac
		fi
		uci -q commit system
		/etc/init.d/system reload >/dev/null 2>&1 || true
		/etc/init.d/sysntpd restart >/dev/null 2>&1 || true
		emit_sys_info
		exit 0
	fi

	# 10. Admin Password & Optional Web Login (OFF by default)
	if [ "$(parse_param auth_save)" = "1" ]; then
		BODY="$(read_post_body)"
		A_AUTH="$(parse_kv "$BODY" web_auth)"
		A_PW="$(parse_kv "$BODY" password)"
		# No default here: an empty body must not switch the login off
		if ! is_bool "$A_AUTH"; then
			fail 400 "Invalid web_auth flag"
		fi
		if [ -n "$A_PW" ]; then
			if [ "${#A_PW}" -lt 4 ] || [ "${#A_PW}" -gt 64 ]; then
				fail 400 "Password must be 4..64 characters"
			fi
			printf '%s\n%s\n' "$A_PW" "$A_PW" | passwd root >/dev/null 2>&1
			if [ $? -ne 0 ]; then
				fail 400 "Failed to update root password"
			fi
		fi
		if [ "$A_AUTH" = "1" ] && ! has_root_password; then
			fail 400 "Set an admin password before enabling Web Login"
		fi
		if [ "$A_AUTH" = "1" ]; then
			uci -q set uhttpd.mfi_auth=httpauth
			uci -q set uhttpd.mfi_auth.prefix='/'
			uci -q set uhttpd.mfi_auth.username='root'
			uci -q set uhttpd.mfi_auth.password='$p$root'
			uci -q del_list uhttpd.main.httpauth='mfi_auth'
			uci -q add_list uhttpd.main.httpauth='mfi_auth'
		else
			uci -q del_list uhttpd.main.httpauth='mfi_auth'
			uci -q delete uhttpd.mfi_auth
		fi
		uci -q commit uhttpd
		json_hdr
		printf '{"ok":true,"web_auth":%s,"reloading":true}\n' "$([ "$A_AUTH" = "1" ] && echo true || echo false)"
		( sleep 1; /etc/init.d/uhttpd restart >/dev/null 2>&1 ) </dev/null >/dev/null 2>&1 9>&- &
		exit 0
	fi

	# 11. Outlet Rename & Power-On Default State
	OUTLET="$(parse_param outlet)"
	[ -z "$OUTLET" ] && OUTLET="$(parse_param id)"
	O_NAME="$(parse_param name)"
	O_PON="$(parse_param power_on)"
	if [ -n "$OUTLET" ] && { [ -n "$O_NAME" ] || [ -n "$O_PON" ]; }; then
		if ! is_outlet "$OUTLET"; then
			fail 400 "Invalid outlet index"
		fi
		if [ -n "$O_NAME" ] && ! is_label "$O_NAME"; then
			fail 400 "Outlet name has invalid characters (max 31 chars)"
		fi
		if [ -n "$O_PON" ]; then
			case "$O_PON" in
				unset|off|on|last) ;;
				*) fail 400 "power_on must be unset, off, on, or last" ;;
			esac
		fi
		if [ -n "$O_NAME" ]; then
			kv_set "$NAMES_CONF" "$OUTLET" "$O_NAME"
			killall -USR1 mfi-mcalite >/dev/null 2>&1 || true
		fi
		if [ -n "$O_PON" ]; then
			if [ "$O_PON" = "unset" ]; then
				kv_set "$DEFAULTS_CONF" "$OUTLET" ""
			else
				kv_set "$DEFAULTS_CONF" "$OUTLET" "$O_PON"
			fi
		fi
		emit_outlets_meta
		exit 0
	fi

	# 12. Real-Time Outlet, Dimmer, mPort & UniFi Controls
	STATE="$(parse_param state)"
	[ -z "$STATE" ] && STATE="$(parse_param output)"
	LOCK="$(parse_param lock)"
	CYCLE="$(parse_param cycle)"
	CLEAR_AE="$(parse_param clear_ae)"
	DIMMER="$(parse_param dimmer)"
	DMODE="$(parse_param mode)"
	MOUT="$(parse_param mport_output)"
	VOLTS="$(parse_param volts)"
	SMODE="$(parse_param serial)"
	STERM="$(parse_param termination)"
	U_URL="$(parse_param unifi_url)"
	U_EN="$(parse_param unifi_enabled)"
	U_MOD="$(parse_param unifi_model)"
	U_MET="$(parse_param unifi_metering)"
	U_INT="$(parse_param unifi_interval)"
	U_F8="$(parse_param unifi_follow8)"
	U_ACT="$(parse_param unifi_action)"

	# Hardware changes: mfid validates, executes, refreshes the KV store, then answers
	if [ -n "$OUTLET$MOUT$SMODE" ]; then
		exec 9>&-
		set -- ${STATE:+x} ${LOCK:+x} ${CYCLE:+x} ${CLEAR_AE:+x} ${DIMMER:+x} ${MOUT:+x} ${SMODE:+x}
		[ $# -gt 1 ] && fail 400 "Send one action per request"
		if [ -n "$OUTLET" ]; then
			[ -n "$STATE" ] && exec $CTL set-outlet "$OUTLET" "$STATE"
			[ -n "$LOCK" ] && exec $CTL set-lock "$OUTLET" "$LOCK"
			[ "$CYCLE" = "1" ] && exec $CTL cycle "$OUTLET"
			[ "$CLEAR_AE" = "1" ] && exec $CTL clear-energy "$OUTLET"
			[ -n "$DIMMER" ] && exec $CTL set-dimmer "$OUTLET" "$DIMMER" ${DMODE:+"$DMODE"}
			fail 400 "Nothing to do: give state, lock, cycle, clear_ae, dimmer, name or power_on"
		fi
		[ -n "$MOUT" ] && exec $CTL set-output "$MOUT" "$VOLTS"
		exec $CTL set-serial "$SMODE" ${STERM:+"$STERM"}
	fi

	if [ "$U_ACT" = "reset" ]; then
		rm -f /etc/mfi/mcalite.state /var/run/mfi-mcalite.status
		/etc/init.d/mfi-mcalite restart >/dev/null 2>&1 || true
		emit_unifi_status
		exit 0
	fi

	if [ -n "$U_URL" ] || [ -n "$U_EN" ] || [ -n "$U_MOD" ] || [ -n "$U_MET" ] || [ -n "$U_INT" ] || [ -n "$U_F8" ]; then
		if [ -n "$U_URL" ] && ! is_http_url "$U_URL"; then
			fail 400 "Invalid UniFi inform URL (must start with http://)"
		fi
		if [ -n "$U_EN" ] && ! is_bool "$U_EN"; then
			fail 400 "Invalid unifi_enabled value"
		fi
		if [ -n "$U_MET" ] && ! is_bool "$U_MET"; then
			fail 400 "Invalid unifi_metering value"
		fi
		if [ -n "$U_MOD" ]; then
			case "$U_MOD" in
				UP6|UP1|USPPDUP|USP-Plug|USP-Strip) ;;
				*) fail 400 "Unsupported UniFi model" ;;
			esac
		fi
		if [ -n "$U_INT" ]; then
			if ! is_uint "$U_INT" || [ "$(norm_uint "$U_INT")" -lt 5 ] || [ "$(norm_uint "$U_INT")" -gt 300 ]; then
				fail 400 "UniFi interval must be 5..300 seconds"
			fi
			U_INT="$(norm_uint "$U_INT")"
		fi
		case "$U_F8" in
			""|[0-7]) ;;
			*) fail 400 "unifi_follow8 must be 0 (off) or 1..7" ;;
		esac
		[ -n "$U_F8" ] && uci -q set "mfi.unifi.follow8=$U_F8"
		[ -n "$U_URL" ] && uci -q set "mfi.unifi.inform_url=$U_URL"
		[ -n "$U_EN" ]  && uci -q set "mfi.unifi.enabled=$U_EN"
		if [ -n "$U_MOD" ] && [ "$U_MOD" != "$(uci -q get mfi.unifi.model || echo UP6)" ]; then
			# The controller ties an adoption to the model: start over as a new device
			uci -q set "mfi.unifi.model=$U_MOD"
			/etc/init.d/mfi-mcalite stop >/dev/null 2>&1
			rm -f /etc/mfi/mcalite.state /var/run/mfi-mcalite.status
		fi
		[ -n "$U_MET" ] && uci -q set "mfi.unifi.metering=$U_MET"
		[ -n "$U_INT" ] && uci -q set "mfi.unifi.interval=$U_INT"
		uci -q commit mfi
		/etc/init.d/mfi-mcalite restart >/dev/null 2>&1 || true
		emit_unifi_status
		exit 0
	fi
	fail 400 "Unknown or incomplete request"
fi

# GET with no recognised query
exec $CTL status --json
