# Who may drive the blower: authority and privilege in Tidal

The question this answers: if one process misbehaves - a crashed controller, a buggy web page, a process
that forges shared state - can it take the blower away from the process that should drive it?

## Rules, and where they are enforced

| Rule | Enforced by | Where |
|---|---|---|
| Only the registered guard may change the actuator owner | the driver, from the sender pid the kernel attaches to each message (`ctp->info.pid`) | `src/lungsim/lungsim.c`, `DCMD_TIDAL_SET_OWNER` |
| Only the controller pid the guard named may command the blower | the driver, same mechanism | `DCMD_TIDAL_XFER` |
| Registering as the guard needs the driver open for writing **and** effective uid 0, and only one guard at a time | the driver, using the kernel's credentials of the caller (`iofunc_client_info_ext`) | `DCMD_TIDAL_REGISTER_GUARD` |
| A dead guard frees the registration, and the blower goes back to the controller | the driver's `close_ocb` handler: the kernel closes a dead process's files | `io_close_ocb` |
| Only a root process may say hello to the guard as the controller, and not while the current controller is alive | the guard, from the kernel's credentials of the connection (`ConnectClientInfoExt`) and `kill(ventd, 0)` | `src/guard/tidal-guard.c`, `MSG_HELLO` |
| Only heartbeats on the controller's own connection count | the guard compares the pulse's `scoid` with the one recorded at hello | `PULSE_HEARTBEAT` |
| Every command that changes the plant needs a write-mode open | the driver (`ocb->ioflag & _IO_FLAG_WR`) | `io_devctl` |
| The web server cannot write shared state, signal the controller or change the plant | the kernel: it runs as uid 1001 with a read-only mapping and a read-only driver file | `src/web/tidal-web.c` (`procmgr_ability`, `setuid`) |
| Faults in the demo (kill, freeze, demote, crash the guard, circuit faults) happen only if the guard allows it | the guard, which carries out every fault-lab request, only when started with `-L` | `src/guard/tidal-guard.c` |
| Settings come only from validated messages | `ventd` and the guard each keep a private, validated copy; the guard accepts updates only from the current `ventd` pid | `tidal_settings_valid()` in `src/common/common.c` |

Shared memory (`/tidal_state`) is writable by root only (mode 0644). It carries telemetry and the breath
state that lets the guard continue a breath (breath start time, PI integrator, last command); the guard
range-checks those before using them and never takes authority or settings from it.

## The attacks, run on the QNX 8.0 target (2026-12-05)

`tidal-stat -A` behaves like a compromised process: it forges the guard and controller pids in shared memory
if it can, signals the controller, asks the driver to move ownership, registers as the guard, and sends a
45 cmH2O blower command as if it were the current owner.

```
# root: can forge shared memory and signal ventd, but the driver still refuses
$ tidal-stat -A
{"ok":true,"blocked":true,"uid":0,"shm_write":"forged","signal_ventd":"EOK","set_owner":"EPERM","register_guard":"EBUSY","blower_cmd_rejected":true,"guard_hello":"EBUSY","fake_heartbeats":0,"guard_took_over_after_ms":-1}

# opened the driver for writing as root, then dropped to uid 1001
$ tidal-stat -U 1001 -A
{"ok":true,"blocked":true,"uid":1001,"shm_write":"EACCES","signal_ventd":"EPERM","set_owner":"EPERM","register_guard":"EPERM","blower_cmd_rejected":true,"guard_hello":"EPERM","fake_heartbeats":0,"guard_took_over_after_ms":-1}

# same, during the ~1 s while no guard is registered (guard just crashed, not yet restarted; recorded before the hello check existed)
$ pidin -F "%N" | grep -c tidal-guard
0
$ tidal-stat -U 1001 -A
{"ok":true,"blocked":true,"uid":1001,"shm_write":"EACCES","signal_ventd":"EPERM","set_owner":"EPERM","register_guard":"EPERM","blower_cmd_rejected":true}
lungsim: guard pid 13131796 gone, ventd keeps the blower
lungsim: guard registered, pid 13336595

# a process that is uid 1001 from the start cannot even open the driver
$ on -u 1001:1001 tidal-stat -A
{"ok":true,"blocked":true,"uid":1001,"open_driver":"EACCES"}

# the web server's own attempt, through its API (acceptance tests 12, 15 and 16)
$ curl -X POST tidal:8080/api/action?do=rogue
{"ok":true,"blocked":true,"uid":1001,"shm_write":"EACCES","signal_ventd":"EPERM","set_owner":"EPERM","register_guard":"EPERM","blower_cmd_rejected":true,"guard_hello":"EPERM","fake_heartbeats":0,"guard_took_over_after_ms":-1}

# freeze the controller, then pose as it with 500 fake heartbeats (acceptance test 16)
$ curl -X POST tidal:8080/api/action?do=hang; curl -X POST tidal:8080/api/action?do=rogue_hb
{"ok":true,"error":""}{"ok":true,"blocked":true,"uid":1001,"shm_write":"EACCES","signal_ventd":"EPERM","set_owner":"EPERM","register_guard":"EPERM","blower_cmd_rejected":true,"guard_hello":"EPERM","fake_heartbeats":500,"guard_took_over_after_ms":15}
guard: refused hello from pid 14213137 (Operation not permitted)
guard: TAKEOVER (missed heartbeats), owner switched 72 us after detection
```

## What is not covered

- `lungsim`, `ventd` and `tidal-guard` still run as root. A root process that starts before the guard could
  register first; the start script starts the guard right after the driver. The next step is a QNX security
  policy (`secpol`) that gives each process its own type and only the abilities it uses.
- The fault lab is a demo feature: with `tidal-guard -L`, anyone who can reach port 8080 can ask the guard to
  kill the controller. Leave `-L` out, and bind the web server to `127.0.0.1` (`tidal-web -b`), anywhere else.
- Everything runs on one CPU and one OS instance. A product would put the guard, or at least a pressure-relief
  and blower-stop path, on independent hardware.
