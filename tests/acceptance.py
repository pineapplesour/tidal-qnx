#!/usr/bin/env python3
"""
Tidal acceptance tests - run from the host against a running QNX target.

    python3 tests/acceptance.py [--url http://127.0.0.1:8080] [--report docs/test-report.md]

Every test drives the real system through the same HTTP API the dashboard uses,
records the live 250 Hz waveform from /stream, and judges the result from the
numbers measured on the QNX target. Python standard library only.
"""
import argparse, json, math, os, sys, threading, time, urllib.request
from datetime import datetime, timezone

ALM = {1: "HIGH_PRESSURE", 2: "LOW_VT", 4: "APNEA", 8: "DISCONNECT", 16: "OCCLUSION",
       32: "SENSOR", 64: "CONTROLLER", 128: "DRIVER", 256: "NO_VENT"}


class Target:
    def __init__(self, url):
        self.url = url.rstrip("/")
        self.frames = []            # [t_ms, paw, flow, vol, target, phase, owner, jitter_us]
        self.lock = threading.Lock()
        threading.Thread(target=self._stream, daemon=True).start()

    def _stream(self):
        while True:
            try:
                with urllib.request.urlopen(self.url + "/stream", timeout=10) as r:
                    for line in r:
                        if not line.startswith(b"data: "):
                            continue
                        m = json.loads(line[6:])
                        with self.lock:
                            self.frames.extend(m["w"])
                            if len(self.frames) > 60000:
                                del self.frames[:20000]
            except Exception:
                time.sleep(0.5)

    def state(self):
        for attempt in range(3):          # the VM can stall for seconds when the host is busy
            try:
                with urllib.request.urlopen(self.url + "/api/state", timeout=10) as r:
                    return json.loads(r.read())
            except (TimeoutError, OSError) as e:
                print(f"  (state request failed: {e}; retrying)", flush=True)
                if attempt == 2:
                    raise

    def post(self, path):
        req = urllib.request.Request(self.url + path, method="POST")
        try:
            with urllib.request.urlopen(req, timeout=10) as r:
                return json.loads(r.read())
        except urllib.error.HTTPError as e:
            return json.loads(e.read())

    def now_ms(self):
        with self.lock:
            return self.frames[-1][0] if self.frames else 0

    def window(self, t0, t1=None):
        with self.lock:
            return [f for f in self.frames if f[0] >= t0 and (t1 is None or f[0] <= t1)]

    def wait_until(self, pred, timeout):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            s = self.state()
            if pred(s):
                return s
            time.sleep(0.05)
        return None


def alarms(s):
    return "|".join(n for b, n in ALM.items() if s["alarms"] & b) or "none"


def baseline(t):
    t.post("/api/patient?fault=none&effort=0&r=10&c=40")
    t.post("/api/settings?pinsp=15&peep=5&rate=15&ti=1&trig=2&rise=120&ppeak=35&vtlow=250&apnea=20")
    t.post("/api/action?do=storm_off")
    t.post("/api/action?do=rt_on")
    t.post("/api/action?do=guard_on")
    t.post("/api/action?do=resume")
    t.wait_until(lambda s: s["driving"] == 1, 6)
    time.sleep(8.5)                     # let two full breaths pass
    t.post("/api/action?do=ack")


