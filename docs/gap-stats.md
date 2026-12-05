# Actuator gap over repeated controller kills

- Run: 2026-12-05 05:11 UTC by `tests/gap_stats.py -n 20`
- Target: QNX OS 8.0 x86_64 in QEMU/KVM (inside WSL2), 2 vCPU
- Gap = time between the last blower command of the previous owner and the first command of the new owner, measured inside the driver (`lungsim`) with CLOCK_MONOTONIC. The controller commands the blower once per 1 ms cycle, so each gap includes whatever part of a cycle had passed since its last command when it was killed (0 - 1 ms).

**20/20 kills recovered. Takeover gap min/median/max 0.58 / 0.97 / 1.57 ms; hand-back gap 0.96 / 1.00 / 2.05 ms; sampled frames with nobody driving: 0; lowest airway pressure 4.9 cmH2O (PEEP 5).**

| # | killed during | takeover gap (ms) | hand-back gap (ms) | frames with nobody driving | lowest Paw (cmH2O) | controller ticks lost | longest pause of the guard's own 1 kHz tick (ms) |
|---|---|---|---|---|---|---|---|
| 1 | exp | 1.50 | 1.95 | 0 | 5.0 | 0 | 1.3 |
| 2 | insp | 0.94 | 1.03 | 0 | 6.4 | 0 | 1.6 |
| 3 | exp | 0.68 | 1.00 | 0 | 5.0 | 0 | 1.3 |
| 4 | exp | 1.13 | 0.99 | 0 | 5.2 | 0 | 1.3 |
| 5 | exp | 1.51 | 0.99 | 0 | 6.0 | 0 | 1.8 |
| 6 | exp | 0.63 | 0.99 | 0 | 5.0 | 0 | 1.3 |
| 7 | exp | 0.99 | 2.05 | 0 | 4.9 | 0 | 1.7 |
| 8 | exp | 0.58 | 0.99 | 0 | 5.0 | 0 | 1.3 |
| 9 | exp | 1.57 | 0.99 | 0 | 5.2 | 0 | 1.3 |
| 10 | insp | 0.82 | 1.00 | 0 | 6.4 | 0 | 1.2 |
| 11 | exp | 0.65 | 1.00 | 0 | 5.1 | 0 | 1.2 |
| 12 | exp | 1.51 | 1.97 | 0 | 5.0 | 0 | 4.4 |
| 13 | exp | 0.79 | 1.04 | 0 | 5.0 | 0 | 1.2 |
| 14 | exp | 0.92 | 1.10 | 0 | 5.2 | 0 | 1.2 |
| 15 | insp | 1.54 | 1.14 | 0 | 6.3 | 0 | 1.2 |
| 16 | exp | 0.69 | 0.99 | 0 | 5.1 | 0 | 1.6 |
| 17 | exp | 0.66 | 1.01 | 0 | 5.0 | 0 | 6.3 |
| 18 | exp | 1.22 | 1.00 | 0 | 5.0 | 0 | 1.2 |
| 19 | exp | 1.38 | 0.96 | 0 | 5.2 | 0 | 1.3 |
| 20 | insp | 1.26 | 1.99 | 0 | 6.4 | 0 | 1.2 |
