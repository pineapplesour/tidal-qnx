/*
 * tidal-guard - independent safety supervisor.
 *
 * Runs above the controller's priority and owns actuator arbitration.
 *  - ventd sends a heartbeat pulse every 1 ms cycle. If 20 cycles (20 ms) pass
 *    with no heartbeat, if the heartbeat rate stays below 800 Hz for 300 ms
 *    (the loop is alive but starved), or if airway pressure exceeds the safety
 *    limit, the guard takes the actuator (DCMD_TIDAL_SET_OWNER) and keeps the
 *    patient ventilated with the same pressure-control law, continuing the
 *    breath in progress (same shared breath clock).
 *  - The guard registers itself with the driver (DCMD_TIDAL_REGISTER_GUARD);
 *    the driver then accepts ownership changes only from this pid, and only
 *    the ventd pid the guard names (taken from the kernel's _msg_info, not
 *    from anything ventd claims) may drive the blower.
 *  - When ventd dies, the kernel delivers _PULSE_CODE_DISCONNECT on our
 *    channel; the guard respawns it with posix_spawn() in resume mode.
 *  - If ventd is alive but hung for 2 s, the guard kills and respawns it.
 *  - Once the new controller has produced 200 ms of steady heartbeats, the
 *    guard hands the actuator back at the start of an exhalation.
 *  - Backup breaths use the guard's own copy of the settings, which it accepts
 *    only from the current ventd (kernel pid) and only if they pass the same
 *    validation ventd applies. Settings never come from shared memory; the
 *    breath clock, the PI integrator and the last command are read from it
 *    (so the backup continues the same breath) and range-checked first.
 *  - Fault-lab requests from tidal-web (an unprivileged process) arrive as
 *    messages and are carried out here, only if the guard was started with -L.
 *  - If the guard itself dies, the driver notices its file descriptor close
 *    and returns the blower to the controller; a restarted guard re-registers
 *    and resumes supervising the running controller without taking over.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/slog2.h>
#include <secpol/secpol.h>
#include "tidal.h"
#include "breath.h"

#define GUARD_PAUSE_NS   (5ull * TIDAL_PERIOD_NS)    /* a tick this late means the guard was not run */
#define HB_TIMEOUT_NS    (20ull * TIDAL_PERIOD_NS)   /* hang detection; death is detected by the kernel */
#define HANG_KILL_NS     (2000ull * 1000000ull)
#define RESPAWN_DELAY_NS (150ull * 1000000ull)
#define HANDBACK_HB_NS   (200ull * 1000000ull)
#define OVERPRESSURE_MARGIN 8.0f
#define RATE_WINDOW_NS   (100ull * 1000000ull)        /* heartbeat-rate window */
#define RATE_MIN_PER_WIN 80                           /* < 800 Hz is too slow ... */
#define RATE_SLOW_WINS   3                            /* ... for 300 ms -> take over */

extern char **environ;
static tidal_shm_t *shm;
static int hw_fd = -1;
static const char *ventd_path = "/data/tidal/bin/ventd";
static const char *driver_path;          /* -d: restart the driver from here if it dies or hangs */
static int lab_enabled;
static tidal_settings_t gset;            /* the guard's own validated settings */
static uint32_t ventd_type;              /* tidal_ventd_t under a security policy, else 0 */
static slog2_buffer_t slog;
#define LOG(sev, ...) do { slog2f(slog, 0, sev, __VA_ARGS__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

enum { ST_MONITOR = 0, ST_BACKUP = 1, ST_HANDBACK = 2 };

static _Atomic uint64_t xfer_since;      /* start of the driver call in progress, 0 = none */
#define DRV_TIMEOUT_NS (2ull * 1000000ull)

/* Every call into the driver: kernel timeout on the send phase, and watched
 * by the driver-watch thread for the reply phase (see drv_watch). */
static int gcall(int dcmd, void *data, size_t n)
{
    atomic_store(&xfer_since, tidal_now_ns());
    int r = tidal_devctl_timed(hw_fd, dcmd, data, n, DRV_TIMEOUT_NS);
    atomic_store(&xfer_since, 0);
    return r;
}

static int set_owner(uint32_t o, pid_t ventd_pid)
{
    tidal_owner_t req = { .owner = o, .ventd_pid = ventd_pid };
    int r = gcall(DCMD_TIDAL_SET_OWNER, &req, sizeof req);
    if (r != EOK) LOG(SLOG2_ERROR, "guard: set_owner(%u) failed: %s", o, strerror(r));
    return r;
}

static pid_t spawn_ventd(int resume)
{
    char *args[] = { (char *)ventd_path, resume ? "-r" : NULL, NULL };
    pid_t pid;
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    /* Under a security policy the controller gets its own type (derive_type
     * tidal_guard_t ventd tidal_ventd_t), not the guard's; without one this does nothing. */
    secpol_posix_spawnattr_settypeid(NULL, &at, "ventd", 0);
    int r = posix_spawn(&pid, ventd_path, NULL, &at, args, environ);
    posix_spawnattr_destroy(&at);
    if (r != 0) {
        LOG(SLOG2_ERROR, "guard: spawn %s failed: %s", ventd_path, strerror(r));
        return -1;
    }
    atomic_fetch_add(&shm->restarts, 1);
    LOG(SLOG2_INFO, "guard: spawned ventd pid %d (resume=%d)", pid, resume);
    return pid;
}

