# Tidal - a ventilator that keeps breathing when its software crashes

**Tidal is a 1 kHz pressure-control ventilator stack for QNX OS 8.0.** It splits the ventilator into four isolated QNX processes so that the control software can be killed, frozen or starved of CPU in the middle of a breath while the patient keeps getting ventilated. Everything runs on the QNX target, including the bedside screen, which is served over HTTP straight from QNX.

> Research and education project. The patient and the blower are simulated. Tidal is not a medical device and must never be connected to a person.

![Tidal bedside screen served from the QNX target, seconds after the controller was killed](docs/img/dashboard.png)

*The bedside screen, served by `tidal-web` from the QNX target, a few seconds after `ventd` was killed with SIGKILL. The orange band on the waveforms is the guard finishing that breath; the event log shows the takeover, the respawn and the hand-back. On a phone the same page stacks into one column ([screenshot](docs/img/mobile.png)).*

- Demo video (under 3 minutes): _link added on the Devpost page_
- Category: **Robotics & Medical**
- Codelab: [Build a self-healing 1 kHz control loop on QNX 8.0](docs/codelab.md)
- Acceptance test results measured on QNX 8.0: [docs/test-report.md](docs/test-report.md); authority and privilege model with the attacks run on the target: [docs/security.md](docs/security.md)

## The problem

A mechanical ventilator is a closed control loop with a person inside it. A modern turbine ventilator adjusts blower pressure hundreds to thousands of times per second, and the failure that matters most is not a wrong number but a loop that stops: a crashed task, a hung driver call, a priority mistake that lets the UI starve the controller. On a monolithic system any of those can take ventilation down with it.

QNX is used in exactly this kind of product because its microkernel gives every driver and service its own address space, and because message passing carries priority with it. Tidal is a concrete, measurable answer to one question: **if the main controller dies in the middle of a breath, how long is the blower left without a command, and does the patient notice?** On QNX 8.0 in QEMU the answer is **about one control cycle: median 0.93 ms, worst 2.51 ms over 100 kills** ([gap-stats.md](docs/gap-stats.md)), and airway pressure stays within 0.1 cmH2O of PEEP during the takeover. A [kernel trace](docs/takeover-trace.md) shows where that time goes.

## What it does

| | |
|---|---|
| Ventilation mode | Pressure control, assist/control (PC-A/C): inspiratory pressure, PEEP, rate, inspiratory time, rise time, flow trigger |
| Control loop | 1 kHz timer pulse, PI + bounded circuit feed-forward with anti-windup, blower never commanded below PEEP, one `devctl()` round trip per cycle (command in, sample out) |
| Monitoring | Exhaled and inspired tidal volume, peak pressure, measured PEEP, measured rate, triggered breaths |
| Alarms | High pressure (also cuts inspiration), low exhaled VT, apnea, circuit disconnect, airway occlusion, frozen pressure sensor, controller failure |
| Safety supervisor | `tidal-guard`: kernel death notification, 20 ms heartbeat watchdog, heartbeat-rate check (starved loop), independent over-pressure check, backup breaths that continue the breath in progress with its own validated copy of the settings, respawn, bumpless hand-back. If the guard itself dies, the driver returns the blower to the controller and a restarted guard takes over supervision |
| Fault lab | Kill or freeze the controller, crash the guard, disconnect or kink the circuit, freeze the sensor, make the patient breathe, start a CPU + IPC storm, demote the loop's priority, disarm the guard. The web server has no root: each request, circuit faults included, is carried out by the guard, and only if the guard was started with `-L` |
| Bedside screen | Pressure, flow and volume waveforms at 250 Hz, settings, alarms, loop timing histogram, process ownership, event log; served by `tidal-web` on the target |
| Evidence | `tests/acceptance.py` drives the real system and checks 15 behaviours against numbers measured on QNX; `tests/gap_stats.py` repeats the kill 20 times; `scripts/trace-kill.sh` records a kernel trace of a takeover |

## Architecture

```mermaid
flowchart LR
  subgraph QNX["QNX OS 8.0 target (QEMU x86_64 / aarch64le)"]
    L["lungsim<br/>resource manager /dev/tidal/hw<br/>blower + lung model, prio 60"]
    G["tidal-guard<br/>supervisor, prio 55"]
    V["ventd<br/>1 kHz control loop, prio 50"]
    W["tidal-web<br/>HTTP + SSE, prio 12<br/>uid 1001, no root"]
    S[("shared memory<br/>/tidal_state")]
  end
  V -- "devctl DCMD_TIDAL_XFER<br/>(1 msg per cycle)" --> L
  V -- "heartbeat pulse every cycle" --> G
  G -- "DCMD_TIDAL_SET_OWNER<br/>(only the guard may)" --> L
  G -- "posix_spawn (resume)" --> V
  W -- "MsgSend settings<br/>(priority inheritance)" --> V
  W -- "MsgSend fault-lab requests" --> G
  V --- S
  G --- S
  S -. "read only" .-> W
  B["browser"] -- "http :8080" --> W
```

