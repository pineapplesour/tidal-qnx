# Codelab: build a self-healing 1 kHz control loop on QNX 8.0

**Time:** about 60 minutes · **Level:** you can write C and use a Linux shell · **Cost:** free (QNX Everywhere)

Control software for machines that people depend on has two jobs: run on time, every time, and keep the machine safe when it does not. In this codelab you will build both halves on QNX OS 8.0, running in QEMU on a Linux laptop:

1. a 1 kHz loop driven by a kernel timer pulse, and a measurement that shows whether it really runs on time;
2. a demonstration of why its priority matters, with numbers;
3. a supervisor that learns about a crashed worker **from the kernel**, detects a hung one from missing heartbeats, and replaces it.

Everything here was run on QNX OS 8.0 (x86_64, QEMU/KVM) while writing it; the outputs shown are real. The same three patterns are the backbone of [Tidal](../README.md), a ventilator controller that keeps breathing when its software crashes.

## What you need

- A Linux host (Ubuntu 22.04/24.04 tested via WSL2) with `qemu-system-x86_64`. No root is needed if you use the user-mode networking shown below.
- A free myQNX account and the **QNX Everywhere** non-commercial licence: <https://qnx.software/en/developers/get-started/qnx-everywhere>.
- The three source files in [docs/codelab/](codelab/): `tick.c`, `guard.c`, `worker.c`.

## Step 1 - QNX SDP 8.0 and a QEMU target (15 min)

After requesting the licence, open the myQNX License Manager, click **Accept License**, then **Deploy** it to your own email. Download the QNX Software Center for Linux hosts and install SDP 8.0. The command-line client works well on headless machines:

```sh
./qnx-setup-*-linux.run --nox11 -- force-override disable-auto-start agree-to-license-terms ~/qnxsoftwarecenter
cd ~/qnxsoftwarecenter/qnxsoftwarecenter
QNXUSER=you@example.com
read -rsp "myQNX password: " QNXPW; echo     # typed, not stored in your shell history
./qnxsoftwarecenter_clt -myqnx.user "$QNXUSER" -myqnx.password "$QNXPW" -syncLicenseKeys -activateAll
./qnxsoftwarecenter_clt -myqnx.user "$QNXUSER" -myqnx.password "$QNXPW" \
    -installBaseline com.qnx.qnx800 -destination ~/qnx800
./qnxsoftwarecenter_clt -myqnx.user "$QNXUSER" -myqnx.password "$QNXPW" \
    -destination ~/qnx800 -installPackage com.qnx.qnx800.host.mkqnximage
unset QNXPW
```

The client takes the password only as a command-line argument, so while it runs, other users on the same machine can see it with `ps`. Run these three commands on a machine (or WSL instance) that only you use.

Build an image with an SSH key baked in:

```sh
source ~/qnx800/qnxsdp-env.sh
ssh-keygen -t ed25519 -N "" -f ~/.ssh/qnx_vm
mkdir ~/qnxvm && cd ~/qnxvm
mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/qnx_vm.pub --ram=512M --ip=10.0.2.15
```

`mkqnximage --run` expects a network bridge, which needs root. Instead, boot it with QEMU user-mode networking and forward SSH to port 2240:

```sh
qemu-system-x86_64 -enable-kvm -cpu host -smp 2 -m 512M \
  -drive file=output/disk-qemu.vmdk,if=ide -kernel output/ifs.bin \
  -netdev user,id=n0,hostfwd=tcp:127.0.0.1:2240-:22 -device virtio-net-pci,netdev=n0 \
  -nographic -serial mon:stdio
# in another terminal
ssh -p 2240 -i ~/.ssh/qnx_vm root@127.0.0.1 uname -a
```

**Checkpoint:** `QNX noname 8.0.0 ... x86pc x86_64`. (If `/dev/kvm` is not writable, drop `-enable-kvm -cpu host`; everything still works, only slower.)

## Step 2 - a loop that wakes on a timer pulse (10 min)

On QNX a periodic task does not sleep and hope. You ask the kernel for a timer whose expiry is delivered as a **pulse** - a tiny, non-blocking message - to a channel you own, and you block on that channel:

```c
int chid = ChannelCreate(_NTO_CHF_PRIVATE | _NTO_CHF_FIXED_PRIORITY);
int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);

struct sigevent ev;
SIGEV_PULSE_INIT(&ev, coid, 50, _PULSE_CODE_MINAVAIL, 0);
timer_t tid;
timer_create(CLOCK_MONOTONIC, &ev, &tid);
struct itimerspec its = { .it_value = { 0, 1000000 }, .it_interval = { 0, 1000000 } };
timer_settime(tid, 0, &its, NULL);

for (;;) {
    MsgReceivePulse(chid, &p, sizeof p, NULL);   /* one wake-up per millisecond */
    /* read sensors, run the control law, command actuators */
}
```

