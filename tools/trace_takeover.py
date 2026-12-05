#!/usr/bin/env python3
"""
Turn a `traceprinter` dump of a controller kill into a short takeover timeline.

    traceprinter -f kill.kev > kill.txt
    python3 tools/trace_takeover.py kill.txt --ventd PID --guard PID --lungsim PID [--web PID]

Tracks which thread runs on each CPU (THRUNNING) so kernel calls can be
attributed to a process, then prints the events of interest from the SIGKILL
on: the controller's death, the disconnect pulse the guard receives, the
guard's messages to the driver, and the first command the driver accepts.
"""
import argparse, re

ap = argparse.ArgumentParser()
ap.add_argument("dump")
ap.add_argument("--ventd", type=int, required=True)
ap.add_argument("--guard", type=int, required=True)
ap.add_argument("--lungsim", type=int, required=True)
ap.add_argument("--web", type=int, default=-1)
ap.add_argument("--ms", type=float, default=6.0, help="window after the SIGKILL")
a = ap.parse_args()
name = {a.ventd: "ventd", a.guard: "tidal-guard", a.lungsim: "lungsim", a.web: "tidal-web", 1: "procnto"}

hz = None
events = []                                   # (t, cpu, cls, ev, attrs)
head = re.compile(r"^t:0x([0-9a-f]+) CPU:(\d+) (\S+)\s*:(\S+)\s*(.*)$")
for line in open(a.dump, errors="replace"):
    if hz is None and "TRACE_CYCLES_PER_SEC" in line:
        hz = int(line.split("::")[1])
    m = head.match(line)
    if m:
        events.append([int(m.group(1), 16), int(m.group(2)), m.group(3), m.group(4), m.group(5).strip()])
    elif events and line.startswith(" ") and ":" in line:
        events[-1][4] += " " + " ".join(line.split())

running = {}
t0 = None
last_cmd = None
out = []
for t, cpu, cls, ev, at in events:
    if cls == "THREAD" and ev == "THRUNNING":
        running[cpu] = int(re.search(r"pid:(\d+)", at).group(1))
    who = running.get(cpu, 0)
    if t0 is None:
        if cls == "KER_CALL" and ev.startswith("MSG_SENDV") and who == a.ventd and "0xc0300531" in at:
            last_cmd = (t, cpu)            # the controller's latest DCMD_TIDAL_XFER before the kill
        if cls == "KER_CALL" and ev.startswith("SIGNAL_KILL") and f"pid:{a.ventd}" in at and "signo:9" in at:
            t0 = t
            if last_cmd:
                out.append(((last_cmd[0] - t0) / hz * 1e6, last_cmd[1], "ventd", "MsgSendv DCMD_TIDAL_XFER (last command before the kill)"))
            out.append((0.0, cpu, name.get(who, who), "SignalKill(ventd, SIGKILL)"))
        continue
    us = (t - t0) / hz * 1e6
    if us > a.ms * 1000:
        break
    p = name.get(who, str(who))
    if cls == "PROCESS" and f"pid:{a.ventd}" in at:
        out.append((us, cpu, p, f"{ev} ventd"))
    elif cls == "THREAD" and ev in ("THDEAD", "THDESTROY") and f"pid:{a.ventd}" in at:
        out.append((us, cpu, p, f"{ev} {at}"))
    elif cls == "COMM" and ev == "REC_PULSE" and who == a.guard:
        out.append((us, cpu, p, f"receives pulse {at}"))
    elif cls == "COMM" and ev == "SND_PULSE" and who == a.ventd:
        out.append((us, cpu, p, f"heartbeat pulse {at}"))
    elif cls == "KER_CALL" and ev.startswith("MSG_SENDV") and who in (a.guard, a.ventd):
        out.append((us, cpu, p, f"MsgSendv {at[:120]}"))
    elif cls == "COMM" and ev == "REC_MESSAGE" and who == a.lungsim:
        out.append((us, cpu, p, f"driver receives {at}"))
seen = set()
for us, cpu, p, what in out:
    key = (p, what.split(" ")[0])
    print(f"{us:9.1f} us  CPU{cpu}  {p:12s} {what}")
