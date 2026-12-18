#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Black-box tests for the mFi REST API against a real device.

Usage: api_blackbox.py HOST [--outlet 8]

Needs root SSH to HOST for set-up, hardware counters and restoring state.
Only the chosen outlet is switched. Never flashes, resets, or touches network config.
Exit code = number of failed checks.
"""
import argparse, concurrent.futures as cf, json, os, subprocess, sys, time
import http.client

ap = argparse.ArgumentParser()
ap.add_argument("host"); ap.add_argument("--outlet", type=int, default=8)
a = ap.parse_args()
O = a.outlet
API = "/cgi-bin/mfi-api"
CSRF = {"X-HTTP-Method-Override": "POST"}
results = []

def ssh(cmd):
    r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "LogLevel=ERROR", *os.environ.get("MFI_SSH_OPTS", "").split(), "root@" + a.host, cmd],
                       capture_output=True, text=True, timeout=90)
    return r.stdout.strip()

def req(method, path, headers=None, body=None, timeout=30):
    c = http.client.HTTPConnection(a.host, timeout=timeout)
    t = time.time()
    c.request(method, path, body=body, headers=headers or {})
    r = c.getresponse(); raw = r.read(); c.close()
    try: j = json.loads(raw)
    except ValueError: j = None
    return r.status, j, raw, time.time() - t

def get(q="", **k): return req("GET", API + q, **k)
def post(q, **k):
    k.setdefault("headers", CSRF)
    return req("POST", API + q, **k)

def check(tid, name, ok, detail=""):
    results.append((tid, name, bool(ok), str(detail)))
    print(f"[{'PASS' if ok else 'FAIL'}] {tid} {name}" + (f"  -- {detail}" if detail != "" else ""), flush=True)

def outlet(j, n=O):
    return next(s for s in j["sensors"] if s["port"] == n)

def rejected(st, j): return st >= 400 and j is not None and j.get("ok") is False

def spi_messages():
    return int(ssh("cat /sys/class/spi_master/spi0/statistics/messages 2>/dev/null || echo -1"))

def main():
    # --- transport / routing
    st, j, raw, _ = req("GET", "/mfi/sensors.cgi")
    check("T01", "/mfi/sensors.cgi runs the API instead of serving its source",
          j is not None and "sensors" in j, raw[:40])
    st, j, raw, _ = get()
    check("T02", "GET status is valid JSON with 1+ sensors", st == 200 and j and j["sensors"])
    st, j, *_ = req("POST", API + f"?outlet={O}&state=off")
    check("T03", "POST without CSRF header is refused with HTTP 403", st == 403 and rejected(st, j), f"HTTP {st}")
    st, j, *_ = post(f"?outlet={O}&state=off", headers={**CSRF, "Origin": "http://evil.example"})
    check("T04", "Cross-origin POST is refused with HTTP 403", st == 403 and rejected(st, j), f"HTTP {st}")

    # --- hardware isolation
    n = 40
    s0 = spi_messages(); t0 = time.time(); time.sleep(8); s1 = spi_messages(); idle = (s1 - s0) / (time.time() - t0)
    s0 = spi_messages(); t0 = time.time()
    for i in range(n): get(f"?_={i}")
    while time.time() - t0 < 8: time.sleep(0.2)
    s1 = spi_messages(); busy = (s1 - s0) / (time.time() - t0)
    extra = (busy - idle) * (time.time() - t0) / n
    check("T10", "API reads cause no SPI traffic", s1 > 0 and extra < 2,
          f"idle {idle:.0f} msg/s, under load {busy:.0f} msg/s, {extra:.1f} extra SPI msg per GET")

    # --- validation: bad input must be an error, not a silent success
    for tid, q in [("T20", "?outlet=9&state=on"), ("T21", f"?outlet={O}&state=banana"),
                   ("T22", f"?outlet={O}&lock=banana"), ("T23", f"?outlet={O}&dimmer=500"),
                   ("T24", f"?outlet={O}&dimmer=50&mode=dimmer"), ("T25", "?mport_output=output11&volts=12"),
                   ("T26", "?serial=RS485"), ("T27", "?nonsense=1"), ("T28", "?sched_action=explode"),
                   ("T29", "?wd_save=1&enabled=0&target=1.1.1.1&outlet=1&interval=99999999&max_fails=3&cooldown=300")]:
        st, j, *_ = post(q)
        check(tid, f"POST {q} is rejected", rejected(st, j), f"HTTP {st} ok={None if j is None else j.get('ok')}")
        if tid == "T29" and st == 200:
            post("?wd_save=1&enabled=0&target=1.1.1.1&outlet=1&interval=30&max_fails=3&cooldown=300")

    # --- relay control
    post(f"?outlet={O}&lock=off"); post(f"?outlet={O}&state=off"); time.sleep(2.5)
    st, j, *_ = post(f"?outlet={O}&cycle=1")
    check("T30", "Power-cycling an outlet that is OFF reports an error", rejected(st, j), f"HTTP {st}")
    post(f"?outlet={O}&lock=on")
    st, j, *_ = post(f"?outlet={O}&state=on")
    hw = ssh(f"cat /proc/power/relay{O}")
    check("T31", "A locked OFF outlet cannot be switched ON (over-current latch)", hw == "0", f"relay now {hw}, HTTP {st}")
    check("T32", "Switching a locked outlet reports an error", rejected(st, j), f"HTTP {st}")
    post(f"?outlet={O}&lock=off"); post(f"?outlet={O}&state=off"); time.sleep(2.5)

    stale, lat = 0, []
    want, rounds = 1, 12
    for i in range(rounds):
        *_, t = post(f"?outlet={O}&state={'on' if want else 'off'}"); lat.append(t)
        _, j, *_ = get()
        stale += outlet(j)["relay"] != want
        want ^= 1; time.sleep(0.15 * (i % 5))
    check("T33", "GET right after a switch returns the new state", stale == 0, f"{stale}/{rounds} reads were stale")
    check("T34", "Median switch latency is under 250 ms", sorted(lat)[len(lat)//2] < 0.25,
          f"median {sorted(lat)[len(lat)//2]*1000:.0f} ms, max {max(lat)*1000:.0f} ms")
    post(f"?outlet={O}&state=off")

    # --- metadata
    names = ssh("cat /etc/mfi/outlet_names.conf")
    with cf.ThreadPoolExecutor(8) as ex:
        list(ex.map(lambda p: post(f"?outlet={p}&name=audit{p}"), range(1, 9)))
    _, j, *_ = get("?outlets=meta")
    kept = sum(j["names"][str(p)] == f"audit{p}" for p in range(1, 9))
    check("T40", "8 concurrent renames are all saved", kept == 8, f"{kept}/8 kept")
    ssh("printf '%s' \"$(cat <<'X'\n" + names + "\nX\n)\" > /etc/mfi/outlet_names.conf; echo >> /etc/mfi/outlet_names.conf")
    ssh(f"mkdir -p /etc/mfi/energy; echo 12345.6780 > /etc/mfi/energy/$(date -u +%Y-%m)-port{O}.wh; /etc/init.d/mfid restart")
    time.sleep(3.5)
    _, j, *_ = get("?outlets=meta")
    check("T41", "Monthly energy keeps full precision", abs(j["monthly_wh"][str(O)] - 12345.678) < 0.01, j["monthly_wh"][str(O)])
    ssh(f"rm -f /etc/mfi/energy/$(date -u +%Y-%m)-port{O}.wh; /etc/init.d/mfid restart"); time.sleep(3)

    # --- system
    _, j, *_ = get("?sys=info")
    check("T50", "Meter signature lists every outlet", j["meter_ic_ver"].count("outlet") == 8 and j["meter_ic_ver"].endswith(tuple("0123456789abcdef")) and "outlet 8:" in j["meter_ic_ver"], f"...{j['meter_ic_ver'][-24:]}")
    before = ssh("uci -q get system.ntp.server")
    host, tz, srv = j["hostname"], j["timezone"], j["ntp_server"]
    post("?sys_save=1", headers={**CSRF, "Content-Type": "application/x-www-form-urlencoded"},
         body=f"hostname={host}&timezone={tz}&ntp_enabled=1&ntp_server={srv}")
    after = ssh("uci -q get system.ntp.server")
    check("T51", "Saving system settings unchanged keeps the NTP server list", before == after, f"{len(before.split())} -> {len(after.split())} servers")
    if before != after:
        ssh("uci -q delete system.ntp.server; " + "; ".join(f"uci add_list system.ntp.server='{s}'" for s in before.split()) + "; uci commit system; /etc/init.d/sysntpd restart")

    # --- schedules
    st, j, *_ = post(f"?sched_action=add&outlet={O}&action=off&time=03:07&days=1,2,3,4,5")
    mine = [s for s in j["schedules"] if s["outlet"] == O and s["time"] == "03:07"]
    check("T60", "Schedule can be added and listed", len(mine) == 1)
    if mine:
        _, j, *_ = post(f"?sched_action=toggle&id={mine[0]['id']}")
        check("T61", "Schedule can be paused", any(s["id"] == mine[0]["id"] and not s["enabled"] for s in j["schedules"]))
        _, j, *_ = post(f"?sched_action=del&id={mine[0]['id']}")
        check("T62", "Schedule can be deleted", all(s["id"] != mine[0]["id"] for s in j["schedules"]))

    # --- dead poller
    ssh("/etc/init.d/mfid stop"); time.sleep(12)
    st, j, *_ = get()
    flagged = st >= 500 or (j and (j.get("stale") is True or j.get("status") != "success"))
    check("T70", "Status is flagged stale when the polling daemon is dead", flagged, f"HTTP {st} status={j and j.get('status')} stale={j and j.get('stale')}")
    ssh("/etc/init.d/mfid start"); time.sleep(3)
    st, j, *_ = get()
    check("T71", "Status recovers when the daemon returns", st == 200 and j["status"] == "success" and not j.get("stale"))

    bad = [r for r in results if not r[2]]
    print(f"\n{len(results) - len(bad)}/{len(results)} passed")
    return len(bad)

sys.exit(main())