Two details worth understanding:

- `_NTO_CHF_FIXED_PRIORITY`: normally a thread that receives a pulse runs at the pulse's priority. A fixed-priority channel keeps the priority you set for the thread, which makes the experiment in step 3 honest.
- Measure **period jitter**, `|interval - period|`, not the distance to an ideal 1.000 ms grid. The timer period is a whole number of kernel ticks and, in a virtual machine, not exactly 1 ms; [tick.c](codelab/tick.c) estimates the true period from the run itself.

Build on the host, copy, run at priority 50 FIFO:

```sh
qcc -Vgcc_ntox86_64 -Wall -o tick docs/codelab/tick.c
scp -P 2240 -i ~/.ssh/qnx_vm tick root@127.0.0.1:/tmp/
ssh -p 2240 -i ~/.ssh/qnx_vm root@127.0.0.1 'on -p 50f /tmp/tick'
```

**Checkpoint (our run):** `cycles 5000  mean period 1001.003 us  worst |jitter| 857.3 us  >50us: 538`

Do not be alarmed by the worst case. This QEMU ran inside WSL2, which is itself a virtual machine; the outer hypervisor sometimes delivers a timer tick late. The useful numbers come from comparing conditions, which is the next step.

## Step 3 - why priority matters (5 min)

Start three CPU hogs at priority 10 round-robin, then run the same loop twice, once above them and once among them:

```sh
pids=; for i in 1 2 3; do on -p 10r sh -c 'while :; do :; done' & pids="$pids $!"; done
on -p 50f /tmp/tick      # loop above the load
on -p 10r /tmp/tick      # loop at the same priority as the load
kill $pids                # stop the hogs
```

**Our runs (2 vCPU, three runs per row, Tidal running alongside):**

| loop priority | cycles with jitter > 50 us | worst jitter |
|---|---|---|
| no hogs, 50 FIFO | 675 / 704 / 1160 of 5000 | 0.8 - 2.0 ms |
| 3 hogs at 10 RR, loop 50 FIFO | 241 / 310 / 340 of 5000 | 1.2 - 4.5 ms |
| 3 hogs at 10 RR, loop 10 RR | **4999 of 5000** | **7.0 ms** |

How to read this table:

- **Loop above the load (row 2 vs row 1).** The hogs do not make the loop late. It even had *fewer* late cycles than with no hogs, in every run. That is the virtual machine, not QNX: an idle virtual CPU halts, and waking it for the next tick costs a round trip through the hypervisor, while busy hogs keep the CPUs awake (real hardware shows a similar effect from CPU sleep states). The worst case grew to 4.5 ms in one run because the outer hypervisor paused the whole VM, which no priority inside the guest can prevent.
- **Loop among the load (row 3).** At the same priority, the loop waits for round-robin time slices and every single cycle is late. In Tidal the same experiment starves the ventilator's control loop from 1000 Hz to about 240 Hz, and its supervisor treats that as a failure and takes over (see the [test report](test-report.md), tests 9 and 10).

On real hardware, measure the same three rows again: only rows 1 and 2 should move closer together.

## Step 4 - a supervisor that hears about crashes from the kernel (15 min)

A watchdog that only counts heartbeats has to wait for a timeout before it can act. QNX can do better. When a process dies, the kernel cleans up its connections, and any channel created by `name_attach()` receives a `_PULSE_CODE_DISCONNECT` pulse for each connection that went away. The supervisor learns of the crash immediately, for any cause: a segfault, `kill -9`, an assertion.

The worker ([worker.c](codelab/worker.c)) finds the supervisor by name, introduces itself, and sends a heartbeat pulse every millisecond:

```c
int coid = name_open("codelab/guard", 0);
struct { uint16_t type, subtype; } hello = { _IO_MAX + 1, 0 };   /* our own message type */
MsgSend(coid, &hello, sizeof hello, &ok, sizeof ok);     /* guard records our connection */
for (unsigned n = 0;; n++) {
    MsgSendPulse(coid, 40, HEARTBEAT, (int)n);
    usleep(1000);
}
```

The supervisor ([guard.c](codelab/guard.c)) receives three kinds of input on one channel - messages, heartbeat pulses, and its own 10 ms timer pulse - and the kernel's disconnect pulse:

