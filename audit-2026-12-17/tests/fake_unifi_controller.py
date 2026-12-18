#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Minimal UniFi controller for testing mfi-mcalite on a real device (no real controller involved).

Usage: fake_unifi_controller.py DEVICE [UP6|USPPDUP]
The device reaches this script through an SSH reverse tunnel, so no firewall change is needed.
A second mfi-mcalite is started on the device with its own state files.
  UP6     : controller drives outlet 7, outlet 8 must copy it (--follow8 7)
  USPPDUP : controller drives UniFi outlet 12 (= our outlet 8), power readings must be present
Only outlets 7 and 8 are switched; both are restored. Extra ssh options: env MFI_SSH_OPTS.
"""
import os, hashlib, http.server, json, os, subprocess, sys, threading, time, struct
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
DEV = sys.argv[1]; MODEL = sys.argv[2] if len(sys.argv) > 2 else "UP6"
PDU = MODEL == "USPPDUP"; BASE = 4 if PDU else 0; W = 8          # W: our outlet that is watched
DRIVE = 8 + BASE if PDU else 7                                    # UniFi index the controller writes
SSH = ["ssh", "-o", "LogLevel=ERROR", "-o", "BatchMode=yes", *os.environ.get("MFI_SSH_OPTS", "").split()]
key = hashlib.md5(b"ubnt").digest(); NEWKEY = "00112233445566778899aabbccddeeff"
queue, informs, fails, badkey = [], [], 0, 0
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        global key, badkey
        b = self.rfile.read(int(self.headers["Content-Length"]))
        try: j = json.loads(AESGCM(key).decrypt(b[16:32], b[40:], b[:40]))
        except Exception:
            badkey += 1; self.send_response(400); self.send_header("Content-Length", "0"); self.end_headers(); return
        informs.append((time.time(), j))
        r = queue.pop(0) if queue else {"_type": "noop", "interval": 60}
        resp = json.dumps(r).encode()
        iv = os.urandom(16); hdr = b[:16] + iv + struct.pack(">II", 1, len(resp) + 16)
        out = hdr + AESGCM(key).encrypt(iv, resp, hdr)
        if r.get("cmd") == "set-adopt": key = bytes.fromhex(r["key"])      # later informs must use the new key
        self.send_response(200); self.send_header("Content-Length", str(len(out))); self.end_headers(); self.wfile.write(out)
def check(n, ok, d=""):
    global fails; fails += not ok; print(f"[{'PASS' if ok else 'FAIL'}] {n}" + (f"  -- {d}" if d != "" else ""), flush=True)
def ssh(c): return subprocess.run(SSH + ["root@" + DEV, c], capture_output=True, text=True, timeout=60).stdout.strip()
def row(j, n=None): return next(o for o in j["outlet_table"] if o["index"] == (W if n is None else n) + BASE)
def relay(j): return row(j)["relay_state"]
def wait(pred, t=45):
    end = time.time() + t
    while time.time() < end:
        if pred(): return True
        time.sleep(0.05)
    return False
kick = "kill -USR1 $(cat /tmp/mca-test.pid)"
srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H); port = srv.server_address[1]
threading.Thread(target=srv.serve_forever, daemon=True).start()
was = ssh("cat /proc/power/relay7 /proc/power/relay8").split()
ssh("for n in 7 8; do mfi-ctl set-lock $n off; mfi-ctl set-outlet $n off; done; rm -f /tmp/mca-test.*")
p = subprocess.Popen(SSH + ["-R", f"18098:127.0.0.1:{port}", "root@" + DEV,
    f"echo $$ > /tmp/mca-test.pid; exec mfi-mcalite --inform-url http://127.0.0.1:18098/inform --state-file /tmp/mca-test.state --status-file /tmp/mca-test.status --internet-host 192.0.2.1 "
    f"{'' if os.environ.get('MFI_REAL_REBOOT') else '--no-sys-actions'} --interval 60 --model {MODEL} {'' if PDU else '--follow8 7'} 2>/tmp/mca-test.log"],
    stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    ok = wait(lambda: informs)
    j = informs[0][1] if ok else {"outlet_table": []}
    check("agent informs with all outlets from the KV store", ok and len(j["outlet_table"]) == (20 if PDU else 8), len(j["outlet_table"]))
    if not ok: raise SystemExit(1)
    check(f"model is {MODEL} and not yet adopted", j["model"] == MODEL and j["default"] is True, f"{j['model']} default={j['default']}")
    if PDU:
        full = j["outlet_table"]; t = [o for o in full if 5 <= o["index"] <= 12]; rest = [o for o in full if not 5 <= o["index"] <= 12]
        check("PDU: all 20 outlets are listed in order; ours are 5..12 with capability 3 and no has_* flags",
              [o["index"] for o in full] == list(range(1, 21)) and all(o["outlet_caps"] == 3 and "has_relay" not in o for o in t))
        check("PDU: outlets this strip does not have (USB 1-4, AC 13-20) are reported switched off",
              len(rest) == 12 and all(o["relay_state"] is False for o in rest) and all(o["outlet_caps"] == 1 and "outlet_power" not in o for o in rest[:4])
              and all(o["outlet_caps"] == 3 and o["outlet_power"] == "0.00" for o in rest[4:]), json.dumps(rest[0]) + " ... " + json.dumps(rest[-1]))
        check("PDU: every outlet carries voltage, current, power and power factor",
              all(all(k in o for k in ("outlet_voltage", "outlet_current", "outlet_power", "outlet_power_factor")) for o in t), json.dumps(t[7]))
        check("PDU: sends the switch tables a PDU sends, no radio tables",
              "port_table" in j and "ethernet_table" in j and "radio_table" not in j and j["state"] == 1, f"state={j['state']}")
    else:
        check("UP6: outlets 1..8, capability says relay + metering", [o["index"] for o in j["outlet_table"]] == list(range(1, 9)) and row(j)["outlet_caps"] == 65539, row(j)["outlet_caps"])
    # --- adoption by the set-adopt command
    n = len(informs); queue.append({"_type": "cmd", "cmd": "set-adopt", "key": NEWKEY, "uri": "http://127.0.0.1:18098/inform"}); ssh(kick)
    ok = wait(lambda: not queue) and wait(lambda: len(informs) > n + 1, 30)
    check("set-adopt: agent switches to the new key and reports adopted", ok and informs[-1][1]["default"] is False, f"informs with a wrong key: {badkey}")
    if PDU: check("PDU: state becomes 4 once adopted", informs[-1][1].get("state") == 4, informs[-1][1].get("state"))
    time.sleep(1.5)
    def external(desc, cmd, want):
        n, t = len(informs), time.time(); ssh(cmd)
        ok = wait(lambda: len(informs) > n and relay(informs[-1][1]) == want, 40)
        check(desc, ok, f"{informs[-1][0] - t:.1f}s after the command was sent" if ok else "not reported (interval is 60 s)")
        return ok
    if external("change made elsewhere (CLI) is reported at once: ON", f"mfi-ctl set-outlet {W} on", True):
        ov = informs[-1][1].get("outlet_overrides") or []
        check("... and is offered to the controller as its new setting (outlet_overrides)",
              any(o["index"] == W + BASE and o["relay_state"] is True for o in ov), len(ov))
    time.sleep(1.2); external("... and OFF", f"mfi-ctl set-outlet {W} off", False)
    def command(desc, resp, want):
        n = len(informs); queue.append(resp); ssh(kick)
        wait(lambda: not queue); m = len(informs); wait(lambda: len(informs) > m, 20)
        hw = ssh(f"cat /proc/power/relay{W}"); j = informs[-1][1]
        check(desc, relay(j) == want and hw == str(int(want)), f"reported {relay(j)}, relay {hw}")
        return j
    other = 8 if not PDU else 7 + BASE       # UP6: the controller's own value for outlet 8 must be ignored
    sp = lambda v: {"_type": "setparam", "system_cfg": f"# outlet\noutlet.status=enabled\noutlet.{DRIVE}.relay_state={v}\n" +
                    ("" if PDU else "outlet.8.relay_state=disabled\n"), "interval": 60}
    time.sleep(1.2); j = command(f"controller switches UniFi outlet {DRIVE} ON -> our outlet {W} is ON", sp("enabled"), True)
    check("a controller action is not sent back as a local change", "outlet_overrides" not in j)
    if not PDU: check("UP6: outlet 7 is ON as well", ssh("cat /proc/power/relay7") == "1")
    time.sleep(1.2); ssh(f"mfi-ctl set-lock {W} on"); time.sleep(1.2)
    queue.append(sp("disabled")); ssh(kick); wait(lambda: not queue); time.sleep(2)
    check("controller cannot switch a locked outlet", ssh(f"cat /proc/power/relay{W}") == "1"); ssh(f"mfi-ctl set-lock {W} off")
    time.sleep(1.2); command("an unknown relay_state word changes nothing", sp("banana"), True)
    time.sleep(1.2); command("controller switches OFF", sp("disabled"), False)
    if PDU:
        before = ssh("cat /proc/power/relay[1-8] | tr -d '\\n'"); n = len(informs)
        queue.append({"_type": "setparam", "system_cfg": "".join(f"outlet.{i}.relay_state=enabled\n" for i in (1, 2, 3, 4, 13, 14, 20)), "interval": 60}); ssh(kick)
        wait(lambda: not queue); wait(lambda: len(informs) > n + 1, 20); after = ssh("cat /proc/power/relay[1-8] | tr -d '\\n'")
        rest = [o for o in informs[-1][1]["outlet_table"] if not 5 <= o["index"] <= 12]
        check("PDU: switching outlets 1-4 / 13-20 ON changes no relay and they stay reported off", before == after and all(o["relay_state"] is False for o in rest), f"{before} -> {after}")
    # --- power cycle command
    ssh(f"mfi-ctl set-outlet {W} on; mfi-ctl set-outlet 7 on"); time.sleep(3)
    queue.append({"_type": "cmd", "cmd": "relayctl", "outlet_table": [{"index": DRIVE}], "time": str(int(time.time() * 1000))}); ssh(kick)
    wait(lambda: not queue); seen_off = wait(lambda: ssh(f"cat /proc/power/relay{W}") == "0", 8); back = wait(lambda: ssh(f"cat /proc/power/relay{W}") == "1", 25)
    check("relayctl power-cycles the outlet (off, then on again)", seen_off and back, f"off seen={seen_off} back on={back}")
    if PDU:
        # --- power cycle on internet loss, the way the PDU firmware does it:
        # the device reports "internet", the controller answers a loss with relayctl + timeout (seconds)
        ok = wait(lambda: informs[-1][1].get("internet") is False, 100)
        check("PDU: an unreachable test host is reported as internet: false (after 2 failed pings)", ok, informs[-1][1].get("internet"))
        t0 = time.time(); queue.append({"_type": "cmd", "cmd": "relayctl", "outlet_table": [{"index": DRIVE}], "timeout": 12}); ssh(kick)
        wait(lambda: not queue); seen_off = wait(lambda: ssh(f"cat /proc/power/relay{W}") == "0", 8)
        back = wait(lambda: ssh(f"cat /proc/power/relay{W}") == "1", 30); took = time.time() - t0
        check("PDU: relayctl with timeout 12 holds the outlet off about 12 s, then switches it on again", seen_off and back and 9 <= took <= 22, f"off seen={seen_off} back on={back} after {took:.0f} s")
    # --- Locate, LED on/off, brightness, night mode, restart (the test agent only logs a restart)
    led = lambda: ssh("cat /sys/class/leds/blue:status/brightness; cat /sys/class/leds/blue:status/trigger | grep -o '\\[.*\\]'").split()
    def send(resp, cond, t=12):
        queue.append(resp); ssh(kick); wait(lambda: not queue); return wait(cond, t)
    led0 = led()
    ok = send({"_type": "cmd", "cmd": "set-locate"}, lambda: informs[-1][1]["locating"] is True and led()[1] == "[timer]")
    check("Locate: LED blinks and the agent reports locating: true", ok, led())
    ok = send({"_type": "cmd", "cmd": "unset-locate"}, lambda: informs[-1][1]["locating"] is False and led() == ["1", "[none]"])
    check("Locate off: LED steady again, locating: false", ok, led())
    ok = send({"_type": "cmd", "cmd": "locate"}, lambda: led()[1] == "[timer]") and send({"_type": "cmd", "cmd": "unlocate"}, lambda: led()[1] == "[none]")
    check("older command names locate / unlocate are understood too", ok, led())
    cfg = lambda mg="", sy="": {"_type": "setparam", "mgmt_cfg": mg, "system_cfg": sy, "interval": 60}
    ok = send(cfg("led_enabled=false\n"), lambda: led()[0] == "0")
    back = send(cfg("led_enabled=true\n"), lambda: led()[0] == "1")
    check("LED switched off and on by the controller (led_enabled)", ok and back, f"off={ok} on={back}")
    ok = send(cfg(sy="lcm.brightness=0\n"), lambda: led()[0] == "0")
    back = send(cfg(sy="lcm.brightness=60\n"), lambda: led()[0] == "1")
    check("Brightness 0 switches the LED off, 60 switches it on (the LED cannot dim)", ok and back, f"off={ok} on={back}")
    hm = ssh("date +%H:%M").split(":"); now_m = int(hm[0]) * 60 + int(hm[1]); f = lambda m: "%02d:%02d" % ((m % 1440) // 60, m % 60)
    ok = send(cfg(sy=f"lcm.night_mode_begins={f(now_m - 60)}\nlcm.night_mode_ends={f(now_m + 60)}\n"), lambda: led()[0] == "0")
    out = send(cfg(sy=f"lcm.night_mode_begins={f(now_m + 120)}\nlcm.night_mode_ends={f(now_m + 180)}\n"), lambda: led()[0] == "1")
    kept = "night_begin=%d" % ((now_m + 120) % 1440) in ssh("cat /tmp/mca-test.state")
    send(cfg(sy="lcm.night_mode_enabled=disabled\n"), lambda: "night_begin=-1" in ssh("cat /tmp/mca-test.state"))
    check("Night mode: LED off inside the night hours, on outside them, hours are remembered", ok and out and kept, f"inside off={ok} outside on={out} saved={kept}")
    if os.environ.get("MFI_REAL_REBOOT"):      # really restart the strip, then stop: the test agent is gone
        up0 = float(ssh("cut -d' ' -f1 /proc/uptime")); queue.append({"_type": "reboot", "reboot_type": "soft"}); ssh(kick)
        def rebooted():
            try: return float(ssh("cut -d' ' -f1 /proc/uptime")) < 120
            except Exception: return False
        time.sleep(15); ok = wait(rebooted, 240)
        check("REAL restart from the controller: the strip restarted", ok, f"uptime before {up0:.0f} s")
        print("relays after restart:", ssh("cat /proc/power/relay[1-8] | tr -d '\\n'")); p.terminate(); os._exit(0 if ok else 1)
    ok = send({"_type": "reboot", "reboot_type": "soft"}, lambda: "reboot requested" in ssh("cat /tmp/mca-test.log"))
    check("Restart from the controller is understood (test agent logs it instead of restarting)", ok)
        # --- Forget on Network 11: a reply of type setdefault
    n = len(informs); queue.append({"_type": "setdefault", "server_time_in_utc": "0"}); ssh(kick); wait(lambda: not queue)
    key = hashlib.md5(b"ubnt").digest()
    ok = wait(lambda: len(informs) > n + 1 and informs[-1][1]["default"] is True, 40)
    check("Forget (setdefault reply): agent returns to the default key, ready to be adopted again", ok, f"informs with a wrong key: {badkey}")
finally:
    ssh(f"kill $(cat /tmp/mca-test.pid); rm -f /tmp/mca-test.*; for n in 7 8; do mfi-ctl set-lock $n off; done; "
        f"mfi-ctl set-outlet 7 {'on' if was[0] == '1' else 'off'}; mfi-ctl set-outlet 8 {'on' if was[1] == '1' else 'off'}"); p.terminate()
print(f"{'ALL PASSED' if not fails else str(fails) + ' FAILED'} ({MODEL})")
sys.exit(fails)
