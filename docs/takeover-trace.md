# Kernel trace of a controller kill

What actually happens inside QNX between `SIGKILL` and the first backup breath command, recorded with the
kernel's own instrumentation (`tracelogger -w -s 1`, decoded with `traceprinter`). Reproduce with:

```sh
scripts/trace-kill.sh /tmp/tidal-trace     # starts tracelogger on the target, kills ventd, prints the timeline
```

`tools/trace_takeover.py` attributes each kernel call to the process running on that CPU (from the
`THRUNNING` events) and keeps only the events that matter for the takeover.

Run: 2026-12-05, QNX OS 8.0 x86_64 in QEMU/KVM (inside WSL2), 2 vCPU. Pids: `ventd` 10522646,
`tidal-guard` 10510353, `lungsim` 10498050, `tidal-web` 10510356. Time 0 = the `SignalKill` kernel call.

| t (µs) | CPU | process | kernel event | what it means |
|---:|---|---|---|---|
| -772.1 | 0 | ventd | `MsgSendv` → driver, `DCMD_TIDAL_XFER` | last blower command from the controller |
| 0.0 | 0 | tidal-guard | `SignalKill(ventd, 9)` | the fault lab's "kill" request, carried out by the guard (it runs at tidal-web's priority 12 while it handles the request: priority inheritance) |
| 6.8 | 0 | ventd | `THDEAD` tid 1 (prio 20), tid 3 (prio 50) | the control loop and the settings thread are gone |
| 18 - 38 | 0 | ventd | `MsgSendv` `_IO_CLOSE` on coid 0-3 | the kernel closes the dead process's files, including its connection to `/dev/tidal/hw` |
| 125.1 | 0 | tidal-guard | timer pulse, `DCMD_TIDAL_XFER` (read only) | a normal 1 kHz monitoring tick: the guard does not know yet |
| 311.6 | 0 | ventd | `THDEAD` tid 1 (prio 12) | process teardown finished |
| **371.3** | 1 | tidal-guard | **pulse on ventd's connection (`_PULSE_CODE_DISCONNECT`)** | the kernel tells the guard the controller is gone; no timeout involved |
| **374.2** | 1 | tidal-guard | `MsgSendv` → driver, `DCMD_TIDAL_SET_OWNER(GUARD)` | ownership switched 2.9 µs after the pulse |
| **462.2** | 1 | tidal-guard | `MsgSendv` → driver, `DCMD_TIDAL_XFER` | first backup blower command, without waiting for the next tick |
| 1177.6 | 0 | tidal-guard | timer pulse, `DCMD_TIDAL_XFER` | the guard is now the 1 kHz controller |

The blower went **1.23 ms** without a command in this run: 0.77 ms since the controller's last cycle when it
was killed, plus 0.46 ms from the kill to the guard's first command. About 80 % of that 0.46 ms (0.37 ms) is process
teardown before the kernel sends the disconnect pulse; detection to first command took 91 µs.

Over 20 kills at different points of the breath (`tests/gap_stats.py`), the takeover gap measured inside
the driver was **0.58 / 0.97 / 1.57 ms** (min / median / max) with this change, and 0.90 / 1.48 / 2.09 ms
before it, when the guard waited for its next timer tick; full table in [gap-stats.md](gap-stats.md).
One earlier 20-kill run had a single 74.6 ms takeover gap (airway pressure stayed at PEEP; the blower's
motor lag and the lung's compliance absorb a pause that short). That run did not yet record whether the guard itself was paused; `gap_stats.py` now logs
the longest interval between the guard's own 1 kHz ticks, so a repeat can tell a paused VM from a slow
takeover. The cause of that one outlier is unconfirmed.

The `.kev` file (3.6 MB) is not committed; the script regenerates it.