```c
name_attach_t *att = name_attach(NULL, "codelab/guard", 0);
...
int rcvid = MsgReceive(att->chid, &msg, sizeof msg, &info);
if (rcvid > 0) {                       /* a message: is it our worker saying hello? */
    if (msg.hdr.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }   /* name_open() */
    if (msg.hdr.type != HELLO || info.pid != worker) { MsgError(rcvid, EPERM); continue; }
    worker_scoid = info.scoid;         /* info.pid comes from the kernel, not from the sender */
    MsgReply(rcvid, EOK, &ok, sizeof ok);
    continue;                          /* a message is done; only pulses go on */
}
if (rcvid < 0) continue;
switch (msg.p.code) {                  /* pulses */
case HEARTBEAT:              if (msg.p.scoid == worker_scoid) last_hb = now_ms();   /* only the worker's connection */
                             break;
case _PULSE_CODE_DISCONNECT: if (msg.p.scoid == worker_scoid) worker = start(argv[1]);
                             ConnectDetach(msg.p.scoid); break;
case TICK:                   if (now_ms() - last_hb > 500) {
                                 if (worker > 0) kill(worker, SIGKILL);   /* disconnect pulse follows */
                                 if (worker_scoid < 0) worker = start(argv[1]);   /* died before hello */
                             } break;
}
```

Note the hang path: the supervisor only kills the frozen worker. The respawn then happens through the same disconnect path as a crash, so there is one recovery path to test, not two. The one exception is a worker that dies before it ever said hello: there is no connection to report on, so the timer path starts a new one directly.

```sh
qcc -Vgcc_ntox86_64 -Wall -o guard docs/codelab/guard.c
qcc -Vgcc_ntox86_64 -Wall -o worker docs/codelab/worker.c
# copy both, then on the target:
./guard ./worker &
kill -9 $(pidin -p worker -f a | tail -1)        # crash it
kill -STOP $(pidin -p worker -f a | tail -1)     # freeze it
```

**Checkpoint (our run):**

```
guard: started ./worker pid 888861
worker 888861: connected
guard: kernel says worker 888861 is gone -> respawn
guard: started ./worker pid 917534
worker 917534: connected
guard: no heartbeat for 500 ms -> kill 917534
guard: kernel says worker 917534 is gone -> respawn
guard: started ./worker pid 954399
worker 954399: connected
```

## Step 5 - make the takeover invisible (reading, 10 min)

Restarting a crashed controller is not enough if the machine stops in between. Tidal adds five things on top of steps 2-4; each is a few lines you can read:

1. **The supervisor drives while the worker is gone.** `tidal-guard` takes the actuator the moment it receives the disconnect pulse and continues the breath in progress with the same control law as the controller ([src/guard/tidal-guard.c](../src/guard/tidal-guard.c)). It sends its first command right away instead of waiting for its next tick; over 100 kills the blower was left without a command for 0.38 - 1.85 ms (median 0.84 ms), and a [kernel trace](takeover-trace.md) shows each step.
2. **The driver enforces who may drive.** `/dev/tidal/hw` is a resource manager, and every `devctl()` arrives with the sender's pid in `ctp->info.pid`, filled in by the kernel. The supervisor registers itself once (`DCMD_TIDAL_REGISTER_GUARD`; the driver checks with `iofunc_client_info_ext()` that the caller runs as root); from then on only that pid may change the owner, and only the controller pid the supervisor names may command the blower ([src/lungsim/lungsim.c](../src/lungsim/lungsim.c), `io_devctl`). The driver never takes authority from shared memory, so a misbehaving controller that scribbles over it still cannot fight the backup - `tidal-stat -A` tries exactly that. And when the supervisor itself dies, the driver sees its file close (`close_ocb`) and gives the blower back to the controller.
3. **State lives outside the process.** Breath timing, integrated volume and the controller's last command sit in shared memory, so both the backup and the respawned controller (`ventd -r`) continue the breath already in progress, and control is handed back only at the start of an exhalation after 200 ms of steady heartbeats.
4. **The driver may fail too.** The hardware (`tidal-plant`: blower, sensors, lung) is its own process, so when the driver `lungsim` dies the blower keeps its last command for up to 100 ms, like a real board. The supervisor notices on its next `devctl()` (`EBADF`), starts a new driver and registers with it. A *frozen* driver is harder, and worth trying yourself: `TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, ...)` before a `MsgSend()` frees you if the server never receives the message, but a resource manager's channel is created with `_NTO_CHF_UNBLOCK`, so once a stopped server *has* received it, your timeout only asks the server to let go, and a stopped server never answers. Two more traps: `devctl()` may make more than one kernel call (send the `_IO_DEVCTL` message with one `MsgSendv()` so the timeout covers it), and `close()` on the dead server's file is a message too. Tidal's guard therefore has a small watchdog thread that kills a driver whose call has been pending for 10 ms, before anything else touches it ([src/guard/tidal-guard.c](../src/guard/tidal-guard.c), `drv_watch`).
5. **Keep clients out of the supervisor's tick.** A server thread runs at the priority of the message it is handling (step 3). That is right for a settings server, but not for the supervisor: if the screen's requests arrived on the guard's tick channel, the tick thread would run at 12 while serving them. Tidal gives those requests their own channel (`tidal/guard-lab`) and thread; the only request that needs the driver is handed to the tick thread through a mailbox, so one thread talks to the driver. The tick thread also checks its own lateness: if a tick comes more than 5 ms late, the guard itself was not run (on this VM, the hypervisor held it up), and that time is not counted against the controller's heartbeats.