static char pending_log[160];      /* logged after the first backup command, not before it */

/* Values shared with the controller are only hints: a controller that went
 * wrong may have written anything there before it died. */
static float sane_integ(void)
{
    float v = shm->integ;
    return isfinite(v) ? (v > PC_IMAX ? PC_IMAX : v < -PC_IMAX ? -PC_IMAX : v) : 0.0f;
}

static float sane_cmd(const tidal_settings_t *s)
{
    float v = shm->last_blower_cmd, hi = s->peep_cmh2o + s->pinsp_cmh2o;
    return isfinite(v) && v >= 0 && v <= hi ? v : s->peep_cmh2o;
}

static void takeover(uint64_t now, const char *why)
{
    set_owner(OWNER_GUARD, 0);
    snprintf(shm->takeover_why, sizeof shm->takeover_why, "%s", why);
    atomic_fetch_add(&shm->takeovers, 1);
    atomic_store(&shm->last_takeover_ns, now);
    atomic_fetch_or(&shm->alarms, ALM_CONTROLLER);
    atomic_fetch_or(&shm->alarms_latched, ALM_CONTROLLER);
    snprintf(pending_log, sizeof pending_log, "guard: TAKEOVER (%s), owner switched %llu us after detection", why,
             (unsigned long long)((tidal_now_ns() - now) / 1000));
}

/* ---------------- driver supervision ----------------
 * Every devctl to the driver carries a kernel timeout (TimerTimeout), so a
 * driver that hangs cannot stall the guard. A driver that fails (EBADF/ESRCH
 * after it died) or times out DRV_HUNG_N times in a row is declared lost:
 * killed if still there, restarted, and re-registered with. The hardware
 * keeps the blower at its last command for up to 100 ms meanwhile. */
#define DRV_HUNG_N     5
static int drv_down, drv_timeouts, drv_spawn_pending;
static pid_t drv_pid = -1;
static uint32_t drv_gen_lost;
static uint64_t drv_down_since, drv_last_ok;

/* A driver that received our message and then stopped never replies, and
 * resource-manager channels let the server delay the unblock, so the timeout
 * alone cannot free a REPLY-blocked caller. A small watchdog thread watches
 * every driver call; if one has been in progress for DRV_HANG_NS, it ends the
 * driver, which fails the call (and everyone else's) at once. */
#define DRV_HANG_NS (10ull * 1000000ull)
static _Atomic pid_t drv_pid_a = -1;     /* driver pid, for the watchdog thread */
static _Atomic int drv_killed_hung;

/* State of the driver's (single) thread, read from procfs: STATE_STOPPED for a
 * stopped driver, a blocked state for a deadlocked one, RUNNING/READY for one
 * that is computing - or that the hypervisor is not running. -1 if unknown. */
static int drv_state(pid_t pid)
{
    char p[32];
    snprintf(p, sizeof p, "/proc/%d/as", pid);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    procfs_status st;
    memset(&st, 0, sizeof st);
    st.tid = 1;
    int r = devctl(fd, DCMD_PROC_TIDSTATUS, &st, sizeof st, NULL);
    close(fd);
    return r == EOK ? st.state : -1;
}
#define DRV_RUNNING_HANG_NS (50ull * 1000000ull)   /* a driver that is "running" gets longer */

static void *drv_watch(void *arg)
{
    (void)arg;
    pthread_setname_np(0, "driver-watch");
    tidal_set_fifo(PRIO_GUARD + 1);
    uint64_t prev = tidal_now_ns();
    for (;;) {
        struct timespec ts = { 0, 1000000 };
        clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
        uint64_t now = tidal_now_ns(), since = atomic_load(&xfer_since);
        int paused = now - prev > 5000000ull;  /* we overslept too: the VM was paused, judge nothing */
        prev = now;
        if (paused || !since || now < since || now - since < DRV_HANG_NS) continue;
        /* Our call has been pending for 10 ms. If the driver has started on any
         * request (ventd's, at 1 kHz) in that time, it is not hung: our own thread
         * was merely held up between the reply and clearing xfer_since. */
        uint64_t busy = atomic_load(&shm->drv_busy_ns);
        if (busy > since && now - busy < DRV_HANG_NS) continue;
        pid_t d = atomic_load(&drv_pid_a);
        /* A stopped or blocked driver is hung now. One the kernel shows as running or
         * ready may be computing, or (on this VM) on a vCPU the hypervisor is not
         * running: give it until 50 ms, still well inside the board's 100 ms watchdog. */
        int stt = d > 0 ? drv_state(d) : -1;
        if ((stt == STATE_RUNNING || stt == STATE_READY) && now - since < DRV_RUNNING_HANG_NS) continue;
        if (d > 0 && kill(d, SIGKILL) == 0) {
            atomic_store(&drv_killed_hung, 1);
            atomic_store(&xfer_since, 0);
        }
    }
    return NULL;
}

