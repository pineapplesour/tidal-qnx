#!/usr/bin/env python3
"""
Repeat "kill -9 the controller" N times and report the distribution of the
actuator gap (previous owner's last blower command -> new owner's first one,
measured inside the driver) for the takeover and for the hand-back, plus the
lowest airway pressure and frames with nobody driving around each kill.

    python3 tests/gap_stats.py [-n 20] [--url ...] [--out docs/gap-stats.md]
"""
import argparse, statistics, time
from datetime import datetime, timezone
from acceptance import Target, baseline


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-n", type=int, default=20)
    ap.add_argument("--url", default="http://127.0.0.1:8080")
    ap.add_argument("--out")
    a = ap.parse_args()
    t = Target(a.url)
    time.sleep(2)
    baseline(t)
    started = datetime.now(timezone.utc)
    rows = []
    unprompted = []         # takeovers nobody asked for (the guard covering a VM pause)
    tk_expect = t.state()["guard"]["takeovers"]
    for i in range(a.n):
        while True:
            t.wait_until(lambda s: s["driving"] == 1 and s["guard"]["state"] == 0, 10)
            time.sleep(0.7 + (i % 5) * 0.53)      # spread the kills over the breath cycle
            t.post("/api/action?do=reset_stats")
            time.sleep(0.05)
            s0 = t.state()
            if s0["guard"]["takeovers"] != tk_expect:
                unprompted.append(s0["guard"].get("why", ""))
                tk_expect = s0["guard"]["takeovers"]
            if s0["driving"] == 1 and s0["guard"]["state"] == 0:
                break               # the controller is driving: kill it now
        h0 = s0["guard"]["handovers"]
        sk0 = s0["timing"]["skipped"]
        tk = t.now_ms()
        phase = s0["breath"]["phase"]
        t.post("/api/action?do=kill")
        s1 = t.wait_until(lambda s: s["guard"]["handovers"] >= h0 + 1, 3)
        take = s1["guard"]["gap_us"] / 1000 if s1 else None
        s2 = t.wait_until(lambda s: s["guard"]["handovers"] >= h0 + 2 and s["driving"] == 1, 10)
        back = s2["guard"]["gap_us"] / 1000 if s2 else None
        w = t.window(tk - 50, t.now_ms())
        nobody = sum(1 for f in w if f[6] == 0)
        pmin = min(f[1] for f in w) if w else float("nan")
        # timer ticks that never arrived (the VM was not running) between the kill and the hand-back;
        # counted by the controller, so ticks lost while no controller was running are not included
        skipped = (s2 or t.state())["timing"]["skipped"] - sk0
        gmax = (s2 or t.state())["timing"]["guard_tick_max_us"] / 1000
        tk_expect = (s2 or t.state())["guard"]["takeovers"] if s2 else tk_expect + 1
        rows.append((i + 1, "insp" if phase else "exp", take, back, nobody, pmin, skipped, gmax))
        print(rows[-1], flush=True)
    ok = [r for r in rows if r[2] is not None and r[3] is not None]

    def st(xs):
        xs = sorted(xs)
        return f"{xs[0]:.2f} / {statistics.median(xs):.2f} / {xs[-1]:.2f}"
    summ = (f"{len(ok)}/{len(rows)} kills recovered. Takeover gap min/median/max {st([r[2] for r in ok])} ms; "
            f"hand-back gap {st([r[3] for r in ok])} ms; sampled frames with nobody driving: "
            f"{sum(r[4] for r in rows)}; lowest airway pressure {min(r[5] for r in rows):.1f} cmH2O (PEEP 5). "
            f"Between kills the guard also took over {len(unprompted)} time(s) on its own"
            + (f" (reasons: {', '.join(sorted(set(unprompted)))})" if unprompted else "") + ".")
    print(summ)
    if a.out:
        with open(a.out, "w") as f:
            f.write("# Actuator gap over repeated controller kills\n\n")
            f.write(f"- Run: {started.strftime('%Y-%m-%d %H:%M UTC')} by `tests/gap_stats.py -n {a.n}`\n")
            f.write("- Target: QNX OS 8.0 x86_64 in QEMU/KVM (inside WSL2), 2 vCPU\n")
            f.write("- Gap = time between the last blower command of the previous owner and the first command "
                    "of the new owner, measured inside the driver (`lungsim`) with CLOCK_MONOTONIC. "
                    "The controller commands the blower once per 1 ms cycle, so each gap includes whatever part of a cycle had passed since its last command when it was killed (0 - 1 ms).\n\n")
            f.write(f"**{summ}**\n\n| # | killed during | takeover gap (ms) | hand-back gap (ms) | frames with nobody driving | lowest Paw (cmH2O) | controller ticks lost | longest pause of the guard's own 1 kHz tick (ms) |\n|---|---|---|---|---|---|---|---|\n")
            for r in rows:
                f.write(f"| {r[0]} | {r[1]} | {r[2] if r[2] is None else f'{r[2]:.2f}'} | "
                        f"{r[3] if r[3] is None else f'{r[3]:.2f}'} | {r[4]} | {r[5]:.1f} | {r[6]} | {r[7]:.1f} |\n")


if __name__ == "__main__":
    main()
