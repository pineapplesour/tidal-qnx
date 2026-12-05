# Tidal acceptance test report

- Run: 2026-12-05 01:43 UTC by `tests/acceptance.py`
- Target: QNX OS 8.0 x86_64 in QEMU/KVM, 2 vCPU, 512 MB (measured timer period 997.840 us)
- Result: **10/10 passed**
- Host load average during the run: 4.00 (QEMU runs inside WSL2, itself a VM; timing numbers show the design's behaviour, not hardware latency)

| # | Test | Result | Measured on the target |
|---|---|---|---|
| 1 | Steady state: delivered breath matches the lung model | PASS | VTe 544 mL (model 543), PEEP 5.0, RR 15.0, alarms none |
| 2 | Kill -9 the controller mid-inspiration | PASS | actuator gap 1.7 ms, guard drove for 736 ms (mean \|P - target\| 0.27 cmH2O vs 0.15 under ventd), sampled frames (every 4 ms) with nobody driving: 0, next breath VTe 545 mL, alarms none |
| 3 | Freeze the controller (SIGSTOP): detected, killed, replaced | PASS | guard ventilating within 0.05 s (20 ms heartbeat timeout + API polling), frozen ventd pid 1736723 killed after 2 s and replaced by pid 1736729 2.4 s after the freeze |
| 4 | Circuit disconnect: alarm, then clean recovery | PASS | DISCONNECT after 0.6 s, cleared after reconnect, next Ppeak 21.2 cmH2O |
| 5 | Airway occlusion | PASS | OCCLUSION after 5.3 s (VTe 5 mL) |
| 6 | Frozen pressure sensor | PASS | SENSOR after 0.31 s |
| 7 | Spontaneous effort triggers assisted breaths | PASS | RR 22.0/min (set 15, patient 22), last breath patient-triggered: True |
| 8 | ventd validates settings sent by message passing | PASS | Ti 3 s at 30/min refused, Pinsp 45 refused, PEEP 8 accepted -> measured 8.0 |
| 9 | Real-time priority shields the 1 kHz loop from a CPU + IPC storm | PASS | idle 993 Hz (p99 jitter <= 432 us); storm + FIFO 50: 997 Hz (p99 <= 512 us); storm + priority 10: 225 Hz (p99 <= 472 us, 0 guard takeovers) |
| 10 | Without the guard a dead controller means no ventilation (and re-arming recovers) | PASS | airway pressure fell to -0.1 cmH2O (hardware watchdog stopped the blower); re-armed guard restored ventilation: True |
