# Requirements trace

What Tidal claims to do, and the test or measurement that shows it. The "related to" column names the topic of
the standard a real ventilator would be judged against; it is orientation, not a compliance claim. Tidal is not
a medical device and has not been assessed against any standard.

| # | Requirement | Shown by | Related to |
|---|---|---|---|
| R1 | Deliver pressure-controlled breaths that match the set inspiratory pressure, PEEP, rate and time | test 1 (VTe within 1 % of the lung model), test 8 (PEEP 8 measured 8.0) | ventilation performance (ISO 80601-2-12) |
| R2 | Refuse settings outside their range or inconsistent with each other | test 8 (Ti 3 s at 30/min, Pinsp 45 refused) | settings validation (IEC 62304 software requirements) |
| R3 | When the controller dies, keep the blower commanded with less than two control cycles (2 ms) without a command; in exhalation keep airway pressure within 1 cmH2O of PEEP, in inspiration finish the breath with the controller's tracking error | [gap-stats.md](gap-stats.md): 100/100 kills, at most 1.85 ms; lowest pressure 4.9 cmH2O at PEEP 5 in exhalation kills; test 2 (inspiration kill: tracking error 0.75 vs 0.40 cmH2O under the controller, next breath normal) | single-fault safety (IEC 60601-1), essential performance |
| R4 | When the controller hangs, take over within 20 ms of the last heartbeat, then replace it | test 3; test 16 (not fooled by fake heartbeats) | single-fault safety |
| R5 | When the controller is starved of CPU, detect it and ventilate in its place | test 10 | single-fault safety |
| R6 | When the blower driver dies or hangs, replace it before the board's 100 ms blower watchdog trips | tests 17, 18 (the board saw 10.4 and 16.2 ms without a command; watchdog never tripped) | single-fault safety |
| R7 | When the supervisor itself dies, the controller keeps the blower and a new supervisor takes over supervision | tests 13, 14 | single-fault safety |
| R8 | Only the registered supervisor and the controller it names may command the blower; no other Tidal process may take it, root included (the administrator's shell is the exception, see security.md) | tests 12, 15, 16; [security.md](security.md) | security (IEC 81001-5-1 topic), risk control |
| R9 | Alarm: circuit disconnect within 1 s | test 4 (0.6 s) | disconnection alarm (ISO 80601-2-12) |
| R10 | Alarm: airway occlusion within one breath | test 5 (1.8 s at 15/min) | obstruction alarm (ISO 80601-2-12) |
| R11 | Alarm: frozen pressure sensor | test 6 (0.32 s) | technical alarm conditions (IEC 60601-1-8) |
| R12 | Alarm: nobody ventilates - top priority, and stop showing the last breath's numbers | test 11 (NO VENTILATION raised within 0.1 s, volume trace held at 0; the screen's `--` values checked by eye, see the video) | alarm priority (IEC 60601-1-8) |
| R13 | Alarm: high pressure, low exhaled volume, apnea, controller failure, driver failure | tests 2, 10, 17, 18 (controller and driver failure latched); high pressure / low volume / apnea are implemented in `ventd` but not driven to their limits by a test | ISO 80601-2-12, IEC 60601-1-8 |
| R14 | Patient-triggered breaths follow the patient's effort | test 7 (22/min with the patient at 22) | ventilation modes (ISO 80601-2-12) |
| R15 | The 1 kHz loop keeps its rate under a CPU and IPC load at lower priority | test 9 | essential performance under load |
| R16 | Ventilation continues without false alarms when nothing is wrong | [soak.md](soak.md): 3 false takeovers in an hour on this VM (all handed back to the same controller); not met on a busy host | alarm system false-positive rate |

Not covered by any test: alarm sounds and the 2-minute silence on the bedside screen (manual check only), high
pressure / low volume / apnea limits, mains or battery failure, and anything about real sensors or a real blower.
