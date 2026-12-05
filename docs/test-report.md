# Tidal acceptance test report

- Run: 2026-12-05 02:14 UTC by `tests/acceptance.py`
- Target: QNX OS 8.0 x86_64 in QEMU/KVM, 2 vCPU, 512 MB (measured timer period 999.838 us)
- Result: **12/12 passed**
- Host load average during the run: 1.27 (QEMU runs inside WSL2, itself a VM; timing numbers show the design's behaviour, not hardware latency)

| # | Test | Result | Measured on the target |
|---|---|---|---|
| 1 | Steady state: delivered breath matches the lung model | PASS | VTe 532 mL (model 543), PEEP 5.0, RR 15.0, alarms none |
| 2 | Kill -9 the controller mid-inspiration | PASS | actuator gap 1.7 ms, guard drove for 372 ms (mean \|P - target\| 0.91 cmH2O vs 0.32 under ventd), lowest pressure 4.9 cmH2O (before the kill 5.0), sampled frames (every 4 ms) with nobody driving: 0, next breath VTe 542 mL, alarms none |
| 3 | Freeze the controller (SIGSTOP): detected, killed, replaced | PASS | guard ventilating within 0.05 s (20 ms heartbeat timeout + API polling), frozen ventd pid 4165634 killed after 2 s and replaced by pid 4165647 2.4 s after the freeze |
| 4 | Circuit disconnect: alarm, then clean recovery | PASS | DISCONNECT after 0.6 s, cleared after reconnect, next Ppeak 21.2 cmH2O |
| 5 | Airway occlusion | PASS | OCCLUSION after 5.3 s (VTe 6 mL) |
| 6 | Frozen pressure sensor | PASS | SENSOR after 0.31 s |
| 7 | Spontaneous effort triggers assisted breaths | PASS | RR 22.0/min (set 15, patient 22), last breath patient-triggered: True |
| 8 | ventd validates settings sent by message passing | PASS | Ti 3 s at 30/min refused, Pinsp 45 refused, PEEP 8 accepted -> measured 8.0 |
| 9 | Real-time priority shields the 1 kHz loop from a CPU + IPC storm | PASS | idle 999 Hz (p99 jitter <= 216 us); storm at priority 10 with the loop at FIFO 50: 1000 Hz (p99 <= 112 us), 0 guard takeovers |
| 10 | A starved controller is detected and covered by the guard | PASS | loop demoted to the storm's priority runs at 237 Hz; guard took over 0.3 s later ("control loop too slow: 229 Hz"), drove 100% of the next 10 s, VTe 542 mL; control handed back after priority restored: True |
| 11 | Without the guard a dead controller means no ventilation (and re-arming recovers) | PASS | airway pressure fell to -0.1 cmH2O (hardware watchdog stopped the blower); re-armed guard restored ventilation: True |
| 12 | A process that forges the shared memory still cannot take the blower | PASS | with guard/ventd pids overwritten in /tidal_state: SET_OWNER -> EPERM, REGISTER_GUARD -> EBUSY, blower command rejected: True; ventd kept control, alarms none |