## Troubleshooting

| Symptom | Cause and fix |
|---|---|
| `qcc: command not found` | The SDP environment is not loaded in this shell: `source ~/qnx800/qnxsdp-env.sh`. |
| `make` in your own project "succeeds" but the target still runs the old program | Same cause: without the environment the build fails and an old binary gets copied. Check the timestamps of what you copy. |
| `ssh: connect to host 127.0.0.1 port 2240: Connection refused` | QEMU is still booting (give it 10-20 s), or the `hostfwd` option is missing from the QEMU command line. |
| `Permission denied (publickey)` | The image was built with a different public key than the one you pass with `-i`. Rebuild with `--ssh-ident=$HOME/.ssh/qnx_vm.pub`. |
| `name_open: No such file or directory` in the worker | Start the guard first; the worker looks it up by name. |
| `on: Operation not permitted` when choosing a priority | You are not root on the target. Log in as root, or give your user the `PROCMGR_AID_PRIORITY` ability. |
| Your supervisor sits in `REPLY` (see `pidin`) behind a stopped resource manager although you set `TimerTimeout` | The server received the message before it stopped; its channel has `_NTO_CHF_UNBLOCK`, so the kernel waits for the server to acknowledge the unblock. Kill the server from another thread (see step 5, item 4). |
| Huge worst-case jitter on an idle system | Expected in a nested VM (see step 3). Compare conditions with each other, not with hardware numbers. |

## Clean up

```sh
# in the QEMU console press Ctrl-A then X (or close its window) to stop the VM
rm -rf ~/qnxvm                      # the image; the SDP in ~/qnx800 can stay for next time
```

Inside the VM nothing persists outside `/data` unless you copied it there.

## What you built

- A periodic loop that the **kernel** wakes, through a timer pulse on a private, fixed-priority channel, and a way to measure it honestly (period jitter, not distance to an ideal grid).
- Evidence that on QNX **priority, not luck,** decides whether the loop is on time under load.
- A supervisor that is told by the **kernel** when a worker dies (`_PULSE_CODE_DISCONNECT`), finds a hung one from heartbeats, takes the worker's identity from the kernel (`_msg_info.pid`) instead of trusting what it says, and uses one recovery path for both.

## Exercises

Each takes 10-20 minutes and uses only the three files from this codelab. Tidal's sources show one way to do each.

1. **A server that stops after receiving.** Make `worker.c` also serve a request from `guard.c` (`MsgReceive`/`MsgReply`), freeze it with `slay -s STOP worker` while the guard waits for a reply, and watch the guard sit in `REPLY` in `pidin` even with `TimerTimeout`. Then add a second guard thread that kills the worker when a call has been pending for 10 ms. (Tidal: `gcall()` and `drv_watch()` in `src/guard/tidal-guard.c`.)
2. **Tell "stopped" from "slow".** Before killing, read the worker's thread state with `devctl(fd, DCMD_PROC_TIDSTATUS, ...)` on `/proc/<pid>/as`: `STATE_STOPPED` is a hang, `STATE_RUNNING` or `STATE_READY` may only be a busy CPU. (Tidal: `drv_state()`.)
3. **Do not count your own lateness.** In `guard.c`, if a tick arrives more than 5 ms late, the guard itself was not run; skip that interval when judging heartbeats, and never move a timestamp past "now": Tidal's first version did, an unsigned subtraction wrapped, and the guard reported a controller "hung for 18446744073705 ms". (Tidal: the `GUARD_PAUSE_NS` block.)

## Where to go next

- Run Tidal and press **Kill controller** in its dashboard: [README](../README.md#build-and-run).
- Run `tests/acceptance.py` to see the same behaviours checked automatically.
- Capture a kernel trace of the takeover with `tracelogger` (`scripts/trace-kill.sh` does it and prints the timeline) and open the `.kev` file in the QNX Momentics System Profiler to see the disconnect pulse arrive.