def run(t):
    res = []

    def check(name, ok, detail):
        res.append((name, ok, detail))
        print(("PASS " if ok else "FAIL ") + name + "  -  " + detail, flush=True)

    # ---------------------------------------------------------------- 1
    baseline(t)
    s = t.state()
    b = s["breath"]
    # single-compartment model: VT = C * Pinsp * (1 - exp(-(Ti - rise/2) / RC))
    rc = 10 * 0.040
    vt_model = 40 * 15 * (1 - math.exp(-(1.0 - 0.06) / rc))
    check("Steady state: delivered breath matches the lung model",
          abs(b["vt"] - vt_model) / vt_model < 0.10 and abs(b["peep"] - 5) < 0.5 and abs(b["rr"] - 15) < 0.6
          and s["alarms"] == 0,
          f"VTe {b['vt']:.0f} mL (model {vt_model:.0f}), PEEP {b['peep']:.1f}, RR {b['rr']:.1f}, alarms {alarms(s)}")

    # ---------------------------------------------------------------- 2
    baseline(t)
    s0 = t.state()
    tk0, rs0 = s0["guard"]["takeovers"], s0["guard"]["restarts"]
    # kill in the middle of inspiration
    t.wait_until(lambda s: s["breath"]["phase"] == 1, 5)
    time.sleep(0.3)
    h0 = t.state()["guard"]["handovers"]
    tkill = t.now_ms()
    t.post("/api/action?do=kill")
    s1 = t.wait_until(lambda s: s["guard"]["handovers"] > h0, 3)
    gap_take = s1["guard"]["gap_us"] / 1000 if s1 else 99
    back = t.wait_until(lambda s: s["guard"]["takeovers"] > tk0 and s["guard"]["restarts"] > rs0
                        and s["driving"] == 1, 8)
    gap_back = back["guard"]["gap_us"] / 1000 if back else 99
    time.sleep(6)
    w = t.window(tkill - 200, tkill + 4000)
    guard_frames = [f for f in w if f[6] == 2]
    nobody = [f for f in w if f[6] == 0]
    ref = t.window(tkill - 8000, tkill - 300)
    err = lambda fr: sum(abs(f[1] - f[4]) for f in fr) / max(len(fr), 1)
    s = t.state()
    pmin, pmin_ref = min(f[1] for f in w), min((f[1] for f in ref), default=0)
    ok = back is not None and gap_take < 5 and gap_back < 5 and not nobody and guard_frames and \
        pmin >= pmin_ref - 0.5 and not (s["alarms"] & 2)
    check("Kill -9 the controller mid-inspiration",
          ok, f"actuator gap {gap_take:.2f} ms at the takeover and {gap_back:.2f} ms at the hand-back, guard drove for {len(guard_frames)*4} ms "
              f"(mean |P - target| {err(guard_frames):.2f} cmH2O vs {err(ref):.2f} under ventd), "
              f"lowest pressure {pmin:.1f} cmH2O (before the kill {pmin_ref:.1f}), "
              f"sampled frames (every 4 ms) with nobody driving: {len(nobody)}, next breath VTe {s['breath']['vt']:.0f} mL, "
              f"alarms {alarms(s)}")

    # ---------------------------------------------------------------- 3
    baseline(t)
    s0 = t.state()
    t.post("/api/action?do=hang")
    t0 = time.monotonic()
    s1 = t.wait_until(lambda s: s["driving"] == 2, 3)
    t1 = time.monotonic() - t0
    s2 = t.wait_until(lambda s: s["guard"]["restarts"] > s0["guard"]["restarts"] and s["driving"] == 1, 8)
    t2 = time.monotonic() - t0
    check("Freeze the controller (SIGSTOP): detected, killed, replaced",
          s1 is not None and s2 is not None,
          f"guard ventilating within {t1:.2f} s (20 ms heartbeat timeout + API polling), frozen ventd "
          f"pid {s0['pids']['ventd']} killed after 2 s and replaced by pid {s2['pids']['ventd'] if s2 else '-'} "
          f"{t2:.1f} s after the freeze")

    # ---------------------------------------------------------------- 4
    baseline(t)
    t.wait_until(lambda s: not (s["alarms"] & 8), 5)   # start from a state without the alarm
    pre = t.state()
    t.post("/api/patient?fault=disconnect")
    t0 = time.monotonic()
    s = t.wait_until(lambda s: s["alarms"] & 8, 5)
    if os.environ.get("TIDAL_DEBUG"):
        print("DBG pre", pre["alarms"], pre["patient"], "at", s and s["alarms"], s and s["patient"], flush=True)
    d_detect = time.monotonic() - t0
    t.post("/api/patient?fault=none")
    s2 = t.wait_until(lambda s: not (s["alarms"] & 8), 8)
    time.sleep(8.5)
    s3 = t.state()
    check("Circuit disconnect: alarm, then clean recovery",
          s is not None and s2 is not None and s3["breath"]["ppeak"] < 25,
          f"DISCONNECT after {d_detect:.1f} s, cleared after reconnect, next Ppeak {s3['breath']['ppeak']:.1f} cmH2O")

    # ---------------------------------------------------------------- 5
    baseline(t)
    t.post("/api/patient?fault=occlusion")
    t0 = time.monotonic()
    s = t.wait_until(lambda s: s["alarms"] & 16, 10)
    check("Airway occlusion", s is not None,
          f"OCCLUSION after {time.monotonic()-t0:.1f} s (VTe {s['breath']['vt'] if s else -1:.0f} mL)")
    t.post("/api/patient?fault=none")

    # ---------------------------------------------------------------- 6
    baseline(t)
    t.post("/api/patient?fault=stuck")
    t0 = time.monotonic()
    s = t.wait_until(lambda s: s["alarms"] & 32, 3)
    check("Frozen pressure sensor", s is not None, f"SENSOR after {time.monotonic()-t0:.2f} s")
    t.post("/api/patient?fault=none")

    # ---------------------------------------------------------------- 7
    baseline(t)
    t.post("/api/patient?effort=6&ebpm=22")
    time.sleep(12)
    s = t.state()
    check("Spontaneous effort triggers assisted breaths",
          s["breath"]["trig"] == 1 and abs(s["breath"]["rr"] - 22) < 1.5,
          f"RR {s['breath']['rr']:.1f}/min (set 15, patient 22), last breath patient-triggered: {bool(s['breath']['trig'])}")
    t.post("/api/patient?effort=0")

    # ---------------------------------------------------------------- 8
    baseline(t)
    r1 = t.post("/api/settings?ti=3&rate=30")        # I:E impossible
    r2 = t.post("/api/settings?pinsp=45")             # above the safe range
    r3 = t.post("/api/settings?peep=8")
    time.sleep(9)
    s = t.state()
    check("ventd validates settings sent by message passing",
          not r1["ok"] and not r2["ok"] and r3["ok"] and abs(s["breath"]["peep"] - 8) < 0.6,
          f"Ti 3 s at 30/min refused, Pinsp 45 refused, PEEP 8 accepted -> measured {s['breath']['peep']:.1f}")

    # ---------------------------------------------------------------- 9
    def loop_window(sec):
        t.post("/api/action?do=reset_stats")
        a = t.state()
        time.sleep(sec)
        b = t.state()
        hz = (b["timing"]["cycles"] - a["timing"]["cycles"]) / ((b["now_ms"] - a["now_ms"]) / 1000)
        h = b["timing"]["hist"]
        tot = sum(h) or 1
        acc, p99 = 0, None
        for i, v in enumerate(h):
            acc += v
            if acc >= 0.99 * tot:
                p99 = (i + 1) * 8
                break
        return hz, p99, b["timing"]["skipped"], b["guard"]["takeovers"] - a["guard"]["takeovers"]

    baseline(t)
    idle = loop_window(15)
    t.post("/api/action?do=storm_on")
    time.sleep(1)
    storm = loop_window(15)
    check("Real-time priority shields the 1 kHz loop from a CPU + IPC storm",
          storm[0] > 0.97 * idle[0] and storm[3] == 0,
          f"idle {idle[0]:.0f} Hz (p99 jitter <= {idle[1]} us); storm at priority 10 with the loop at FIFO 50: "
          f"{storm[0]:.0f} Hz (p99 <= {storm[1]} us), {storm[3]} guard takeovers")

    # ---------------------------------------------------------------- 10
    s0 = t.state()
    tk0, h0 = s0["guard"]["takeovers"], s0["guard"]["handovers"]
    t_demote = t.now_ms()
    t.post("/api/action?do=rt_off")
    taken = t.wait_until(lambda s: s["guard"]["takeovers"] > tk0 and s["driving"] == 2 and s["guard"]["handovers"] > h0, 3)
    gap_starved = taken["guard"]["gap_us"] / 1000 if taken else 99
    t_taken = t.now_ms()
    time.sleep(0.5)
    degraded = loop_window(10)
    s = t.state()
    w = t.window(t_taken + 500, t.now_ms())
    guard_share = sum(1 for f in w if f[6] == 2) / max(len(w), 1)
    t.post("/api/action?do=rt_on")
    back = t.wait_until(lambda s: s["driving"] == 1, 10)
    t.post("/api/action?do=storm_off")
    check("A starved controller is detected and covered by the guard",
          degraded[0] < 0.5 * storm[0] and taken is not None and "too slow" in s["guard"]["why"]
          and guard_share > 0.95 and abs(s["breath"]["vt"] - vt_model) / vt_model < 0.10 and back is not None,
          f"the guard demoted ventd's control thread from outside (SchedSet, ventd not involved) to the storm's priority; it runs at {degraded[0]:.0f} Hz; guard took over "
          f"{(t_taken - t_demote) / 1000:.1f} s later (\"{s['guard']['why']}\"; blower without a command for {gap_starved:.2f} ms at the takeover, the starved loop's last cycle included), drove {guard_share * 100:.0f}% of "
          f"the next 10 s, VTe {s['breath']['vt']:.0f} mL; control handed back after priority restored: "
          f"{back is not None}")

    # ---------------------------------------------------------------- 11
    baseline(t)
    t.post("/api/action?do=guard_off")
    tkill = t.now_ms()
    t.post("/api/action?do=kill")
    nov = t.wait_until(lambda s: s["driving"] == 0 and s["alarms"] & 256, 1)
    t_nov = t.now_ms() - tkill
    time.sleep(4)
    w = t.window(tkill + 1500, tkill + 4000)
    pmin = min((f[1] for f in w), default=99)
    vol = max((f[3] for f in w), default=99)
    t.post("/api/action?do=guard_on")
    s = t.wait_until(lambda s: s["driving"] == 1, 8)
    cleared = s is not None and not (s["alarms"] & 256)
    check("Without the guard a dead controller means no ventilation (and re-arming recovers)",
          pmin < 1.0 and s is not None and nov is not None and vol < 1 and cleared,
          f"NO VENTILATION alarm (nobody drives the blower) raised: {nov is not None} (seen {t_nov} ms after the kill); "
          f"airway pressure fell to {pmin:.1f} cmH2O (simulated hardware watchdog stopped the blower); volume trace "
          f"held at {vol:.0f} mL instead of the last breath's; re-armed guard restored ventilation: {s is not None}, "
          f"NO VENTILATION cleared: {cleared}")

    # ---------------------------------------------------------------- 12
    baseline(t)
    r = t.post("/api/action?do=rogue")
    time.sleep(1)
    s = t.state()
    check("An unprivileged process cannot write the shared state, signal the controller or take the blower",
          r.get("blocked") is True and r.get("uid", 0) != 0 and r.get("guard_hello") == "EPERM"
          and s["driving"] == 1 and s["alarms"] == 0,
          f"tidal-web runs as uid {r.get('uid')}: opening /tidal_state for writing -> {r.get('shm_write')}, "
          f"kill(ventd) -> {r.get('signal_ventd')}, SET_OWNER -> {r.get('set_owner')}, "
          f"REGISTER_GUARD -> {r.get('register_guard')}, blower command rejected: {r.get('blower_cmd_rejected')}, "
          f"hello to the guard as the controller -> {r.get('guard_hello')}; ventd kept control, alarms {alarms(s)}")

    # ---------------------------------------------------------------- 13
    baseline(t)
    s0 = t.state()
    g0, tk0 = s0["pids"]["guard"], s0["guard"]["takeovers"]
    tc = t.now_ms()
    m0 = time.monotonic()
    t.post("/api/action?do=crash_guard")
    s1 = t.wait_until(lambda s: s["pids"]["guard"] not in (0, g0), 6)
    t_reg = time.monotonic() - m0
    w = t.window(tc, t.now_ms())
    owners = {f[6] for f in w}
    for _ in range(20):                 # the new guard knows ventd once ventd has said hello to it
        if t.post("/api/action?do=kill").get("ok"):
            break
        time.sleep(0.1)
    s2 = t.wait_until(lambda s: s["guard"]["takeovers"] > tk0 and s["driving"] == 1 and s["guard"]["state"] == 0, 10)
    check("The guard itself crashes: the controller keeps driving and a restarted guard supervises it",
          s1 is not None and owners == {1} and s2 is not None and s2["guard"]["takeovers"] == tk0 + 1,
          f"guard pid {g0} killed; a new guard (pid {s1['pids']['guard'] if s1 else '-'}) registered "
          f"{t_reg:.1f} s later, and ventd drove every sampled frame meanwhile: {owners == {1}}; "
          f"killing ventd afterwards: the new guard took over and handed back: {s2 is not None}")

    # ---------------------------------------------------------------- 14
    baseline(t)
    s0 = t.state()
    tk0 = s0["guard"]["takeovers"]
    t.post("/api/action?do=storm_on")
    t.post("/api/action?do=rt_off")
    taken = t.wait_until(lambda s: s["guard"]["takeovers"] > tk0 and s["driving"] == 2, 5)
    g0 = t.state()["pids"]["guard"]
    tc = t.now_ms()
    t.post("/api/action?do=crash_guard")
    time.sleep(0.5)
    w = t.window(tc + 50, t.now_ms())
    returned = bool(w) and all(f[6] == 1 for f in w)
    retaken = t.wait_until(lambda s: s["pids"]["guard"] not in (0, g0) and s["guard"]["takeovers"] > tk0 + 1
                           and s["driving"] == 2, 8)
    t.post("/api/action?do=rt_on")
    t.post("/api/action?do=storm_off")
    back = t.wait_until(lambda s: s["driving"] == 1 and s["guard"]["state"] == 0, 10)
    pmin = min((f[1] for f in t.window(tc, t.now_ms())), default=0)
    check("The guard crashes while it is ventilating: the driver returns the blower to the controller",
          taken is not None and returned and retaken is not None and back is not None and pmin > 3.5,
          f"guard covering a starved loop was killed; within 50 ms the driver had given the blower back to "
          f"ventd: {returned}; a restarted guard saw the loop was still too slow and took over again: "
          f"{retaken is not None}; lowest pressure {pmin:.1f} cmH2O; normal control after priority restored: "
          f"{back is not None}")

    # ---------------------------------------------------------------- 15
    baseline(t)
    g0 = t.state()["pids"]["guard"]
    t.post("/api/action?do=crash_guard")
    gone = t.wait_until(lambda s: s["pids"]["guard"] == 0, 2)
    r = t.post("/api/action?do=rogue") if gone else {}
    s = t.wait_until(lambda s: s["pids"]["guard"] not in (0, g0), 6)
    check("While the guard restarts, nobody else can register as the guard",
          gone is not None and r.get("register_guard") == "EPERM" and r.get("set_owner") == "EPERM"
          and r.get("blower_cmd_rejected") is True and s is not None,
          f"with no guard registered, tidal-web (uid {r.get('uid')}, driver open read-only) tried: REGISTER_GUARD -> "
          f"{r.get('register_guard')}, SET_OWNER -> {r.get('set_owner')}, blower command rejected: "
          f"{r.get('blower_cmd_rejected')}; the restarted guard registered: {s is not None}")


    # ---------------------------------------------------------------- 16
    baseline(t)
    s0 = t.state()
    tk0 = s0["guard"]["takeovers"]
    t.post("/api/action?do=hang")
    r = t.post("/api/action?do=rogue_hb")       # 500 fake heartbeats, 1 per ms, right after the freeze
    s2 = t.wait_until(lambda s: s["guard"]["restarts"] > s0["guard"]["restarts"] and s["driving"] == 1, 8)
    took = r.get("guard_took_over_after_ms", -1)
    check("Fake heartbeats cannot hide a frozen controller",
          r.get("guard_hello") == "EPERM" and r.get("fake_heartbeats") == 500 and 0 <= took < 100 and s2 is not None,
          f"controller frozen, then tidal-web (uid {r.get('uid')}) said hello to the guard as the controller -> "
          f"{r.get('guard_hello')} and sent {r.get('fake_heartbeats')} heartbeat pulses at 1 kHz; the guard counts "
          f"heartbeats only from ventd's own connection and took over {took} ms into the fake stream; "
          f"frozen controller replaced: {s2 is not None}")

    # ---------------------------------------------------------------- 17, 18
    for what, name in (("crash_driver", "The blower driver is killed mid-inspiration: the guard restarts it"),
                       ("hang_driver", "The blower driver freezes mid-inspiration: the guard ends it and restarts it")):
        baseline(t)
        s0 = t.state()
        t.wait_until(lambda s: s["breath"]["phase"] == 1, 5)
        time.sleep(0.3)
        t.post("/api/action?do=reset_stats")      # hw gap_max_us now covers only this fault
        t0 = t.now_ms()
        t.post(f"/api/action?do={what}")
        back = t.wait_until(lambda s: s["driver"]["restarts"] > s0["driver"]["restarts"] and s["driving"] == 1
                            and s["driver"]["gen"] > s0["driver"]["gen"], 8)
        time.sleep(6)                     # one full breath after the hand-back
        s = t.state()
        w = t.window(t0 - 200, t0 + 3000)
        ref = t.window(t0 - 8000, t0 - 300)
        pmin, pmin_ref = min(f[1] for f in w), min((f[1] for f in ref), default=0)
        gap = s["hw"]["gap_max_us"] / 1000
        ok = back is not None and s["hw"]["wd_trips"] == s0["hw"]["wd_trips"] and gap < 100 and \
            pmin >= pmin_ref - 0.5 and abs(s["breath"]["vt"] - vt_model) / vt_model < 0.10 and \
            s["patient"]["c"] > 0 and s["latched"] & 128 and s["driver"]["why"].startswith("driver " + ("died" if what == "crash_driver" else "hung"))
        check(name, ok,
              f"guard: \"{s['driver']['why']}\", declared {s['driver']['detect_us'] / 1000:.1f} ms after the driver's last reply; new driver running and guard driving {s['driver']['down_ms']} ms after that; "
              f"longest time the hardware saw no blower command: {gap:.1f} ms (its 100 ms watchdog never tripped: "
              f"{s['hw']['wd_trips'] == s0['hw']['wd_trips']}); lowest pressure {pmin:.1f} cmH2O (before {pmin_ref:.1f}); "
              f"ventd reopened the new driver and drives again: {back is not None}; next breath VTe {s['breath']['vt']:.0f} mL; "
              f"DRIVER alarm latched: {bool(s['latched'] & 128)}; tidal-web (no root) reopened the new driver read-only: {s['patient']['c'] > 0}")

    baseline(t)
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="http://127.0.0.1:8080")
    ap.add_argument("--report")
    ap.add_argument("--note", default="", help="added to the Target line of the report, e.g. the security policy in force")
    a = ap.parse_args()
    t = Target(a.url)
    time.sleep(2)
    started = datetime.now(timezone.utc)
    res = run(t)
    passed = sum(1 for r in res if r[1])
    print(f"\n{passed}/{len(res)} passed")
    if a.report:
        s = t.state()
        with open(a.report, "w") as f:
            f.write("# Tidal acceptance test report\n\n")
            f.write(f"- Run: {started.strftime('%Y-%m-%d %H:%M UTC')} by `tests/acceptance.py`\n")
            f.write(f"- Target: QNX OS 8.0 x86_64 in QEMU/KVM, 2 vCPU, 512 MB "
                    f"(measured timer period {s['timing']['period_us']:.3f} us){'; ' + a.note if a.note else ''}\n")
            f.write(f"- Result: **{passed}/{len(res)} passed**\n")
            try:
                la = open("/proc/loadavg").read().split()[0]
            except OSError:
                la = "?"
            f.write(f"- Host load average during the run: {la} (QEMU runs inside WSL2, itself a VM; "
                    "timing numbers show the design's behaviour, not hardware latency)\n\n")
            f.write("| # | Test | Result | Measured on the target |\n|---|---|---|---|\n")
            for i, (n, ok, d) in enumerate(res, 1):
                f.write(f"| {i} | {n} | {'PASS' if ok else 'FAIL'} | {d.replace('|', chr(92) + '|')} |\n")
    sys.exit(0 if passed == len(res) else 1)


if __name__ == "__main__":
    main()