static int gxfer(tidal_xfer_t *x)
{
    int r = gcall(DCMD_TIDAL_XFER, x, sizeof *x);
    if (r == EOK) { drv_timeouts = 0; drv_last_ok = tidal_now_ns(); return EOK; }
    if (r == ETIMEDOUT && ++drv_timeouts < DRV_HUNG_N) return r;   /* one slow reply is not a hang */
    if (r == ETIMEDOUT || atomic_exchange(&drv_killed_hung, 0)) return EDEADLK;
    return r;
}

static void drv_spawn(void)
{
    if (!driver_path) return;
    if (drv_pid > 0 && kill(drv_pid, 0) == 0) { drv_spawn_pending = 1; return; }   /* old one not reaped yet */
    char *args[] = { (char *)driver_path, NULL };
    pid_t pid;
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    secpol_posix_spawnattr_settypeid(NULL, &at, "driver", 0);   /* -> tidal_driver_t under a policy */
    int r = posix_spawn(&pid, driver_path, NULL, &at, args, environ);
    posix_spawnattr_destroy(&at);
    if (r != 0) { LOG(SLOG2_ERROR, "guard: spawn %s failed: %s", driver_path, strerror(r)); drv_spawn_pending = 1; return; }
    drv_pid = pid;
    drv_spawn_pending = 0;
    atomic_fetch_add(&shm->driver_restarts, 1);
    LOG(SLOG2_WARNING, "guard: started a new driver, pid %d", pid);
}

static void drv_lost(uint64_t now, int err)
{
    drv_down = 1;
    drv_down_since = now;
    drv_timeouts = 0;
    drv_gen_lost = atomic_load(&shm->driver_gen);
    if (drv_pid <= 0) drv_pid = atomic_load(&shm->lungsim_pid);
    /* end a hung driver before closing our file: close() is a message to the
     * driver too, and a stopped driver would never answer it */
    if (err == EDEADLK && drv_pid > 0) kill(drv_pid, SIGKILL);
    atomic_store(&drv_pid_a, -1);
    const char *why = err == EDEADLK ? "driver hung" : "driver died";
    if (err == EDEADLK) snprintf(shm->driver_why, sizeof shm->driver_why, "driver hung: no reply in 10 ms");
    else snprintf(shm->driver_why, sizeof shm->driver_why, "driver died (%s)", strerror(err));
    snprintf(shm->takeover_why, sizeof shm->takeover_why, "%s", why);
    atomic_store(&shm->driver_lost_ns, now);
    atomic_store(&shm->driver_detect_us, drv_last_ok ? (uint32_t)((tidal_now_ns() - drv_last_ok) / 1000) : 0);
    atomic_fetch_add(&shm->takeovers, 1);
    atomic_store(&shm->last_takeover_ns, now);
    atomic_fetch_or(&shm->alarms, ALM_DRIVER | ALM_CONTROLLER);
    atomic_fetch_or(&shm->alarms_latched, ALM_DRIVER | ALM_CONTROLLER);
    atomic_store(&shm->driving, OWNER_NONE);
    drv_spawn();
    LOG(SLOG2_ERROR, "guard: DRIVER LOST (%s, pid %d), %llu us after its last reply", shm->driver_why, drv_pid,
        (unsigned long long)(drv_last_ok ? (now - drv_last_ok) / 1000 : 0));
    if (hw_fd >= 0) { close(hw_fd); hw_fd = -1; }
}

/* Called every tick while the driver is down; returns 1 once the guard owns the blower again. */
static int drv_recover(uint64_t now)
{
    if (drv_spawn_pending) drv_spawn();
    if (atomic_load(&shm->driver_gen) == drv_gen_lost) return 0;       /* no new driver published yet */
    if (hw_fd < 0) hw_fd = open(TIDAL_HW_PATH, O_RDWR | O_CLOEXEC);
    if (hw_fd < 0) return 0;
    int r = gcall(DCMD_TIDAL_REGISTER_GUARD, NULL, 0);
    if (r != EOK) { LOG(SLOG2_ERROR, "guard: could not register with the new driver: %s", strerror(r)); return 0; }
    if (set_owner(OWNER_GUARD, 0) != EOK) return 0;
    drv_pid = atomic_load(&shm->lungsim_pid);
    atomic_store(&drv_pid_a, drv_pid);
    drv_down = 0;
    atomic_store(&shm->driver_down_ms, (uint32_t)((now - drv_down_since) / 1000000));
    atomic_fetch_and(&shm->alarms, ~ALM_DRIVER);
    snprintf(pending_log, sizeof pending_log, "guard: new driver pid %d registered, guard drives %llu us after losing the old one",
             drv_pid, (unsigned long long)((now - drv_down_since) / 1000));
    return 1;
}

