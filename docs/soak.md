# Fault-free soak

- Run: 2026-12-05 12:41 UTC by `tests/soak.py --min 60`, on the secure-mode image (QEMU/KVM inside WSL2, 2 vCPU)
- Host load average at the end: 1.64

60 min without injected faults: false guard takeovers **3**, driver restarts 0, controller restarts 0, board watchdog trips 0; longest time the board saw no blower command 17.5 ms (VM pauses excluded); VTe 537 - 552 mL; new alarms CONTROLLER. The VM was not run (board tick > 5 ms late) 148 times, longest 12.2 ms; the guard's own tick was held up 148 times, longest 14.9 ms. In the 60 minutes with fewer than 10 VM pauses: 3 takeovers, 0 driver restarts.

Nothing is injected: the patient breathes normally and the guard is armed. Every takeover or driver restart below is a false positive of the guard's 20 ms heartbeat timeout or 10 ms (50 ms if running) driver timeout. "VM not run" counts 1 kHz ticks of the simulated board that came more than 5 ms late: the hypervisor did not run the VM. On hardware that number is 0.

Were the takeovers really VM pauses? All 3 fell in minutes in which the board also saw the VM not run (2 - 4
times that minute), but so did most minutes without a takeover, so the correlation alone does not prove it. What
does: with no fault injected, a takeover needs 20 ms without a heartbeat from a controller whose 1 kHz loop is
the highest-priority work in its process and has nothing else to wait for; and the hour had 0 controller
restarts, so each time the guard handed the blower back to the same, live controller - it had not hung, it
had not been run. On hardware without a hypervisor the same code would see those pauses only if something at a higher
priority held the CPU for 20 ms - which on this system is nothing but the board simulation. I expect 0 there, but
it has not been measured.

