#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests for mfid / mfi-ctl / mfi-mcalite's hardware owner, using a fake /proc tree.

Builds the sources with ASan+UBSan. No device needed. Covers what must not be provoked
on real hardware: over-current, crashes while an outlet is OFF, mPort boards, bad input.
"""
import json, os, random, signal, socket, subprocess, sys, tempfile, time, threading
_OV_SRC = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../openwrt-overlay/package/mfi/mfi-tools/src"))
_OW_SRC = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../openwrt/package/mfi/mfi-tools/src"))
SRC = _OV_SRC if os.path.isdir(_OV_SRC) else _OW_SRC
tmp = tempfile.mkdtemp(prefix="mfi-host-")
fails = 0

def check(name, ok, detail=""):
    global fails
    fails += not ok
    print(f"[{'PASS' if ok else 'FAIL'}] {name}" + (f"  -- {detail}" if detail != "" else ""), flush=True)

for b in ("mfid", "mfi-ctl"):
    subprocess.check_call(["gcc", "-std=c99", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                           "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                           "-o", f"{tmp}/{b}", f"{SRC}/{b}.c"])

class Rig:
    def __init__(self, outlets=8, mport=False, dimmer=False, defaults="", state="", args=(), locks=None):
        self.d = tempfile.mkdtemp(dir=tmp); self.p = self.d + "/proc"
        for x in ("power", "gpio", "analog"): os.makedirs(f"{self.p}/{x}")
        os.makedirs(self.d + "/energy")
        for i in range(1, outlets + 1):
            for k, v in dict(relay=0, lock=0, enabled=1, raw_v_rms=int(120 * 2**22), raw_i_rms=0,
                             raw_active_pwr=0, cf_count=0, clear_ae=0).items(): self.w(f"power/{k}{i}", v)
        if dimmer: self.w("power/dimmer_value1", 30); self.w("power/dimmer_mode1", "dimmer")
        if mport:
            self.w("gpio/sr_val", "0x000002")
            for o in "output11 output21 output12 output22 output13 outputpower1 outputpower2 outputpower3".split(): self.w("gpio/" + o, 0)
            for n, o in enumerate("input11 input21 input12 input22 input13".split(), 1): self.w("gpio/" + o, n % 2); self.w(f"gpio/counter{n}", n * 10)
            for n in range(1, 5): self.w(f"analog/ai{n}", f"{n}.5"); self.w(f"analog/gain{n}", 1); self.w(f"analog/rate{n}", 16)
        open(self.d + "/defaults", "w").write(defaults); open(self.d + "/state", "w").write(state)
        if locks is not None: open(self.d + "/locks", "w").write(locks)
        self.args = list(args); self.start()
    def w(self, f, v): open(f"{self.p}/{f}", "w").write(f"{v}\n")
    def r(self, f): return open(f"{self.p}/{f}").read().strip()
    def start(self):
        d = self.d
        self.err = open(d + "/stderr", "a")
        self.proc = subprocess.Popen([tmp + "/mfid", "--proc-root", self.p, "--data-dir", d + "/energy", "--power-on-file", d + "/defaults",
            "--state-file", d + "/state", "--lock-file", d + "/locks", "--boot-sentinel", d + "/sentinel", "--led-dir", d, "--wd-status-file", d + "/wd", "--cache-json", d + "/j",
            "--cache-kv", d + "/kv", "--sys-cache", d + "/sys", "--sock", d + "/s", "--cycle-marker", d + "/cyc", "--interval", "1"] + self.args, stderr=self.err)
        for _ in range(100):
            if os.path.exists(d + "/s") and os.path.exists(d + "/j"): return
            time.sleep(0.02)
        raise SystemExit("mfid did not start: " + open(d + "/stderr").read())
    def cmd(self, line, raw=False):
        s = socket.socket(socket.AF_UNIX); s.settimeout(3); s.connect(self.d + "/s")
        s.sendall(line if raw else line.encode() + b"\n"); s.shutdown(socket.SHUT_WR)
        out = b""
        while (c := s.recv(500)): out += c
        return out.decode()
    def js(self): return json.load(open(self.d + "/j"))
    def ctl(self, *a): return subprocess.run([tmp + "/mfi-ctl", "--sock", self.d + "/s", "--kv-json", self.d + "/j", *a], capture_output=True, text=True)
    def stop(self, sig=signal.SIGTERM):
        self.proc.send_signal(sig); self.rc = self.proc.wait(5); self.err.close()
        return open(self.d + "/stderr").read()

# --- commands, locks, read-your-writes
r = Rig()
check("switch is acknowledged", r.cmd("set-outlet 3 on") == "ok" and r.r("power/relay3") == "1")
check("KV store is fresh when the ack arrives", r.js()["sensors"][2]["relay"] == 1)
r.cmd("set-lock 3 on")
check("locked outlet refuses OFF", r.cmd("set-outlet 3 off").startswith("err 409") and r.r("power/relay3") == "1")
r.cmd("set-lock 4 on")
check("locked outlet refuses ON", r.cmd("set-outlet 4 on").startswith("err 409") and r.r("power/relay4") == "0")
check("locked outlet refuses power cycle", r.cmd("cycle 3").startswith("err 409"))
a = r.cmd("set-outlet all on")
check("'all' switches unlocked outlets and names the skipped ones", a == "err 409 Locked outlets were skipped: 4" and r.r("power/relay8") == "1", a)
bad = ["", "x", "set-outlet", "set-outlet 0 on", "set-outlet 9 on", "set-outlet 1 maybe", "set-outlet 1", "set-lock 1 banana", "set-outlet all toggle",
       "cycle", "set-dimmer 1 50", "set-dimmer 1 101", "set-output output11 12", "set-output ../x 0", "set-serial RS485", "a b c d e f", "set-outlet 1 on extra", "refresh now"]
check("every malformed command is refused", all(r.cmd(b).startswith("err 4") for b in bad), [b for b in bad if not r.cmd(b).startswith("err 4")])
rnd = random.Random(1)
for _ in range(400):
    try: r.cmd(bytes(rnd.randrange(256) for _ in range(rnd.randrange(300))) + b"\n", raw=True)
    except OSError: pass
check("survives 400 random binary commands", r.proc.poll() is None)
s = socket.socket(socket.AF_UNIX); s.connect(r.d + "/s")      # client that never sends anything
t = time.time(); ok = r.cmd("refresh") == "ok"; dt = time.time() - t
check("a silent client cannot block the daemon", ok and dt < 1, f"{dt:.2f}s"); s.close()
errs = []
def hammer(p):
    for i in range(15):
        st = "on" if i % 2 else "off"
        if r.cmd(f"set-outlet {p} {st}") != "ok" or r.js()["sensors"][p-1]["relay"] != i % 2: errs.append(p)
r.cmd("set-lock 3 off"); r.cmd("set-lock 4 off")
th = [threading.Thread(target=hammer, args=(p,)) for p in range(1, 9)]; [x.start() for x in th]; [x.join() for x in th]
check("120 concurrent switches: no loss, no stale read", not errs, len(errs))

# --- power cycle
r.cmd("set-outlet 2 on"); time.sleep(0.1); saved = open(r.d + "/state").read()
check("cycle turns OFF", r.cmd("cycle 2") == "ok" and r.r("power/relay2") == "0" and r.js()["sensors"][1]["cycling"])
check("temporary OFF is not saved as last state", "2=1" in open(r.d + "/state").read())
check("locking during a cycle is refused", r.cmd("set-lock 2 on").startswith("err 409"))
time.sleep(2.3); check("cycle turns back ON after 2 s", r.r("power/relay2") == "1" and not r.js()["sensors"][1]["cycling"])
r.cmd("cycle 2"); r.cmd("set-outlet 2 off"); time.sleep(2.4)
check("explicit OFF cancels a running cycle", r.r("power/relay2") == "0")
r.cmd("set-outlet 2 on"); r.cmd("cycle 2"); r.stop(signal.SIGKILL); r.start(); time.sleep(0.1)
check("crash during a cycle: outlet is ON after restart", r.r("power/relay2") == "1")
r.cmd("cycle 2"); log = r.stop()
check("clean stop during a cycle leaves the outlet ON", r.r("power/relay2") == "1" and r.rc == 0)
check("no sanitizer report", "Sanitizer" not in log and "runtime error" not in log, log[-200:] if "anitizer" in log else "")
o = r.ctl("--cgi", "status", "--json"); body = json.loads(o.stdout.split("\n\n", 1)[1])
check("fresh KV is served as success", body["status"] == "success" and not body["stale"])
time.sleep(7.5); o = r.ctl("--cgi", "status", "--json"); body = json.loads(o.stdout.split("\n\n", 1)[1])
check("KV of a dead daemon is flagged stale", body["status"] == "stale" and body["stale"] and body["age_ms"] > 7000, body["age_ms"])
o = r.ctl("--cgi", "set-outlet", "1", "on"); check("API switch without daemon is a 503", "Status: 503" in o.stdout)
os.unlink(r.d + "/j"); o = r.ctl("--cgi", "status", "--json"); check("missing KV is a 503", "Status: 503" in o.stdout and json.loads(o.stdout.split("\n\n", 1)[1])["sensors"] == [])

# --- protection
r = Rig(args=["--max-amps", "10"]); r.cmd("set-outlet 1 on"); r.cmd("set-outlet 2 on")
r.w("power/raw_i_rms1", int(12 * 2**24)); time.sleep(1.3); r.w("power/raw_i_rms1", 0); r.cmd("refresh")
j = r.js()["sensors"]
check("over-current switches OFF, locks and flags only that outlet", r.r("power/relay1") == "0" and j[0]["lock"] == 1 and j[0]["tripped"] and j[1]["relay"] == 1)
a = r.cmd("set-outlet 1 on"); check("tripped outlet cannot be re-energized", "over-current" in a and r.r("power/relay1") == "0", a)
r.cmd("set-lock 1 off"); check("after unlocking it can", r.cmd("set-outlet 1 on") == "ok" and not r.js()["sensors"][0]["tripped"])
r.w("power/raw_i_rms1", int(6 * 2**24)); r.w("power/raw_i_rms2", int(7 * 2**24)); r.cmd("refresh")
check("strip total over limit trips the largest load", r.r("power/relay2") == "0" and r.r("power/relay1") == "1"); r.stop()

# --- locks survive a reboot
r = Rig(args=["--max-amps", "10"]); r.cmd("set-outlet 1 on"); r.cmd("set-lock 2 on")
r.w("power/raw_i_rms1", int(12 * 2**24)); time.sleep(1.3); r.w("power/raw_i_rms1", 0); r.cmd("refresh")
saved = open(r.d + "/locks").read(); check("trip and user lock are written to the lock file", saved == "1=2\n2=1\n", repr(saved)); r.stop()
r = Rig(defaults="1=on\n2=on\n3=on\n", locks=saved)          # fresh /proc and no boot marker = a reboot
j = r.js()["sensors"]
check("after a reboot the tripped outlet is OFF, locked and still flagged", r.r("power/relay1") == "0" and r.r("power/lock1") == "1" and j[0]["tripped"])
check("after a reboot a user lock is back and the outlet is not switched by the boot default", r.r("power/lock2") == "1" and r.r("power/relay2") == "0" and not j[1]["tripped"])
check("an unlocked outlet still gets its boot default", r.r("power/relay3") == "1")
check("the tripped outlet still refuses ON", r.cmd("set-outlet 1 on").startswith("err 409"))
r.cmd("set-lock 1 off"); r.cmd("set-lock 2 off"); check("unlocking clears the lock file", open(r.d + "/locks").read() == "", repr(open(r.d + "/locks").read()))
r.stop(); r.start(); check("daemon restart keeps nothing locked after the unlock", r.r("power/lock1") == "0" and not r.js()["sensors"][0]["tripped"]); r.stop()

# --- energy
r = Rig(); r.cmd("refresh"); r.w("power/cf_count1", 100); r.cmd("refresh")
check("monthly energy is live, before any flash write", r.js()["sensors"][0]["monthly_wh"] == 31.25 and not os.listdir(r.d + "/energy"))
r.stop(); f = os.listdir(r.d + "/energy"); check("energy is flushed on stop", len(f) == 1 and float(open(f"{r.d}/energy/{f[0]}").read()) == 31.25)
r.start(); r.w("power/cf_count1", 104); r.cmd("refresh"); check("energy continues after restart", r.js()["sensors"][0]["monthly_wh"] == 32.5, r.js()["sensors"][0]["monthly_wh"]); r.stop()

# --- boot defaults, flash wear
r = Rig(defaults="1=on\n2=off\n3=last\n4=last\n", state="".join(f"{i}={int(i==3)}\n" for i in range(1, 9)))
check("power-on defaults on/off/last", [r.r(f"power/relay{i}") for i in (1, 2, 3, 4)] == ["1", "0", "1", "0"])
time.sleep(0.2); m = os.stat(r.d + "/state").st_mtime_ns; r.stop(); r.start(); time.sleep(0.3)
check("restart without a change does not rewrite flash", os.stat(r.d + "/state").st_mtime_ns == m); r.stop()

# --- other boards
r = Rig(outlets=0, mport=True); j = r.js()
check("mPort board: analog, outputs and inputs are in the KV store", j["sensors"] == [] and j["analog"][3]["volts"] == 4.5 and j["mport_inputs"]["input13"] == {"state": 1, "counter": 50} and j["mport_outputs"]["outputpower3"] == 0)
check("mPort output can be set", r.cmd("set-output output11 12") == "ok" and r.js()["mport_outputs"]["output11"] == 12)
check("mPort has no outlets", r.cmd("set-outlet 1 on").startswith("err 404") and r.cmd("set-outlet all on").startswith("err 404")); r.stop()
r = Rig(outlets=1, dimmer=True)
check("dimmer board", r.cmd("set-dimmer 1 75 dimmer") == "ok" and r.js()["sensors"][0]["dimmer_level"] == 75 and r.cmd("set-outlet 2 on").startswith("err 404"))
log = r.stop(); check("no sanitizer report (2)", "anitizer" not in log)
print(f"\n{'ALL PASSED' if not fails else str(fails) + ' FAILED'}"); sys.exit(fails)
