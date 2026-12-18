#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copy the audited files in ./pinned onto a running device (overlay only, no flashing).
# Uses pinned copies on purpose: the source tree is shared with other work in progress.
#   ./deploy.sh HOST              install the current build
#   ./deploy.sh HOST --rollback   restore the files saved by the first install
set -euo pipefail
HOST="${1:?usage: deploy.sh HOST [--rollback]}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PKG="$ROOT/audit-2026-12-17/pinned"
ALIAS='/mfi/sensors.cgi=/cgi-bin/mfi-api'
BAK="$ROOT/audit-2026-12-17/backup/pre-deploy-$HOST.tar.gz"
on() { ssh -o LogLevel=ERROR "root@$HOST" "$@"; }
relays='cat /proc/power/relay[1-8] 2>/dev/null | tr -d "\n"'
restart='/etc/init.d/mfid restart; /etc/init.d/mfi-mcalite restart; /etc/init.d/uhttpd restart; sleep 3'

before="$(on "$relays")"
if [ "${2:-}" = "--rollback" ]; then
	on "tar xz -C / && { $restart; }" < "$BAK"
else
	FILES="usr/bin/mfi-ctl usr/sbin/mfid usr/sbin/mfi-mcalite usr/sbin/mfi-netmgr www/cgi-bin/mfi-api www/index.html etc/init.d/mfi-mcalite"
	[ -f "$BAK" ] || on "tar cz -C / $FILES www/mfi etc/config/uhttpd" > "$BAK"
	# Upload everything first, then swap with rename so a broken link leaves the old version running
	tar cz -C "$PKG" $FILES | on 'rm -rf /tmp/mfi-new && mkdir /tmp/mfi-new && tar xz -C /tmp/mfi-new'
	on "set -e; cd /tmp/mfi-new; for f in $FILES; do cp \$f /\$f.new; chmod 755 /\$f.new; mv /\$f.new /\$f; done
	    chmod 644 /www/index.html; rm -rf /tmp/mfi-new /www/mfi; sync"
	on "uci -q del_list uhttpd.main.alias='$ALIAS'; uci add_list uhttpd.main.alias='$ALIAS'; uci commit uhttpd"
	on "$restart"
fi
after="$(on "$relays")"
echo "relays before: $before  after: $after"
[ "$before" = "$after" ] || echo "WARNING: relay state changed during deployment"
curl -fsS -m 10 "http://$HOST/cgi-bin/mfi-api" | head -c 200; echo