| minute | false takeovers | driver restarts | board watchdog trips | VM not run | guard tick held up | VTe (mL) |
|---:|---:|---:|---:|---:|---:|---|
| 1 | 0 | 0 | 0 | 2 | 1 | 541 - 544 |
| 2 | 0 | 0 | 0 | 4 | 1 | 541 - 546 |
| 3 | 0 | 0 | 0 | 2 | 2 | 541 - 545 |
| 4 | 0 | 0 | 0 | 2 | 2 | 541 - 544 |
| 5 | 0 | 0 | 0 | 2 | 10 | 541 - 544 |
| 6 | 0 | 0 | 0 | 2 | 0 | 541 - 547 |
| 7 | 0 | 0 | 0 | 1 | 1 | 541 - 546 |
| 8 | 0 | 0 | 0 | 0 | 0 | 539 - 542 |
| 9 | 0 | 0 | 0 | 1 | 3 | 541 - 545 |
| 10 | 0 | 0 | 0 | 4 | 1 | 541 - 545 |
| 11 | 0 | 0 | 0 | 3 | 3 | 541 - 543 |
| 12 | 0 | 0 | 0 | 3 | 1 | 541 - 542 |
| 13 | 0 | 0 | 0 | 3 | 1 | 541 - 543 |
| 14 | 0 | 0 | 0 | 2 | 0 | 541 - 549 |
| 15 | 0 | 0 | 0 | 4 | 4 | 541 - 543 |
| 16 | 0 | 0 | 0 | 1 | 0 | 541 - 543 |
| 17 | 0 | 0 | 0 | 0 | 3 | 541 - 544 |
| 18 | 1 | 0 | 0 | 3 | 12 | 537 - 544 |
| 19 | 0 | 0 | 0 | 1 | 1 | 540 - 546 |
| 20 | 1 | 0 | 0 | 4 | 11 | 540 - 543 |
| 21 | 0 | 0 | 0 | 5 | 1 | 541 - 547 |
| 22 | 0 | 0 | 0 | 2 | 0 | 541 - 544 |
| 23 | 0 | 0 | 0 | 4 | 0 | 541 - 544 |
| 24 | 0 | 0 | 0 | 2 | 3 | 541 - 545 |
| 25 | 0 | 0 | 0 | 2 | 6 | 541 - 543 |
| 26 | 0 | 0 | 0 | 5 | 10 | 541 - 542 |
| 27 | 0 | 0 | 0 | 1 | 1 | 541 - 546 |
| 28 | 0 | 0 | 0 | 2 | 1 | 541 - 546 |
| 29 | 0 | 0 | 0 | 0 | 2 | 541 - 545 |
| 30 | 0 | 0 | 0 | 3 | 4 | 542 - 545 |
| 31 | 0 | 0 | 0 | 2 | 2 | 541 - 543 |
| 32 | 0 | 0 | 0 | 3 | 2 | 541 - 546 |
| 33 | 0 | 0 | 0 | 1 | 3 | 541 - 545 |
| 34 | 0 | 0 | 0 | 3 | 4 | 541 - 546 |
| 35 | 0 | 0 | 0 | 1 | 1 | 541 - 546 |
| 36 | 0 | 0 | 0 | 1 | 0 | 541 - 548 |
| 37 | 0 | 0 | 0 | 1 | 1 | 541 - 548 |
| 38 | 0 | 0 | 0 | 2 | 4 | 541 - 547 |
| 39 | 0 | 0 | 0 | 0 | 1 | 541 - 547 |
| 40 | 0 | 0 | 0 | 3 | 1 | 541 - 543 |
| 41 | 0 | 0 | 0 | 8 | 4 | 540 - 552 |
| 42 | 0 | 0 | 0 | 4 | 2 | 540 - 542 |
| 43 | 0 | 0 | 0 | 1 | 3 | 541 - 544 |
| 44 | 0 | 0 | 0 | 0 | 2 | 541 - 543 |
| 45 | 0 | 0 | 0 | 2 | 1 | 541 - 543 |
| 46 | 0 | 0 | 0 | 3 | 4 | 540 - 543 |
| 47 | 0 | 0 | 0 | 6 | 2 | 541 - 546 |
| 48 | 0 | 0 | 0 | 7 | 3 | 540 - 548 |
| 49 | 0 | 0 | 0 | 3 | 0 | 541 - 544 |
| 50 | 0 | 0 | 0 | 1 | 1 | 541 - 549 |
| 51 | 1 | 0 | 0 | 2 | 6 | 541 - 543 |
| 52 | 0 | 0 | 0 | 0 | 2 | 541 - 546 |
| 53 | 0 | 0 | 0 | 5 | 4 | 541 - 545 |
| 54 | 0 | 0 | 0 | 4 | 1 | 541 - 543 |
| 55 | 0 | 0 | 0 | 4 | 4 | 541 - 543 |
| 56 | 0 | 0 | 0 | 6 | 2 | 541 - 547 |
| 57 | 0 | 0 | 0 | 2 | 0 | 541 - 542 |
| 58 | 0 | 0 | 0 | 0 | 1 | 541 - 546 |
| 59 | 0 | 0 | 0 | 1 | 2 | 541 - 549 |
| 60 | 0 | 0 | 0 | 2 | 0 | 539 - 543 |

## Earlier runs, same day, same build except as noted

Recorded here because they show what this test is sensitive to. While other jobs loaded the host, the VM
stalled in bursts:

- With the final build, in a run where one minute had about 580 VM pauses (some over 300 ms): 21 false
  takeovers, 1 driver restart, 1 board watchdog trip, an APNEA alarm; 0 - 1 takeovers per minute outside that
  burst.
- Before two fixes (the guard's pause compensation could move the last-heartbeat time past "now", and the
  driver check did not look at the driver's thread state): 74 false takeovers, 26 controller restarts and
  20 driver restarts in an hour.

The 20 ms heartbeat timeout is a design choice for hardware; on a VM that is not run for longer than that, the
guard cannot tell a stalled vCPU from a hung controller, and it takes over - which keeps the patient ventilated
but is a false alarm.
