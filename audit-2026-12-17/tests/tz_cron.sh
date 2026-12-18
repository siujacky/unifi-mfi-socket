#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Runs ON the device. Does a schedule follow a timezone change? Restores everything.
F=/tmp/tz-fired; C=/etc/crontabs/root
cp $C /tmp/cron.bak; OLD=$(uci get system.@system[0].timezone); rm -f $F
H=$(TZ=HKT-8 date +%H); H=${H#0}
echo "* $H * * * touch $F" >> $C; /etc/init.d/cron restart; sleep 2
echo "crond started in $OLD, job is due every minute of hour $H Hong Kong time"
echo HKT-8 > /tmp/TZ                       # what the old API did: no crond restart
sleep 65; [ -e $F ] && echo "old behaviour: fired" || echo "old behaviour: did NOT fire"
rm -f $F; uci set system.@system[0].timezone=$OLD; uci commit system; echo $OLD > /tmp/TZ; /etc/init.d/cron restart; sleep 1
curl() { :; }
wget -qO- --header='X-HTTP-Method-Override: POST' --post-data='timezone=HKT-8' 'http://127.0.0.1/cgi-bin/mfi-api?sys_save=1' >/dev/null 2>&1 || echo "wget failed"
echo "timezone saved through the API: $(cat /tmp/TZ)"
sleep 65; [ -e $F ] && echo "new behaviour: fired" || echo "new behaviour: did NOT fire"
uci set system.@system[0].timezone=$OLD; uci commit system; /etc/init.d/system reload; cp /tmp/cron.bak $C; /etc/init.d/cron restart
rm -f $F /tmp/cron.bak; echo "restored: TZ=$(cat /tmp/TZ) crontab bytes=$(wc -c < $C)"
