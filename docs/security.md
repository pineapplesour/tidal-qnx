# Who may drive the blower: authority and privilege in Tidal

The question this answers: if one process misbehaves - a crashed controller, a buggy web page, a process
that forges shared state - can it take the blower away from the process that should drive it?

## Rules, and where they are enforced

| Rule | Enforced by | Where |
|---|---|---|
| Only the registered guard may change the actuator owner | the driver, from the sender pid the kernel attaches to each message (`ctp->info.pid`) | `src/lungsim/lungsim.c`, `DCMD_TIDAL_SET_OWNER` |
| Only the controller pid the guard named may command the blower | the driver, same mechanism | `DCMD_TIDAL_XFER` |
| Registering as the guard needs the driver open for writing **and** effective uid 0 **and**, under the security policy, the type `tidal_guard_t`; only one guard at a time | the driver, using the kernel's credentials of the caller (`iofunc_client_info_ext`) and the type id the kernel attaches to the message (`ctp->info.type_id`) | `DCMD_TIDAL_REGISTER_GUARD` |
| A dead guard frees the registration, and the blower goes back to the controller | the driver's `close_ocb` handler: the kernel closes a dead process's files | `io_close_ocb` |
| Only a root process (under the policy: in the type `tidal_ventd_t`) may say hello to the guard as the controller, and not while the current controller is alive | the guard, from the kernel's credentials of the connection (`ConnectClientInfoExt`), the message's `type_id`, and `kill(ventd, 0)` | `src/guard/tidal-guard.c`, `MSG_HELLO` |
| Only heartbeats on the controller's own connection count | the guard compares the pulse's `scoid` with the one recorded at hello | `PULSE_HEARTBEAT` |
| Every command that changes the plant needs a write-mode open | the driver (`ocb->ioflag & _IO_FLAG_WR`) | `io_devctl` |
| The web server cannot write shared state, signal the controller or change the plant | the kernel: it runs as uid 1001 with a read-only mapping and a read-only driver file | `src/web/tidal-web.c` (`procmgr_ability`, `setuid`) |
| Faults in the demo (kill, freeze, demote, crash the guard, circuit faults) happen only if the guard allows it | the guard, which carries out every fault-lab request, only when started with `-L`, on a separate thread and channel (`tidal/guard-lab`) so the 1 kHz tick never runs at a client's priority | `src/guard/tidal-guard.c` (`lab_thread`) |
| Only the driver may publish `/dev/tidal/hw`, only the guard its name, only the controller its name; of the Tidal processes only the guard may start processes, and only as the controller or driver type (the administrator's root shell, `user_root_t`, may start all Tidal types: the start script needs it) | the kernel (`procnto`), from the QNX security policy in secure mode | `image/secpol/tidal.policy` |
| The web server may not signal any process, publish any path, lock memory or start processes, even before it drops root | the kernel, same policy (`tidal_web_t`) | `image/secpol/tidal.policy` |
| A driver that dies or hangs is replaced; a hung one cannot stall the guard | the guard: kernel timeouts on every driver call (`TimerTimeout`), a watchdog thread that ends a driver whose call has been pending for 10 ms, `posix_spawn` of a new driver, re-registration | `src/guard/tidal-guard.c` (`gcall`, `drv_watch`, `drv_lost`) |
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

# (since r06 the driver node is 0640 root:1001, so a uid 1001 process may open it read-only - the web server
#  must reopen a driver the guard has restarted after it dropped root; writing still needs root)

# the web server's own attempt, through its API (acceptance tests 12, 15 and 16)
$ curl -X POST tidal:8080/api/action?do=rogue
{"ok":true,"blocked":true,"uid":1001,"shm_write":"EACCES","signal_ventd":"EPERM","set_owner":"EPERM","register_guard":"EPERM","blower_cmd_rejected":true,"guard_hello":"EPERM","fake_heartbeats":0,"guard_took_over_after_ms":-1}

# freeze the controller, then pose as it with 500 fake heartbeats (acceptance test 16)
$ curl -X POST tidal:8080/api/action?do=hang; curl -X POST tidal:8080/api/action?do=rogue_hb
{"ok":true,"error":""}{"ok":true,"blocked":true,"uid":1001,"shm_write":"EACCES","signal_ventd":"EPERM","set_owner":"EPERM","register_guard":"EPERM","blower_cmd_rejected":true,"guard_hello":"EPERM","fake_heartbeats":500,"guard_took_over_after_ms":15}
guard: refused hello from pid 14213137 (Operation not permitted)
guard: TAKEOVER (missed heartbeats), owner switched 72 us after detection
```

## The security policy (secpol, secure mode)

The image that the tests run on boots with a QNX security policy in **secure mode**: `procnto` enforces
`image/secpol/tidal.policy` for every process, and anything the policy does not grant is refused, root or
not. Each Tidal process runs in its own type:

```
$ pidin -f a_n | grep -E "tidal|ventd|lungsim"
  798735 tidal_plant_t    ./tidal-plant
  815127 tidal_driver_t   ./lungsim
  831512 tidal_guard_t    ./tidal-guard
  831515 tidal_web_t      ./tidal-web
  851994 tidal_ventd_t    data/tidal/bin/ventd       <- spawned by the guard (derive_type tidal_guard_t ventd tidal_ventd_t)
```

How the policy was made: `SECPOL=develop scripts/build-image.sh vm-secpol` builds an image in which
`secpolgenerate` records every privileged action; the whole acceptance suite was run on it; the recording was
read from `/dev/secpolgenerate/policy`. The system services' part of the policy is that recording, unchanged.
The Tidal part is written by hand from what each process was seen to use, minus what it must never do:

| Type | May | May not |
|---|---|---|
| `tidal_plant_t` | lock memory | any channel, connection or path name |
| `tidal_driver_t` | publish `/dev/tidal/hw` | connect to anything |
| `tidal_guard_t` | publish its two names (`tidal/guard`, `tidal/guard-lab`), connect to the driver and the logger, start processes **only** as `tidal_ventd_t` or `tidal_driver_t` | start anything as itself or another type |
| `tidal_ventd_t` | publish its settings name, connect to the driver, the guard and the logger | start processes, publish any other path |
| `tidal_web_t` | switch to uid 1001 once, sockets, connect to the guard, ventd and the driver | signal anyone, publish any path, lock memory, start processes |
| `tidal_trace_t` (debug only) | trace the kernel and map the trace buffers (`on -T tidal_trace_t tracelogger`, used by `scripts/trace-kill.sh`) | anything else; a product image leaves the type out |

Two things got noticeably harder to forge. Without a policy, any root process can publish a path name in
front of `/dev/tidal/hw` (`_RESMGR_FLAG_BEFORE`) and every process that opens the driver next talks to it
instead; with the policy that is refused to every type but the driver's. And the guard can no longer be used
to launch arbitrary programs: `settypeid` limits its children to the two types above.

```
# without a policy, as root: the path attach succeeds (detached again at once) - a root process could shadow the driver
$ tidal-stat -A
{... "attach_driver_path":"EOK","attach_guard_name":"EEXIST","type":0}

# the same image built with the policy in secure mode (2026-12-05)
$ tidal-stat -A                          # secure mode, a root shell (user_root_t): it may not even connect to the guard
{"ok":true,"blocked":true,"uid":0,"shm_write":"forged","signal_ventd":"EOK","set_owner":"EPERM","register_guard":"EBUSY","blower_cmd_rejected":true,"guard_hello":"ENOENT","fake_heartbeats":0,"guard_took_over_after_ms":-1,"attach_driver_path":"EPERM","attach_guard_name":"Invalid argument","type":27}
$ on -T tidal_ventd_t tidal-stat -A      # a compromised controller (root, controller's type)
{"ok":true,"blocked":true,"uid":0,"shm_write":"forged","signal_ventd":"EOK","set_owner":"EPERM","register_guard":"EBUSY","blower_cmd_rejected":true,"guard_hello":"EBUSY","fake_heartbeats":0,"guard_took_over_after_ms":-1,"attach_driver_path":"EPERM","attach_guard_name":"EEXIST","type":31}
$ curl -X POST tidal:8080/api/action?do=rogue     # the web server itself (tidal_web_t, uid 1001)
{"ok":true,"blocked":true,"uid":1001,"shm_write":"EACCES","signal_ventd":"EPERM","set_owner":"EPERM","register_guard":"EPERM","blower_cmd_rejected":true,"guard_hello":"EPERM","fake_heartbeats":0,"guard_took_over_after_ms":-1,"attach_driver_path":"EPERM","attach_guard_name":"Invalid argument","type":32}
```

Root alone is not enough to become the guard either. The driver compares the type id that the kernel puts in
every message (`ctp->info.type_id`) with `tidal_guard_t`, looked up in the booted policy (`secpol_open`,
`secpol_get_type_id`; without a policy the check is skipped). Here a root process in the controller's type
tries during the second in which no guard is registered:

```
# secure mode, 2026-12-05: crash the guard, then at once
$ curl -X POST tidal:8080/api/action?do=crash_guard
$ on -T tidal_ventd_t tidal-stat -A
{"ok":true,"blocked":true,"uid":0,"shm_write":"forged","signal_ventd":"EOK","set_owner":"EPERM","register_guard":"EPERM","blower_cmd_rejected":true,"guard_hello":"ENOENT",...,"attach_driver_path":"EPERM","type":31}
lungsim: guard pid 3080215 gone, ventd keeps the blower
lungsim: guard registered, pid 3207187          <- the restarted guard, in tidal_guard_t
```

To build it yourself: `SECPOL=secure POLICY=$PWD/image/secpol/tidal.policy scripts/build-image.sh vm-secpol`.
Without `SECPOL` the same sources build an image with no policy (the start script then starts the processes
without types), which is what the codelab uses.

## What is not covered

- **The administrator can start a guard.** The root shell's type (`user_root_t`) may start programs in every Tidal type, `tidal_guard_t` included, because the start script runs from it and restarts the guard. So a root shell could, in the second while the guard restarts, start its own program as `tidal_guard_t` and register. The type check stops every *Tidal* process (the controller, the web server, a compromised driver) from doing that, not the administrator. A product would start the guard from a dedicated launcher type at boot and give the interactive shell no `settypeid` into the Tidal types.
- **A root process can still kill the controller.** The probe above shows `signal_ventd: EOK` for a root shell and for a process in the controller's type: the policy keeps them away from the blower and from the driver's path, but not from signalling another root process. The guard then ventilates (that is the kill test), but nothing stops the kill itself.
- `lungsim`, `ventd` and `tidal-guard` still run as root. Abilities do not govern signals or shared-memory
  writes between processes of the same uid, so a root process (in any type) can still signal the controller
  or scribble on `/tidal_state` - which is why authority never comes from either. Running the driver and the
  controller under their own uids is the next step. A root process that starts before the guard could
  register first; the start script starts the guard right after the driver.
- The policy's system part is a recording of one run; services that were never exercised (for example USB)
  may lack rules they need.
- The fault lab is a demo feature: with `tidal-guard -L`, anyone who can reach port 8080 can ask the guard to
  kill the controller. Leave `-L` out, and bind the web server to `127.0.0.1` (`tidal-web -b`), anywhere else.
- Everything runs on one CPU and one OS instance. A product would put the guard, or at least a pressure-relief
  and blower-stop path, on independent hardware.