/* Fault lab: change the controller's priority from outside, as a misconfigured
 * launcher or a privileged rogue process could. ventd does not cooperate: the
 * kernel moves its control thread (SchedSet on another process's thread). The
 * thread id comes from shared memory, so it is checked first: it must be a
 * thread of the controller the kernel told us about, currently at one of the
 * two control priorities. */
static int set_ctl_prio(pid_t ventd, int policy, int prio)
{
    if (ventd <= 0) return ESRCH;
    int tid = (int)atomic_load(&shm->ctl_tid);
    struct sched_param cur;
    int pol = SchedGet(ventd, tid, &cur);
    if (pol == -1) return errno;
    if (cur.sched_priority != PRIO_CONTROL && cur.sched_priority != PRIO_DEGRADED) return EINVAL;
    struct sched_param sp = { .sched_priority = prio };
    if (SchedSet(ventd, tid, policy, &sp) == -1) return errno;
    atomic_store(&shm->want_prio, (uint32_t)prio);
    LOG(SLOG2_WARNING, "guard: fault lab set ventd pid %d tid %d to %s %d (SchedSet)", ventd, tid,
        policy == SCHED_FIFO ? "SCHED_FIFO" : "SCHED_RR", prio);
    return EOK;
}

/* ---------------- fault lab: its own thread and channel ----------------
 * Lab requests come from the web server at its priority (12). They are served
 * here, not on the 1 kHz tick channel, so the supervisor's tick thread never
 * runs at a client's priority and never waits behind a lab request. The only
 * request that touches the driver (SET_PATIENT) is handed to the tick thread
 * through a mailbox, so that a single thread talks to the driver. */
static _Atomic pid_t ventd_a = -1, drv_pid_lab = -1;
static _Atomic int armed_a = 1;
static tidal_patient_t lab_pat;
static _Atomic int lab_pat_req, lab_pat_st;      /* req: 0 idle, 1 posted, 2 done */
static pthread_mutex_t gset_mx = PTHREAD_MUTEX_INITIALIZER;
static tidal_settings_t gset_pub;                /* copy of gset for lab replies */

