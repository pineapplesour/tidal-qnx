#!/usr/bin/env python3
"""Fault-free soak: let Tidal run with no injected fault and count what the guard
does anyway (false takeovers, driver restarts), next to how often the VM itself was
not run. Writes a per-minute table.

    python3 tests/soak.py --min 60 --out docs/soak.md
"""
import argparse, json, sys, time, urllib.request
from datetime import datetime, timezone

ALM = {1: "HIGH_PRESSURE", 2: "LOW_VT", 4: "APNEA", 8: "DISCONNECT", 16: "OCCLUSION",
       32: "SENSOR", 64: "CONTROLLER", 128: "DRIVER", 256: "NO_VENT"}


def get(url, path, post=False):
    for attempt in range(3):
        try:
            req = urllib.request.Request(url + path, method="POST" if post else "GET")
            with urllib.request.urlopen(req, timeout=10) as r:
                return json.loads(r.read())
        except OSError:
            if attempt == 2:
                raise
            time.sleep(1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="http://127.0.0.1:8080")
    ap.add_argument("--min", type=int, default=60)
    ap.add_argument("--out")
    a = ap.parse_args()
    u = a.url.rstrip("/")
    get(u, "/api/patient?fault=none&effort=0&r=10&c=40", True)
    get(u, "/api/settings?pinsp=15&peep=5&rate=15&ti=1&trig=2&rise=120&ppeak=35&vtlow=250&apnea=20", True)
    for act in ("storm_off", "rt_on", "guard_on", "resume"):
        get(u, f"/api/action?do={act}", True)
    time.sleep(10)
    get(u, "/api/action?do=ack", True)
    get(u, "/api/action?do=reset_stats", True)
    started = datetime.now(timezone.utc)
    s0 = prev = get(u, "/api/state")
    t0 = time.monotonic()
    rows, vts, guard_samples = [], [], 0
    for m in range(1, a.min + 1):
        vmin_m, vmax_m = 1e9, 0
        while time.monotonic() - t0 < m * 60:
            time.sleep(5)
            s = get(u, "/api/state")
            vts.append(s["breath"]["vt"])
            vmin_m, vmax_m = min(vmin_m, s["breath"]["vt"]), max(vmax_m, s["breath"]["vt"])
            if s["driving"] != 1:
                guard_samples += 1
        d = lambda f: f(s) - f(prev)
        row = dict(m=m, tk=d(lambda x: x["guard"]["takeovers"]), drv=d(lambda x: x["driver"]["restarts"]),
                   rs=d(lambda x: x["guard"]["restarts"]),
                   gp=d(lambda x: x["timing"]["guard_pauses"]), vp=d(lambda x: x["hw"]["vm_pauses"]),
                   wd=d(lambda x: x["hw"]["wd_trips"]), vmin=vmin_m, vmax=vmax_m)
        rows.append(row)
        print("  min {m}: takeovers {tk}, driver restarts {drv}, guard held up {gp}x, VM not run {vp}x, "
              "watchdog {wd}, VTe {vmin:.0f}-{vmax:.0f}".format(**row), flush=True)
        prev = s
    s = get(u, "/api/state")
    tot = lambda k: sum(r[k] for r in rows)
    quiet = [r for r in rows if r["vp"] < 10]
    new_alarms = s["latched"] & ~s0["latched"]
    summary = (f"{a.min} min without injected faults: false guard takeovers **{tot('tk')}**, driver restarts "
               f"{tot('drv')}, controller restarts {tot('rs')}, board watchdog trips {tot('wd')}; longest time the board "
               f"saw no blower command {s['hw']['gap_max_us'] / 1000:.1f} ms (VM pauses excluded); VTe "
               f"{min(vts):.0f} - {max(vts):.0f} mL; new alarms "
               f"{'|'.join(n for b, n in ALM.items() if new_alarms & b) or 'none'}. The VM was not run (board tick "
               f"> 5 ms late) {tot('vp')} times, longest {s['hw']['vm_pause_max_us'] / 1000:.1f} ms; the guard's own tick "
               f"was held up {tot('gp')} times, longest {s['timing']['guard_pause_max_us'] / 1000:.1f} ms. In the "
               f"{len(quiet)} minutes with fewer than 10 VM pauses: {sum(r['tk'] for r in quiet)} takeovers, "
               f"{sum(r['drv'] for r in quiet)} driver restarts.")
    print(summary)
    if a.out:
        try:
            la = open("/proc/loadavg").read().split()[0]
        except OSError:
            la = "?"
        with open(a.out, "w") as f:
            f.write("# Fault-free soak\n\n")
            f.write(f"- Run: {started.strftime('%Y-%m-%d %H:%M UTC')} by `tests/soak.py --min {a.min}`, on the "
                    "secure-mode image (QEMU/KVM inside WSL2, 2 vCPU)\n")
            f.write(f"- Host load average at the end: {la}\n\n")
            f.write(summary + "\n\n")
            f.write("Nothing is injected: the patient breathes normally and the guard is armed. Every takeover or "
                    "driver restart below is a false positive of the guard's 20 ms heartbeat timeout or 10 ms "
                    "(50 ms if running) driver timeout. \"VM not run\" counts 1 kHz ticks of the simulated board that "
                    "came more than 5 ms late: the hypervisor did not run the VM. On hardware that number is 0.\n\n")
            f.write("| minute | false takeovers | driver restarts | board watchdog trips | VM not run | guard tick held up | VTe (mL) |\n|---:|---:|---:|---:|---:|---:|---|\n")
            for r in rows:
                f.write("| {m} | {tk} | {drv} | {wd} | {vp} | {gp} | {vmin:.0f} - {vmax:.0f} |\n".format(**r))


if __name__ == "__main__":
    main()
