# Kernel trace of a controller kill

What actually happens inside QNX between `SIGKILL` and the first backup breath command, recorded with the
kernel's own instrumentation (`tracelogger -w -s 1`, decoded with `traceprinter`). Reproduce with:

```sh
scripts/trace-kill.sh /tmp/tidal-trace     # starts tracelogger on the target, kills ventd, prints the timeline
```

`tools/trace_takeover.py` attributes each kernel call to the process running on that CPU (from the
`THRUNNING` events) and keeps only the events that matter for the takeover.

Run: 2026-12-05, QNX OS 8.0 x86_64 in QEMU/KVM (inside WSL2), 2 vCPU, on the **secure-mode image** (the QNX
security policy enforced, `tidal-plant` separate from the driver, fault-lab requests on their own guard thread).
The policy gives only one type the right to trace the kernel: `tidal_trace_t`, a debug-only type that a root
shell enters with `on -T tidal_trace_t tracelogger ...` (the script does this) and that a product image would
leave out. Pids: `ventd` 483352, `tidal-guard` 450593, `lungsim` 413724. Time 0 = the `SignalKill` kernel call.

| t (µs) | CPU | process | kernel event | what it means |
|---:|---|---|---|---|
| -826.1 | 1 | ventd | `MsgSendv` → driver, `DCMD_TIDAL_XFER` | last blower command from the controller |
| 0.0 | 1 | tidal-guard | `SignalKill(ventd, 9)` | the fault lab's "kill" request, carried out by the guard's fault-lab thread (priority 12, the web server's; the 1 kHz tick thread stays at 55 and is not involved) |
| 23 - 139 | 0, 1 | ventd | `THDESTROY` / `THDEAD` tid 3 (prio 50), tid 1 (prio 20), tid 2 | the control loop, the main thread and the settings thread are gone |
| 118.4 | 1 | tidal-guard | timer pulse, `DCMD_TIDAL_XFER` (read only) | a normal 1 kHz monitoring tick: the guard does not know yet |
| 200 - 407 | 0, 1 | ventd | `MsgSendv` `_IO_CLOSE` on coid 0-3, then the guard connection | the kernel closes the dead process's files, including its connection to `/dev/tidal/hw`, from a teardown thread inside the dying process (prio 12, round robin) |
| 767.4 | 1 | ventd | `THDEAD` tid 1 (prio 12) | the teardown thread ends: process teardown finished |
| **773.7** | 1 | tidal-guard | **pulse on ventd's connection (`_PULSE_CODE_DISCONNECT`)** | the kernel tells the guard the controller is gone; no timeout involved |
| **776.6** | 1 | tidal-guard | `MsgSendv` → driver, `DCMD_TIDAL_SET_OWNER(GUARD)` | ownership switched 2.9 µs after the pulse |
| **912.6** | 0 | tidal-guard | `MsgSendv` → driver, `DCMD_TIDAL_XFER` | first backup blower command, without waiting for the next tick |
| 1120.8 | 0 | tidal-guard | timer pulse, `DCMD_TIDAL_XFER` | the guard is now the 1 kHz controller |

The blower went about **1.74 ms** without a command in this run (the driver, which times it from its own
receive of each command, recorded 1.99 ms with tracing on): 0.83 ms since the controller's last cycle when it
was killed, plus 0.91 ms from the kill to the guard's first command. About 85 % of that 0.91 ms (0.77 ms) is
process teardown before the kernel sends the disconnect pulse; detection to the ownership switch took 2.9 µs and
detection to the first backup command 139 µs.

An earlier trace (same day, image without a policy, hardware model still inside the driver) gave the same
sequence with 0.46 ms from kill to first command, 0.37 ms of it teardown, 3 µs to the ownership switch and
91 µs to the first command. Teardown time varies with what the dying process holds open; the guard's part
(pulse to switch, pulse to first command) is in the same range.

Over 100 kills at different points of the breath on the current secure-mode image (`tests/gap_stats.py -n 100`),
the takeover gap measured inside the driver was **0.38 / 0.84 / 1.85 ms** (min / median / max), 100/100
recovered. Full table in [gap-stats.md](gap-stats.md). Before the guard sent its first command without waiting
for its next tick, an earlier 20-kill run gave 0.90 / 1.48 / 2.09 ms. One early 20-kill run had a single
74.6 ms gap (airway pressure stayed at PEEP); it did not record the guard's own tick pauses. `gap_stats.py` now
does, and in the two 100-kill runs since then the gap did not recur (slowest guard tick 4.8 and 4.5 ms). A
paused VM is the likely cause; it is not proven.

The `.kev` file (3.6 MB) is not committed; the script regenerates it.