static void *lab_thread(void *arg)
{
    (void)arg;
    pthread_setname_np(0, "fault-lab");
    struct sched_param sp = { .sched_priority = PRIO_WEB };
    pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    name_attach_t *la = name_attach(NULL, TIDAL_GUARD_LAB_NAME, 0);
    if (!la) { LOG(SLOG2_ERROR, "guard: name_attach %s: %s", TIDAL_GUARD_LAB_NAME, strerror(errno)); return NULL; }
    union { struct _pulse p; struct _io_connect c; tidal_msg_t m; } in;
    struct _msg_info info;
    for (;;) {
        int rcvid = MsgReceive(la->chid, &in, sizeof in, &info);
        if (rcvid < 0) continue;
        if (rcvid == 0) { if (in.p.code == _PULSE_CODE_DISCONNECT) ConnectDetach(in.p.scoid); continue; }
        if (in.c.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        tidal_reply_t r = { 0 };
        pid_t ventd = atomic_load(&ventd_a);
        if (in.m.type != MSG_LAB) r.status = ENOSYS;
        else if (!lab_enabled) r.status = EPERM;
        else switch (in.m.subtype) {
        case LAB_KILL:   r.status = ventd > 0 && kill(ventd, SIGKILL) == 0 ? EOK : ESRCH; break;
        case LAB_HANG:   r.status = ventd > 0 && kill(ventd, SIGSTOP) == 0 ? EOK : ESRCH; break;
        case LAB_RESUME: r.status = ventd > 0 && kill(ventd, SIGCONT) == 0 ? EOK : ESRCH; break;
        case LAB_RT_ON:  r.status = set_ctl_prio(ventd, SCHED_FIFO, PRIO_CONTROL); break;
        case LAB_RT_OFF: r.status = set_ctl_prio(ventd, SCHED_RR, PRIO_DEGRADED); break;
        case LAB_GUARD_ON:  atomic_store(&armed_a, 1); atomic_store(&shm->guard_armed, 1); break;
        case LAB_GUARD_OFF: atomic_store(&armed_a, 0); atomic_store(&shm->guard_armed, 0); break;
        case LAB_RESET_STATS:
            for (int i = 0; i < LAT_BUCKETS; i++) atomic_store(&shm->lat_hist[i], 0);
            atomic_store(&shm->lat_max_ns, 0);
            atomic_store(&shm->exec_max_ns, 0);
            atomic_store(&shm->deadline_miss, 0);
            atomic_store(&shm->skipped, 0);
            atomic_store(&shm->guard_tick_max_us, 0);
            atomic_store(&shm->hw_gap_max_us, 0);
            atomic_store(&shm->guard_pauses, 0);
            atomic_store(&shm->vm_pauses, 0);
            atomic_store(&shm->vm_pause_max_us, 0);
            atomic_store(&shm->guard_pause_max_us, 0);
            atomic_store(&shm->stats_reset_ns, tidal_now_ns());
            break;
        case LAB_CRASH_DRIVER: case LAB_HANG_DRIVER: {
            pid_t d = atomic_load(&drv_pid_lab);
            if (d <= 0) d = atomic_load(&shm->lungsim_pid);
            r.status = d > 0 && kill(d, in.m.subtype == LAB_CRASH_DRIVER ? SIGKILL : SIGSTOP) == 0 ? EOK : ESRCH;
            break;
        }
        case LAB_SET_PATIENT: {
            lab_pat = in.m.patient;
            atomic_store(&lab_pat_req, 1);       /* the tick thread does the driver call */
            int w = 0;
            while (atomic_load(&lab_pat_req) != 2 && w++ < 200) usleep(1000);
            int one = 1;
            if (atomic_compare_exchange_strong(&lab_pat_req, &one, 0)) r.status = ETIMEDOUT;   /* driver down */
            else { r.status = atomic_load(&lab_pat_st); atomic_store(&lab_pat_req, 0); }
            break;
        }
        case LAB_CRASH_GUARD:
            LOG(SLOG2_WARNING, "guard: fault lab asked the guard to crash itself");
            MsgReply(rcvid, EOK, &r, sizeof r);
            kill(getpid(), SIGKILL);
            break;
        default: r.status = ENOSYS;
        }
        if (in.m.type == MSG_LAB && r.status == EOK)
            LOG(SLOG2_INFO, "guard: fault lab request %d from pid %d", in.m.subtype, info.pid);
        pthread_mutex_lock(&gset_mx); r.settings = gset_pub; pthread_mutex_unlock(&gset_mx);
        MsgReply(rcvid, EOK, &r, sizeof r);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int opt, spawn_first = 0, restarted = 0;
    while ((opt = getopt(argc, argv, "sLp:d:")) != -1) {
        if (opt == 's') spawn_first = 1;
        if (opt == 'L') lab_enabled = 1;
        if (opt == 'p') ventd_path = optarg;
        if (opt == 'd') driver_path = optarg;
    }
    slog2_buffer_set_config_t cfg = { .buffer_set_name = "tidal-guard", .num_buffers = 1,
        .verbosity_level = SLOG2_INFO, .buffer_config = { { .buffer_name = "guard", .num_pages = 4 } } };
    slog2_register(&cfg, &slog, 0);
    ventd_type = tidal_policy_type("tidal_ventd_t");
    signal(SIGCHLD, SIG_IGN);              /* children we start (ventd, the driver) are reaped by the kernel */

    for (int i = 0; i < 100 && !shm; i++) { shm = tidal_shm_map(0); if (!shm) usleep(50000); }
    for (int i = 0; i < 100 && hw_fd < 0; i++) { hw_fd = open(TIDAL_HW_PATH, O_RDWR | O_CLOEXEC); if (hw_fd < 0) usleep(50000); }
    if (!shm || hw_fd < 0) {
        fprintf(stderr, "tidal-guard: lungsim not running\n");
        return 1;
    }
    mlockall(MCL_CURRENT | MCL_FUTURE);
    tidal_set_fifo(PRIO_GUARD);
    int rr = devctl(hw_fd, DCMD_TIDAL_REGISTER_GUARD, NULL, 0, NULL);
    if (rr != EOK) {
        fprintf(stderr, "tidal-guard: driver refused registration: %s\n", strerror(rr));
        return 1;
    }

    name_attach_t *att = name_attach(NULL, TIDAL_GUARD_NAME, 0);
    if (!att) {
        perror("tidal-guard: name_attach");
        return 1;
    }
    /* 1 kHz watchdog tick on the same channel as heartbeats and disconnect pulses. */
    int coid = ConnectAttach(0, 0, att->chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, PRIO_GUARD, PULSE_TICK, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { .it_value = { 0, 1000000 }, .it_interval = { 0, 1000000 } };
    timer_settime(tid, 0, &its, NULL);

    tidal_default_settings(&gset);
    {   /* Restarted guard: a controller may already be driving. Then do not take
         * the blower; give it a moment to say hello and supervise from there. */
        tidal_xfer_t x0 = { .cmd = { .owner = OWNER_NONE } };
        devctl(hw_fd, DCMD_TIDAL_XFER, &x0, sizeof x0, NULL);
        if (x0.out.owner == OWNER_VENTD) restarted = 1;
    }
    drv_pid = atomic_load(&shm->lungsim_pid);
    atomic_store(&drv_pid_a, drv_pid);
    { pthread_t wt; pthread_create(&wt, NULL, drv_watch, NULL); }
    if (drv_state(drv_pid) < 0) LOG(SLOG2_WARNING, "guard: cannot read the driver's thread state; a running driver will be judged hung after 10 ms");
    pthread_mutex_lock(&gset_mx); gset_pub = gset; pthread_mutex_unlock(&gset_mx);
    int state = restarted ? ST_MONITOR : ST_BACKUP;
    if (!restarted) set_owner(OWNER_GUARD, 0);      /* hold the blower until a controller says hello */
    else spawn_first = 0;
    atomic_store(&shm->guard_state, state);
    uint64_t grace_until = restarted ? tidal_now_ns() + 1000000000ull : 0;
    int armed = 1;
    if (restarted) armed = atomic_load(&shm->guard_armed) != 0;     /* keep the lab state we inherit */
    else { atomic_store(&shm->guard_armed, 1); atomic_store(&shm->want_prio, PRIO_CONTROL); }
    atomic_store(&armed_a, armed);
    uint64_t prev_tick = 0;
    uint64_t last_hb = 0, hb_since = 0, dead_since = restarted ? 0 : tidal_now_ns(), backup_since = tidal_now_ns();
    pid_t ventd = -1;
    int ventd_scoid = -1, hello_seen = 0, over_ms = 0;
    uint64_t win_start = 0;
    int win_hb = 0, slow_wins = 0, last_rate = 0;
    float integ = 0, u_prev = 0;
    uint32_t seq = 0;
    if (spawn_first) ventd = spawn_ventd(0);
    if (lab_enabled) { pthread_t lt; pthread_create(&lt, NULL, lab_thread, NULL); }
    LOG(SLOG2_INFO, "tidal-guard: armed (pid %d)%s%s", getpid(), restarted ? ", supervising the running controller" : "",
        lab_enabled ? ", fault lab enabled" : "");

    union { struct _pulse p; struct _io_connect c; tidal_msg_t m; } in;
    struct _msg_info info;
    for (;;) {
        atomic_store(&ventd_a, ventd);         /* for the fault-lab thread */
        atomic_store(&drv_pid_lab, drv_pid);
        int rcvid = MsgReceive(att->chid, &in, sizeof in, &info);
        if (rcvid < 0) continue;
        uint64_t now = tidal_now_ns();
        armed = atomic_load(&armed_a);
        if (rcvid > 0) {
            if (in.c.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
            tidal_reply_t r = { 0 };
            if (in.m.type == MSG_HELLO) {
                /* Only a root process may become the supervised controller, and not while
                 * the current one is alive: a compromised UI cannot replace ventd. */
                struct _client_info *ci = NULL;
                int st = ConnectClientInfoExt(info.scoid, &ci, 0) == -1 ? errno
                         : ci->cred.euid != 0 ? EPERM
                         : (ventd_type && info.type_id != ventd_type) ? EPERM   /* policy: the controller's type */
                         : (ventd > 0 && info.pid != ventd && kill(ventd, 0) == 0) ? EBUSY : EOK;
                ClientInfoExtFree(&ci);
                if (st != EOK) {
                    LOG(SLOG2_WARNING, "guard: refused hello from pid %d (%s)", info.pid, strerror(st));
                    r.status = st;
                    MsgReply(rcvid, EOK, &r, sizeof r);
                    continue;
                }
                ventd = info.pid;              /* identity from the kernel, not from the message */
                ventd_scoid = info.scoid;
                hello_seen = 1;
                hb_since = 0;
                if (in.m.subtype == HELLO_OFFER && tidal_settings_valid(&in.m.settings)) gset = in.m.settings;
                LOG(SLOG2_INFO, "guard: hello from ventd pid %d (%s)", ventd,
                    in.m.subtype == HELLO_RESUME ? "resuming, given the guard's settings" : "settings offered");
            } else if (in.m.type == MSG_SETTINGS) {
                if (info.pid != ventd) r.status = EPERM;                /* only the current controller */
                else if (!tidal_settings_valid(&in.m.settings)) r.status = EINVAL;
                else gset = in.m.settings;
            } else {
                r.status = ENOSYS;
            }
            r.settings = gset;
            pthread_mutex_lock(&gset_mx); gset_pub = gset; pthread_mutex_unlock(&gset_mx);
            MsgReply(rcvid, EOK, &r, sizeof r);
            continue;
        }

        switch (in.p.code) {
        case PULSE_HEARTBEAT:
            if (in.p.scoid != ventd_scoid) continue;   /* only the controller's own connection counts */
            win_hb++;
            if (!hb_since || now - last_hb > HB_TIMEOUT_NS) hb_since = now;
            last_hb = now;
            continue;
        case _PULSE_CODE_DISCONNECT:
            /* The kernel tells us a client connection died: if it was ventd, it is gone. */
            if (in.p.scoid == ventd_scoid) {
                snprintf(pending_log, sizeof pending_log, "guard: ventd (pid %d) connection lost", ventd);
                ventd = -1; ventd_scoid = -1; hello_seen = 0; last_hb = 0;
                if (!dead_since) dead_since = now;
                if (state == ST_MONITOR && armed) {
                    /* no need to wait for a heartbeat timeout: the kernel told us it is gone */
                    takeover(now, "controller process died");
                    state = ST_BACKUP; backup_since = now; integ = sane_integ(); u_prev = sane_cmd(&gset);
                    atomic_store(&shm->guard_state, state);
                    ConnectDetach(in.p.scoid);
                    break;              /* send the first backup command now, not at the next tick */
                }
            }
            ConnectDetach(in.p.scoid);
            continue;
        case PULSE_TICK:
            break;
        default:
            continue;
        }

        /* ---------------- 1 kHz watchdog tick ---------------- */
        tidal_settings_t s = gset;
        tidal_xfer_t x = { .cmd = { .owner = OWNER_NONE } };
        if (prev_tick && (now - prev_tick) / 1000 > atomic_load(&shm->guard_tick_max_us))
            atomic_store(&shm->guard_tick_max_us, (uint32_t)((now - prev_tick) / 1000));
        if (prev_tick && now - prev_tick > GUARD_PAUSE_NS) {
            /* The guard itself was not run for a while (on this VM: the hypervisor
             * withheld the vCPU). Heartbeats that ventd sent meanwhile may still be
             * queued behind this higher-priority tick, so do not count the time the
             * guard was not running against the controller. A dead controller is
             * still reported by the kernel at once (disconnect pulse). */
            uint64_t lost = now - prev_tick - TIDAL_PERIOD_NS;
            /* heartbeats processed before this tick may already be recent: never
             * move a timestamp past now (unsigned now - last_hb would wrap) */
            if (last_hb) last_hb = last_hb + lost < now ? last_hb + lost : now;
            if (win_start) win_start = win_start + lost < now ? win_start + lost : now;
            atomic_fetch_add(&shm->guard_pauses, 1);
            if (lost / 1000 > atomic_load(&shm->guard_pause_max_us))
                atomic_store(&shm->guard_pause_max_us, (uint32_t)(lost / 1000));
        }
        float dt = prev_tick ? (float)(now - prev_tick) / 1e9f : 0.001f;
        if (dt > 0.005f) dt = 0.005f;
        prev_tick = now;
        int hb_ok = hello_seen && last_hb && (now - last_hb) <= HB_TIMEOUT_NS;
        if (grace_until && (hb_ok || now > grace_until)) grace_until = 0;
        /* heartbeat rate over 100 ms windows: a loop that is alive but starved of
         * CPU still sends heartbeats, just too few of them */
        if (!win_start) win_start = now;
        if (now - win_start >= RATE_WINDOW_NS) {
            last_rate = (int)((uint64_t)win_hb * 1000000000ull / (now - win_start));
            slow_wins = (hb_ok && win_hb < RATE_MIN_PER_WIN) ? slow_wins + 1 : 0;
            win_hb = 0;
            win_start = now;
        }
        int too_slow = slow_wins >= RATE_SLOW_WINS;

        if (drv_down) {                        /* no driver: nobody can command the blower */
            if (!drv_recover(now)) continue;
            state = ST_BACKUP;                 /* drive first, hand back once ventd is steady */
            backup_since = now;
            integ = sane_integ(); u_prev = sane_cmd(&gset);
        }
        if (atomic_load(&lab_pat_req) == 1) {  /* patient change posted by the fault-lab thread */
            atomic_store(&lab_pat_st, gcall(DCMD_TIDAL_SET_PATIENT, &lab_pat, sizeof lab_pat));
            atomic_store(&lab_pat_req, 2);
        }

        if (state == ST_MONITOR) {
            int dr = gxfer(&x);                /* read-only sample, also a driver liveness check */
            if (dr == ETIMEDOUT) continue;
            if (dr != EOK) { drv_lost(now, dr); continue; }
            if (x.out.paw_cmh2o > s.alarm_ppeak + OVERPRESSURE_MARGIN) over_ms++; else over_ms = 0;
            if (grace_until) {                 /* restarted guard waiting for the controller's hello */
                atomic_store(&shm->driving, x.out.owner);
                atomic_store(&shm->guard_state, state);
                continue;
            }
            atomic_store(&shm->driving, hb_ok ? OWNER_VENTD : OWNER_NONE);
            if (!hb_ok && !armed) {            /* nobody commands the blower: say so, top priority */
                atomic_fetch_or(&shm->alarms, ALM_NO_VENT);
                atomic_fetch_or(&shm->alarms_latched, ALM_NO_VENT);
                shm->vol_disp = 0;
            } else atomic_fetch_and(&shm->alarms, ~ALM_NO_VENT);
            if (!hb_ok) {
                atomic_fetch_or(&shm->alarms, ALM_CONTROLLER);
                atomic_fetch_or(&shm->alarms_latched, ALM_CONTROLLER);
            }
            if (!hb_ok && !armed) {
                /* Nobody is driving (only possible while disarmed): keep recording what
                 * the patient experiences so the screen shows it. When armed, this tick
                 * takes over below and records its own frame. */
                tidal_frame_t f = { .t_ns = now, .paw = x.out.paw_cmh2o, .flow = x.out.flow_lpm,
                                    .vol_ml = shm->vol_disp, .target = 0, .owner = OWNER_NONE,
                                    .alarms = atomic_load(&shm->alarms) };
                tidal_push_frame(shm, &f);
            }
            if (armed && (!hb_ok || over_ms > 50 || too_slow)) {
                char why[64];
                if (over_ms > 50) snprintf(why, sizeof why, "overpressure");
                else if (!hb_ok) snprintf(why, sizeof why, "missed heartbeats");
                else snprintf(why, sizeof why, "control loop too slow: %d Hz", last_rate);
                takeover(now, why);
                state = ST_BACKUP;
                backup_since = now;
                integ = sane_integ(); u_prev = sane_cmd(&gset);
                if (!hb_ok && !dead_since) dead_since = now;
                over_ms = 0;
            }
            atomic_store(&shm->guard_state, state);
            if (state == ST_MONITOR && pending_log[0]) {
                LOG(SLOG2_WARNING, "%s", pending_log);
                pending_log[0] = 0;
            }
            continue;
        }

        /* ---------------- backup ventilation ---------------- */
        atomic_store(&shm->driving, OWNER_GUARD);
        atomic_fetch_and(&shm->alarms, ~ALM_NO_VENT);
        uint64_t bs = atomic_load(&shm->breath_start_ns);
        if (bs > now || now - bs > (uint64_t)(2.0f * 60.0f / s.rate_bpm * 1e9f)) bs = 0;   /* implausible clock */
        if (bs == 0 || breath_due(&s, now, bs)) {
            atomic_store(&shm->breath_start_ns, now);
            atomic_fetch_add(&shm->breath_count, 1);
            bs = now;
            shm->vol_disp = 0;
        }
        int insp = breath_in_insp(&s, now, bs);
        float target = insp ? breath_target(&s, now, bs) : s.peep_cmh2o;
        /* first read the sample with the previous command, then compute */
        x.cmd.owner = OWNER_GUARD;
        x.cmd.seq = ++seq;
        x.cmd.blower_cmh2o = u_prev;
        {
            int dr = gxfer(&x);
            if (dr == ETIMEDOUT) continue;
            if (dr != EOK) { drv_lost(now, dr); continue; }
        }
        float paw = x.out.paw_cmh2o, flow = x.out.flow_lpm;
        shm->vol_disp += flow / 60.0f * dt * 1000.0f;
        if (shm->vol_disp < 0) shm->vol_disp = 0;
        float u = pc_law(target, paw, flow, &integ, dt, s.peep_cmh2o);   /* same law as ventd */
        if (paw > s.alarm_ppeak) u = s.peep_cmh2o;          /* never push past the limit */
        if (u < 0) u = 0;
        if (u > 60) u = 60;
        u_prev = u;
        shm->last_blower_cmd = u;
        atomic_store(&shm->breath_phase, (uint32_t)insp);
        tidal_frame_t f = { .t_ns = now, .paw = paw, .flow = flow, .vol_ml = shm->vol_disp, .target = target,
                            .phase = (uint16_t)insp, .owner = OWNER_GUARD,
                            .alarms = atomic_load(&shm->alarms) };
        tidal_push_frame(shm, &f);
        if (pending_log[0]) {
            LOG(SLOG2_WARNING, "%s", pending_log);
            pending_log[0] = 0;
        }

        /* recovery management */
        if (!hb_ok) {
            if (ventd > 0 && last_hb && now - last_hb > HANG_KILL_NS) {
                LOG(SLOG2_WARNING, "guard: ventd pid %d hung for %llu ms, killing",
                    ventd, (unsigned long long)((now - last_hb) / 1000000));
                kill(ventd, SIGKILL);
                ventd = -1; hello_seen = 0; last_hb = 0;
                dead_since = now;
            }
            if (ventd <= 0 && dead_since && now - dead_since > RESPAWN_DELAY_NS) {
                ventd = spawn_ventd(1);
                dead_since = 0;
                last_hb = 0;
            }
            state = ST_BACKUP;
        } else if (now - hb_since > HANDBACK_HB_NS && slow_wins == 0 && last_rate >= 950 && !insp &&
                   (now - bs) > (uint64_t)(s.ti_s * 1e9f) + 50000000ull &&
                   now - backup_since > HANDBACK_HB_NS) {
            /* steady heartbeats for 200 ms and we are early in exhalation: hand back */
            if (set_owner(OWNER_VENTD, ventd) == EOK) {
                state = ST_MONITOR;
                atomic_store(&shm->last_handback_ns, now);
                atomic_fetch_and(&shm->alarms, ~ALM_CONTROLLER);
                LOG(SLOG2_INFO, "guard: handed actuator back to ventd pid %d after %llu ms",
                    ventd, (unsigned long long)((now - backup_since) / 1000000));
                dead_since = 0;
            }
        } else {
            state = ST_HANDBACK;
        }
        atomic_store(&shm->guard_state, state == ST_HANDBACK ? 2 : (state == ST_BACKUP ? 1 : 0));
        if (state == ST_HANDBACK) state = ST_BACKUP;          /* still ventilating */
    }
}