| Process | Role | Priority | Key QNX mechanisms |
|---|---|---|---|
| `lungsim` | Plays the hardware: turbine blower with a 15 ms motor lag, circuit resistance, single-compartment lung (R, C, patient effort), pressure and flow sensors with noise, faults. Publishes `/dev/tidal/hw`. Arbitrates actuator ownership (guard registration needs root; plant-changing commands need a write-mode open), measures the actuator gap of every handover, and has a 100 ms hardware watchdog that stops the blower when nobody commands it. When the guard's file is closed (the guard died), it returns the blower to the controller. | 60 | `resmgr_attach`, custom `io_devctl` and `close_ocb`, client identity from `ctp->info.pid`, timer pulse |
| `ventd` | Primary controller. 1 kHz timer pulse on a fixed-priority private channel, PI pressure control, breath state machine, monitoring and alarms. Its settings live in the process (shared memory only gets a display copy); breath state lives in shared memory so a restarted ventd resumes the breath in progress. Reconnects to a restarted guard. Timer pulses that queued up while the loop could not run are dropped and counted as missed, so the controller never bursts through stale ticks. | 50 (FIFO) | `timer_create` + `SIGEV_PULSE`, `MsgReceivePulse`, `_NTO_CHF_FIXED_PRIORITY`, `devctl`, `MsgSendPulse`, `mlockall`, `slog2` |
| `tidal-guard` | Independent supervisor. Learns of controller death from `_PULSE_CODE_DISCONNECT` (no timeout needed), of a hang from 20 ms of missing heartbeats, and of a misbehaving controller from its own over-pressure check. Takes the actuator and sends the first backup command at once, delivers backup breaths on the shared breath clock with its own settings copy (accepted only from the current ventd pid, re-validated), respawns ventd, and hands control back at the start of an exhalation once 200 ms of steady heartbeats arrive. Carries out fault-lab requests. | 55 (FIFO) | `name_attach`, disconnect pulses, `_msg_info.pid`, `posix_spawn`, `DCMD_TIDAL_SET_OWNER` |
| `tidal-web` | Bedside screen and API. Single-threaded `poll()` HTTP server with Server-Sent Events. Opens the driver read-only and maps the shared state read-only, binds its port, keeps only the ability to use priorities up to 12, and drops root (uid 1001). Settings go to ventd by `MsgSend`, so ventd's settings thread runs at the web server's low priority while serving it; fault-lab requests, including circuit faults, go to the guard. Also hosts the load generator. | 12 (FIFO) | `name_open`, `MsgSend`, `procmgr_ability`, `setuid`, `SCHED_RR` storm threads, non-blocking sockets |

### Why this needs a real-time microkernel

