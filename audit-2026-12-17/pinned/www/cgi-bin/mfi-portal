#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Captive portal redirect handler bound to uhttpd.main.error_page.
# Redirects iOS/Android/Windows captive-portal probes to the active Setup AP IP
# ONLY while AP Setup Mode (/var/run/mfi-setup-mode) is active.

SETUP_FLAG="${MFI_SETUP_FLAG:-/var/run/mfi-setup-mode}"
FALLBACK_IP="${MFI_FALLBACK_IP:-10.10.10.10}"

if [ -f "$SETUP_FLAG" ]; then
	SETUP_IP="$(sed -n 's/.*"ip":"\([0-9.]*\)".*/\1/p' "$SETUP_FLAG" 2>/dev/null | head -n1)"
	[ -z "$SETUP_IP" ] && SETUP_IP="$FALLBACK_IP"
	printf 'Status: 302 Found\r\n'
	printf 'Location: http://%s/\r\n' "$SETUP_IP"
	printf 'Cache-Control: no-store, no-cache\r\n'
	printf 'Content-Type: text/html; charset=utf-8\r\n\r\n'
	printf '<!DOCTYPE html><html><head><meta http-equiv="refresh" content="0;url=http://%s/"></head><body>Redirecting to <a href="http://%s/">mFi Setup</a>...</body></html>\n' "$SETUP_IP" "$SETUP_IP"
else
	printf 'Status: 404 Not Found\r\n'
	printf 'Cache-Control: no-store\r\n'
	printf 'Content-Type: text/plain; charset=utf-8\r\n\r\n'
	printf 'Not Found\n'
fi
