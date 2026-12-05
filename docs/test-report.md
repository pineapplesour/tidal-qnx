# Tidal acceptance test report

- Run: 2026-12-05 07:27 UTC by `tests/acceptance.py`
- Target: QNX OS 8.0 x86_64 in QEMU/KVM, 2 vCPU, 512 MB (measured timer period 999.501 us); security policy in force: secure mode, image/secpol/tidal.policy (each Tidal process in its own type)
- Result: **18/18 passed**
- Host load average during the run: 1.69 (QEMU runs inside WSL2, itself a VM; timing numbers show the design's behaviour, not hardware latency)

| # | Test | Result | Measured on the target |
|---|---|---|---|
| 1 | Steady state: delivered breath matches the lung model | PASS | VTe 542 mL (model 543), PEEP 5.0, RR 15.0, alarms none |
| 2 | Kill -9 the controller mid-inspiration | PASS | actuator gap 1.16 ms at the takeover and 1.01 ms at the hand-back, guard drove for 696 ms (mean \|P - target\| 0.52 cmH2O vs 0.39 under ventd), lowest pressure 5.0 cmH2O (before the kill 4.9), sampled frames (every 4 ms) with nobody driving: 0, next breath VTe 543 mL, alarms none |
| 3 | Freeze the controller (SIGSTOP): detected, killed, replaced | PASS | guard ventilating within 0.05 s (20 ms heartbeat timeout + API polling), frozen ventd pid 954387 killed after 2 s and replaced by pid 958483 2.4 s after the freeze |
| 4 | Circuit disconnect: alarm, then clean recovery | PASS | DISCONNECT after 0.6 s, cleared after reconnect, next Ppeak 21.2 cmH2O |
| 5 | Airway occlusion | PASS | OCCLUSION after 1.7 s (VTe 530 mL) |
| 6 | Frozen pressure sensor | PASS | SENSOR after 0.32 s |
| 7 | Spontaneous effort triggers assisted breaths | PASS | RR 22.0/min (set 15, patient 22), last breath patient-triggered: True |
| 8 | ventd validates settings sent by message passing | PASS | Ti 3 s at 30/min refused, Pinsp 45 refused, PEEP 8 accepted -> measured 8.0 |
| 9 | Real-time priority shields the 1 kHz loop from a CPU + IPC storm | PASS | idle 998 Hz (p99 jitter <= 208 us); storm at priority 10 with the loop at FIFO 50: 997 Hz (p99 <= 280 us), 0 guard takeovers |
| 10 | A starved controller is detected and covered by the guard | PASS | the guard demoted ventd's control thread from outside (SchedSet, ventd not involved) to the storm's priority; it runs at 239 Hz; guard took over 0.2 s later ("control loop too slow: 239 Hz"; blower without a command for 4.09 ms at the takeover, the starved loop's last cycle included), drove 100% of the next 10 s, VTe 542 mL; control handed back after priority restored: True |
| 11 | Without the guard a dead controller means no ventilation (and re-arming recovers) | PASS | airway pressure fell to -0.1 cmH2O (simulated hardware watchdog stopped the blower); re-armed guard restored ventilation: True |
| 12 | An unprivileged process cannot write the shared state, signal the controller or take the blower | PASS | tidal-web runs as uid 1001: opening /tidal_state for writing -> EACCES, kill(ventd) -> EPERM, SET_OWNER -> EPERM, REGISTER_GUARD -> EPERM, blower command rejected: True, hello to the guard as the controller -> EPERM; ventd kept control, alarms none |
| 13 | The guard itself crashes: the controller keeps driving and a restarted guard supervises it | PASS | guard pid 831512 killed; a new guard (pid 974872) registered 1.1 s later, and ventd drove every sampled frame meanwhile: True; killing ventd afterwards: the new guard took over and handed back: True |
| 14 | The guard crashes while it is ventilating: the driver returns the blower to the controller | PASS | guard covering a starved loop was killed; within 50 ms the driver had given the blower back to ventd: True; a restarted guard saw the loop was still too slow and took over again: True; lowest pressure 5.0 cmH2O; normal control after priority restored: True |
| 15 | While the guard restarts, nobody else can register as the guard | PASS | with no guard registered, tidal-web (uid 1001, driver open read-only) tried: REGISTER_GUARD -> EPERM, SET_OWNER -> EPERM, blower command rejected: True; the restarted guard registered: True |
| 16 | Fake heartbeats cannot hide a frozen controller | PASS | controller frozen, then tidal-web (uid 1001) said hello to the guard as the controller -> EPERM and sent 500 heartbeat pulses at 1 kHz; the guard counts heartbeats only from ventd's own connection and took over 19 ms into the fake stream; frozen controller replaced: True |
| 17 | The blower driver is killed mid-inspiration: the guard restarts it | PASS | guard: "driver died (Bad file descriptor)", declared 1.0 ms after the driver's last reply; new driver running and guard driving 4 ms after that; longest time the hardware saw no blower command: 5.1 ms (its 100 ms watchdog never tripped: True); lowest pressure 5.0 cmH2O (before 4.9); ventd reopened the new driver and drives again: True; next breath VTe 541 mL; DRIVER alarm latched: True; tidal-web (no root) reopened the new driver read-only: True |
| 18 | The blower driver freezes mid-inspiration: the guard ends it and restarts it | PASS | guard: "driver hung: no reply in 10 ms", declared 16.1 ms after the driver's last reply; new driver running and guard driving 6 ms after that; longest time the hardware saw no blower command: 19.1 ms (its 100 ms watchdog never tripped: True); lowest pressure 5.0 cmH2O (before 4.9); ventd reopened the new driver and drives again: True; next breath VTe 542 mL; DRIVER alarm latched: True; tidal-web (no root) reopened the new driver read-only: True |