1. **Death is a kernel event, not a guess.** When ventd dies for any reason, the kernel closes its connection to the guard's channel and delivers `_PULSE_CODE_DISCONNECT`. No timeout is involved. In the [kernel trace](docs/takeover-trace.md) the guard switches the owner 3 µs after that pulse and sends its first blower command 91 µs after it; most of the remaining time is the kernel tearing the process down. Over 20 kills the blower went 0.58 - 1.57 ms without a command (median 0.97 ms).
2. **Isolation by process, authority by the driver.** The controller cannot take the actuator by itself. The guard registers with `lungsim` once (`DCMD_TIDAL_REGISTER_GUARD`, which needs root, checked from the kernel's credentials of the caller), and `lungsim` remembers the pid the kernel attached to that message (`ctp->info.pid`). After that, only the guard may change the owner, and only the ventd pid the guard names - which the guard itself took from the kernel's `_msg_info` when ventd said hello - may command the blower. Nothing in shared memory is trusted for authority or for settings: `tidal-stat -A`, run as root, overwrites the pids in `/tidal_state` and then tries to seize the blower, and the driver answers `EPERM`, `EBUSY` and a rejected command. A guard that dies is noticed by the driver itself, through the close of its file, and nobody without root can register in its place while it restarts (tests 13 - 15). The guard is just as strict about the controller: it accepts a hello only from a root process while no live controller exists, and counts heartbeats only on that controller's own connection, so a compromised screen can neither replace ventd nor hide a frozen one with fake heartbeats (test 16).
3. **Priority travels with the message.** The dashboard can hammer the driver and ventd's settings server without starving the control loop: a server thread runs at the priority of the client it is serving, and waiting messages are queued by priority, so ventd's `devctl()` waits at most for one short request already in progress, never behind the flood. Test 9 runs CPU-bound threads plus a `devctl()` flood at priority 10 and the loop stays at 1 kHz.
4. **Starvation is a safety event, not just a statistic.** If the loop is demoted to the storm's priority it still runs, at about a quarter of its rate (231 - 236 Hz). The guard counts heartbeats in 100 ms windows; below 800 Hz for 300 ms it takes over ("control loop too slow"), ventilates at its own priority, and hands back only after the rate is above 950 Hz again (test 10).
5. **The fallback continues the same breath.** ventd and the guard compute the target from the same shared breath clock and integrated volume, so a takeover in either direction is invisible in the pressure trace.
6. **Least privilege is enforced by the kernel.** The bedside screen faces the network, so it gives up root after start-up and holds the driver read-only: it can still read the shared state and ask for things, but the kernel refuses it a writable mapping (`EACCES`) and signals to the controller (`EPERM`), and the driver refuses it the blower. Every fault in the demo, circuit faults included, is a request to the guard (tests 12 and 15, [security.md](docs/security.md)).

## Results measured on QNX 8.0

From [docs/test-report.md](docs/test-report.md) (QNX OS 8.0, x86_64, QEMU/KVM, 2 vCPU, 512 MB):

| What we did to the running system | What happened (measured) |
|---|---|
| `kill -9` the controller, 100 times at different points of the breath ([gap-stats.md](docs/gap-stats.md)) | 100/100 recovered. Blower without a command for **0.44 - 2.51 ms (median 0.93 ms)**, measured inside the driver; lowest airway pressure 4.9 cmH2O at PEEP 5. Hand-back gap 0.74 - 2.17 ms |
| `kill -9` the controller in mid-inspiration (test 2) | The guard finished the breath (720 ms) and handed back at the next exhalation; tracking error 0.51 cmH2O vs 0.38 under ventd; next breath 542 mL, no alarms |
| Kernel trace of a kill ([takeover-trace.md](docs/takeover-trace.md)) | Disconnect pulse to ownership switch: 3 µs; to the first backup command: 91 µs |
| Freeze the controller (`SIGSTOP`) | Guard ventilating within 0.05 s (20 ms heartbeat timeout plus test polling); frozen process killed after 2 s and replaced 2.4 s after the freeze |
| Disconnect the circuit | DISCONNECT alarm after 0.6 s; clean recovery, next Ppeak 21.2 cmH2O (set 20) |
| Kink the tube / freeze the pressure sensor | OCCLUSION alarm within the next breath (1.4 - 1.6 s after the kink in the test runs); SENSOR alarm after 0.31 s |
| Patient breathes at 22/min | Rate follows to 22/min, breaths flagged as patient-triggered |
| Send invalid settings by message | Ti 3 s at 30/min and Pinsp 45 refused; PEEP 8 accepted and measured 8.0 |
| CPU + IPC storm at priority 10, loop at FIFO 50 | Loop at **999 Hz** (idle 1000 Hz), 0 guard takeovers |
| Same storm, loop demoted to priority 10 | Loop starved to **231 - 235 Hz**; the guard saw the heartbeat rate drop and took over 0.2 - 0.3 s later ("control loop too slow"; the blower went 3 - 6 ms without a command at that takeover, because the starved loop's last cycle was already that late), drove 100% of the next 10 s at VTe 541 - 542 mL, and handed back once priority was restored |
| Disarm the guard, then kill the controller | Pressure falls to 0 (the simulated hardware watchdog in `lungsim` stopped the blower); re-arming the guard restores ventilation |
| The web server (uid 1001) attacks | Writable mapping of `/tidal_state`: `EACCES`; signal to ventd: `EPERM`; driver: `EPERM` (set owner), `EPERM` (register as guard), blower command rejected; hello to the guard as the controller: `EPERM`; ventd keeps control |
| Crash the guard | ventd drove every sampled frame; a restarted guard registered 1.0 s later and handled the next controller kill normally |
| Crash the guard while it covers a starved loop | The driver gave the blower back to ventd within 50 ms; the restarted guard saw the loop was still too slow and took over again; lowest pressure 4.9 cmH2O |
| Try to register as the guard while it restarts | tidal-web (uid 1001, driver open read-only): `REGISTER_GUARD` and `SET_OWNER` refused with `EPERM`, blower command rejected; the restarted guard registered normally |
| Freeze the controller, then send the guard 500 fake heartbeats from tidal-web | Hello as the controller refused (`EPERM`); the guard ignores heartbeats from any connection but ventd's and took over 19 ms into the fake stream |
| Steady state | Exhaled VT 545 mL vs 543 mL predicted by the lung model, PEEP 5.0, RR 15.0 |

Timing note: QEMU runs inside a Windows/WSL2 virtual machine here, so the hypervisor occasionally withholds timer ticks from the guest (counted as "missed cycles"). Compare the conditions with each other rather than reading the absolute microseconds as a hardware result.

## Build and run

**QNX version:** QNX SDP 8.0 (QNX OS 8.0.0, kernel build 2026/10/30) via the free QNX Everywhere non-commercial licence.
**Target:** QEMU x86_64 (tested). The same sources build for `aarch64le` (Raspberry Pi 5) with `make ARCH=aarch64le` ([build log](docs/build-aarch64le.md)); they have not been run on ARM hardware yet.
**Toolchain:** `qcc` with gcc 12.2.0 (`gcc_ntox86_64`, `gcc_ntoaarch64le`), mkqnximage 0.6.0 for the image.

```sh
# 1. QNX SDP 8.0 + mkqnximage (QNX Software Center, package com.qnx.qnx800.host.mkqnximage)
source ~/qnx800/qnxsdp-env.sh

# 2. build the four programs (and the CLI tool)
make                       # -> build/x86_64/{lungsim,ventd,tidal-guard,tidal-web,tidal-stat}

# 3. build a bootable QNX 8.0 image that starts Tidal at boot (Tidal goes to /data/tidal)
scripts/build-image.sh     # -> vm/output/{ifs.bin,disk-qemu.vmdk}

# 4. boot it with user-mode networking (no root, no bridge needed)
scripts/run-qemu.sh vm     # add -h to run headless
#   host 127.0.0.1:8080 -> tidal-web, host 127.0.0.1:2240 -> sshd

# 5. open the bedside screen
xdg-open http://127.0.0.1:8080/

# 6. run the acceptance tests (about 9 minutes), the 100-kill gap statistics, a kernel trace of a takeover
python3 tests/acceptance.py --report docs/test-report.md
(cd tests && python3 gap_stats.py -n 20 --out ../docs/gap-stats.md)
scripts/trace-kill.sh /tmp/tidal-trace
```

On the target (`scripts/qssh`):

```sh
tidal-stat -H        # loop timing histogram, owner, takeovers, alarms
slog2info -b ventd   # controller log
slog2info -b tidal-guard
pidin -p ventd -f abhp   # threads and priorities
```

To iterate without rebuilding the image: `make && scripts/deploy.sh` copies the binaries over SSH and restarts the stack.

## Repository layout

```
src/common/   tidal.h (shared memory layout, devctl commands, messages), breath.h, common.c
src/lungsim/  simulated blower + lung, resource manager /dev/tidal/hw
src/ventd/    1 kHz controller, monitoring, alarms, settings server
src/guard/    tidal-guard supervisor
src/web/      tidal-web HTTP/SSE server and load generator
src/tools/    tidal-stat CLI
web/          dashboard (linked into tidal-web as a binary blob)
image/        mkqnximage snippets and the boot-time start script
scripts/      build-image.sh, run-qemu.sh, deploy.sh, qssh, trace-kill.sh
tools/        trace_takeover.py (kernel trace -> takeover timeline)
tests/        acceptance.py, gap_stats.py (host-side, standard library only)
docs/         codelab, test report, gap statistics, kernel trace, security model, aarch64 build log, screenshots
```

## Limitations and what real hardware would need

- The lung and blower are a model. A real build would replace `lungsim` with a driver for a pressure sensor and a blower motor controller (for example on a Raspberry Pi 5 with an SPI/I2C sensor, written with the QNX Driver Development Kit) and keep the same `/dev/tidal/hw` interface.
- The guard is a separate process on the same CPU, restarted by a shell loop in the start script. A product would also need an independent hardware watchdog and a separate safety processor; the 100 ms "hardware" watchdog in `lungsim` stands in for that.
- The fault lab (`tidal-guard -L`) lets an unauthenticated web page kill the controller. That is the point of a demo and must be off anywhere else. The web server binds to `0.0.0.0` because QEMU's user-mode port forwarding needs it; use `tidal-web -b 127.0.0.1` otherwise.
- The control-plane processes (`lungsim`, `ventd`, `tidal-guard`) still run as root, so a root process started before the guard could register first; a QNX security policy (`secpol`) that gives each its own type and only the abilities it uses is the next step.
- Shared memory carries the breath clock, PI integrator and last command so the guard can continue a breath; the guard range-checks them before use, but a controller that writes plausible wrong values can still shape the first backup breath.
- No claim of IEC 60601 or IEC 62304 compliance is made. Alarm priorities and thresholds are illustrative.
- Timing numbers come from a virtual machine. They show the behaviour of the design, not the latency of any hardware.

## Author

Hyeongbin Park - Biomedical Engineering, Yonsei University. Built for the QNX Global Hackathon 2026.

Licensed under the Apache License 2.0.
