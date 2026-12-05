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
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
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
#include <sys/slog2.h>
#include "tidal.h"
#include "breath.h"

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
static slog2_buffer_t slog;
#define LOG(sev, ...) do { slog2f(slog, 0, sev, __VA_ARGS__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

enum { ST_MONITOR = 0, ST_BACKUP = 1, ST_HANDBACK = 2 };

static int set_owner(uint32_t o, pid_t ventd_pid)
{
    tidal_owner_t req = { .owner = o, .ventd_pid = ventd_pid };
    int r = devctl(hw_fd, DCMD_TIDAL_SET_OWNER, &req, sizeof req, NULL);
    if (r != EOK) LOG(SLOG2_ERROR, "guard: set_owner(%u) failed: %s", o, strerror(r));
    return r;
}

static pid_t spawn_ventd(int resume)
{
    char *args[] = { (char *)ventd_path, resume ? "-r" : NULL, NULL };
    pid_t pid;
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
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

static void takeover(uint64_t now, const char *why)
{
    set_owner(OWNER_GUARD, 0);
    snprintf(shm->takeover_why, sizeof shm->takeover_why, "%s", why);
    atomic_fetch_add(&shm->takeovers, 1);
    atomic_store(&shm->last_takeover_ns, now);
    atomic_fetch_or(&shm->alarms, ALM_CONTROLLER);
    atomic_fetch_or(&shm->alarms_latched, ALM_CONTROLLER);
    LOG(SLOG2_WARNING, "guard: TAKEOVER (%s) in %llu us", why,
        (unsigned long long)((tidal_now_ns() - now) / 1000));
}

int main(int argc, char **argv)
{
    int opt, spawn_first = 0;
    while ((opt = getopt(argc, argv, "sp:")) != -1) {
        if (opt == 's') spawn_first = 1;
        if (opt == 'p') ventd_path = optarg;
    }
    slog2_buffer_set_config_t cfg = { .buffer_set_name = "tidal-guard", .num_buffers = 1,
        .verbosity_level = SLOG2_INFO, .buffer_config = { { .buffer_name = "guard", .num_pages = 4 } } };
    slog2_register(&cfg, &slog, 0);

    for (int i = 0; i < 100 && !shm; i++) { shm = tidal_shm_map(0); if (!shm) usleep(50000); }
    for (int i = 0; i < 100 && hw_fd < 0; i++) { hw_fd = open(TIDAL_HW_PATH, O_RDWR); if (hw_fd < 0) usleep(50000); }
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

    /* Hold the actuator ourselves until a controller says hello. */
    set_owner(OWNER_GUARD, 0);
    int state = ST_BACKUP;
    atomic_store(&shm->guard_state, state);
    uint64_t prev_tick = 0;
    uint64_t last_hb = 0, hb_since = 0, dead_since = tidal_now_ns(), backup_since = tidal_now_ns();
    pid_t ventd = -1;
    int ventd_scoid = -1, hello_seen = 0, over_ms = 0;
    uint64_t win_start = 0;
    int win_hb = 0, slow_wins = 0, last_rate = 0;
    float integ = 0;
    uint32_t seq = 0;
    if (spawn_first) ventd = spawn_ventd(0);
    LOG(SLOG2_INFO, "tidal-guard: armed (pid %d)", getpid());

    union { struct _pulse p; struct _io_connect c; tidal_msg_t m; } in;
    struct _msg_info info;
    for (;;) {
        int rcvid = MsgReceive(att->chid, &in, sizeof in, &info);
        if (rcvid < 0) continue;
        uint64_t now = tidal_now_ns();
        if (rcvid > 0) {
            if (in.c.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
            if (in.m.type == MSG_HELLO) {
                ventd = info.pid;              /* identity from the kernel, not from the message */
                ventd_scoid = info.scoid;
                hello_seen = 1;
                hb_since = 0;
                LOG(SLOG2_INFO, "guard: hello from ventd pid %d", ventd);
            }
            tidal_reply_t r = { 0 };
            MsgReply(rcvid, EOK, &r, sizeof r);
            continue;
        }

        switch (in.p.code) {
        case PULSE_HEARTBEAT:
            win_hb++;
            if (!hb_since || now - last_hb > HB_TIMEOUT_NS) hb_since = now;
            last_hb = now;
            continue;
        case _PULSE_CODE_DISCONNECT:
            /* The kernel tells us a client connection died: if it was ventd, it is gone. */
            if (in.p.scoid == ventd_scoid) {
                LOG(SLOG2_WARNING, "guard: ventd (pid %d) connection lost", ventd);
                ventd = -1; ventd_scoid = -1; hello_seen = 0; last_hb = 0;
                if (!dead_since) dead_since = now;
                if (state == ST_MONITOR && atomic_load(&shm->guard_armed)) {
                    /* no need to wait for a heartbeat timeout: the kernel told us it is gone */
                    takeover(now, "controller process died");
                    state = ST_BACKUP; backup_since = now; integ = shm->integ;
                    atomic_store(&shm->guard_state, state);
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
        int armed = atomic_load(&shm->guard_armed);
        tidal_settings_t s = shm->settings;          /* small race is harmless for backup */
        tidal_xfer_t x = { .cmd = { .owner = OWNER_NONE } };
        float dt = prev_tick ? (float)(now - prev_tick) / 1e9f : 0.001f;
        if (dt > 0.005f) dt = 0.005f;
        prev_tick = now;
        int hb_ok = hello_seen && last_hb && (now - last_hb) <= HB_TIMEOUT_NS;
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

        if (state == ST_MONITOR) {
            devctl(hw_fd, DCMD_TIDAL_XFER, &x, sizeof x, NULL);   /* read-only sample */
            if (x.out.paw_cmh2o > s.alarm_ppeak + OVERPRESSURE_MARGIN) over_ms++; else over_ms = 0;
            atomic_store(&shm->driving, hb_ok ? OWNER_VENTD : OWNER_NONE);
            if (!hb_ok) {
                /* Nobody is driving (only possible while disarmed): keep recording what
                 * the patient experiences so the screen shows it. */
                atomic_fetch_or(&shm->alarms, ALM_CONTROLLER);
                atomic_fetch_or(&shm->alarms_latched, ALM_CONTROLLER);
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
                integ = shm->integ;
                if (!hb_ok && !dead_since) dead_since = now;
                over_ms = 0;
            }
            atomic_store(&shm->guard_state, state);
            continue;
        }

        /* ---------------- backup ventilation ---------------- */
        atomic_store(&shm->driving, OWNER_GUARD);
        uint64_t bs = atomic_load(&shm->breath_start_ns);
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
        x.cmd.blower_cmh2o = shm->last_blower_cmd;
        devctl(hw_fd, DCMD_TIDAL_XFER, &x, sizeof x, NULL);
        float paw = x.out.paw_cmh2o, flow = x.out.flow_lpm;
        shm->vol_disp += flow / 60.0f * dt * 1000.0f;
        if (shm->vol_disp < 0) shm->vol_disp = 0;
        float u = pc_law(target, paw, flow, &integ, dt, s.peep_cmh2o);   /* same law as ventd */
        if (paw > s.alarm_ppeak) u = s.peep_cmh2o;          /* never push past the limit */
        if (u < 0) u = 0;
        if (u > 60) u = 60;
        shm->last_blower_cmd = u;
        atomic_store(&shm->breath_phase, (uint32_t)insp);
        tidal_frame_t f = { .t_ns = now, .paw = paw, .flow = flow, .vol_ml = shm->vol_disp, .target = target,
                            .phase = (uint16_t)insp, .owner = OWNER_GUARD,
                            .alarms = atomic_load(&shm->alarms) };
        tidal_push_frame(shm, &f);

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
