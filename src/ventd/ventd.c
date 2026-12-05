/*
 * ventd - primary 1 kHz pressure-control ventilator loop.
 *
 *  - A periodic timer delivers a pulse every 1 ms to a private channel.
 *  - Each cycle does one devctl() round trip to /dev/tidal/hw: the actuator
 *    command goes in, the newest sensor sample comes out.
 *  - Breath state lives in shared memory, so if this process is killed and
 *    respawned by tidal-guard it resumes the breath already in progress.
 *  - Every cycle ends with a heartbeat pulse to tidal-guard.
 *  - A settings server thread (name_attach "tidal/vent") validates changes;
 *    QNX priority inheritance runs it at the priority of whoever asked.
 *
 * Research / education demo. Not a medical device.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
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

#define HB_MISS_LIMIT 3
#define CAL_CYCLES 1000     /* cycles used to estimate the true timer period */

static tidal_shm_t *shm;
static int hw_fd = -1;
static int guard_coid = -1;
static int resume_mode;
static slog2_buffer_t slog;

#define LOG(sev, ...) do { slog2f(slog, 0, sev, __VA_ARGS__); } while (0)

/* ---------- settings: seqlock between settings server and control loop ---------- */
static void settings_read(tidal_settings_t *out)
{
    uint32_t g1, g2;
    do {
        g1 = atomic_load_explicit(&shm->settings_gen, memory_order_acquire);
        *out = shm->settings;
        atomic_thread_fence(memory_order_acquire);
        g2 = atomic_load_explicit(&shm->settings_gen, memory_order_relaxed);
    } while ((g1 & 1) || g1 != g2);
}

static void settings_write(const tidal_settings_t *in)
{
    atomic_fetch_add_explicit(&shm->settings_gen, 1, memory_order_acq_rel);
    shm->settings = *in;
    atomic_fetch_add_explicit(&shm->settings_gen, 1, memory_order_release);
}

static int settings_valid(const tidal_settings_t *s)
{
    if (s->pinsp_cmh2o < 0 || s->pinsp_cmh2o > 40) return 0;
    if (s->peep_cmh2o < 0 || s->peep_cmh2o > 20) return 0;
    if (s->peep_cmh2o + s->pinsp_cmh2o > 50) return 0;
    if (s->rate_bpm < 4 || s->rate_bpm > 40) return 0;
    if (s->ti_s < 0.3f || s->ti_s > 3.0f) return 0;
    if (s->ti_s > 0.8f * 60.0f / s->rate_bpm) return 0;     /* I:E must leave time to exhale */
    if (s->trigger_lpm < 0.5f || s->trigger_lpm > 15) return 0;
    if (s->rise_ms < 0 || s->rise_ms > 600) return 0;
    if (s->alarm_ppeak < 10 || s->alarm_ppeak > 60) return 0;
    if (s->alarm_vt_low_ml < 0 || s->alarm_vt_low_ml > 2000) return 0;
    if (s->apnea_s < 5 || s->apnea_s > 60) return 0;
    return 1;
}

/* ---------- settings server ---------- */
static void *settings_thread(void *arg)
{
    (void)arg;
    pthread_setname_np(0, "settings");
    tidal_set_fifo(PRIO_SETTINGS);
    name_attach_t *att = name_attach(NULL, TIDAL_VENT_NAME, 0);
    if (!att) {
        LOG(SLOG2_ERROR, "name_attach %s failed: %s", TIDAL_VENT_NAME, strerror(errno));
        return NULL;
    }
    union { struct _pulse p; struct _io_connect c; tidal_msg_t m; } in;
    for (;;) {
        int rcvid = MsgReceive(att->chid, &in, sizeof in, NULL);
        if (rcvid < 0) continue;
        if (rcvid == 0) {                                  /* pulse */
            if (in.p.code == _PULSE_CODE_DISCONNECT) ConnectDetach(in.p.scoid);
            continue;
        }
        if (in.c.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        if (in.m.type < TIDAL_MSG_TYPE) { MsgError(rcvid, ENOSYS); continue; }
        tidal_reply_t r = { 0 };
        switch (in.m.type) {
        case MSG_SET_SETTINGS:
            if (!settings_valid(&in.m.settings)) { r.status = EINVAL; break; }
            settings_write(&in.m.settings);
            LOG(SLOG2_INFO, "settings: Pinsp %.1f PEEP %.1f RR %.1f Ti %.2f",
                in.m.settings.pinsp_cmh2o, in.m.settings.peep_cmh2o,
                in.m.settings.rate_bpm, in.m.settings.ti_s);
            break;
        case MSG_ACK_ALARMS:
            atomic_store(&shm->alarms_latched, atomic_load(&shm->alarms));
            break;
        case MSG_GET_SETTINGS:
            break;
        default:
            r.status = ENOSYS;
        }
        settings_read(&r.settings);
        MsgReply(rcvid, EOK, &r, sizeof r);
    }
    return NULL;
}

/* ---------- guard connection ---------- */
static void connect_guard(void)
{
    for (int i = 0; i < 200 && guard_coid < 0; i++) {
        guard_coid = name_open(TIDAL_GUARD_NAME, 0);
        if (guard_coid < 0) usleep(50000);
    }
    if (guard_coid < 0) {
        fprintf(stderr, "ventd: guard not found, running unsupervised\n");
        return;
    }
    tidal_msg_t m = { .type = MSG_HELLO, .pid = getpid() };
    tidal_reply_t r;
    MsgSend(guard_coid, &m, sizeof m, &r, sizeof r);
}

/* ---------- control loop ---------- */
typedef struct {
    float vol_ml, vte_ml, ppeak, peep_acc; int peep_n;   /* vol_ml = inspired, vte_ml = exhaled */
    float vt_last; uint64_t last_good_ns;
    int partial;            /* this breath was not fully observed while owning the actuator */
    int disc_ms, ok_ms, stuck_n; float last_paw;
    int insp_cut;
    uint32_t alarms;
} breath_acc_t;

static void end_of_breath(breath_acc_t *b, const tidal_settings_t *s, uint64_t now)
{
    if (b->partial) {           /* we took over mid-breath: do not judge a half breath */
        b->vol_ml = 0; b->vte_ml = 0; b->ppeak = 0; b->peep_acc = 0; b->peep_n = 0; b->insp_cut = 0;
        b->partial = 0;
        return;
    }
    shm->vt_ml = b->vte_ml;             /* report exhaled volume: a leak cannot inflate it */
    shm->vti_ml = b->vol_ml;
    shm->ppeak = b->ppeak;
    if (b->peep_n) shm->peep_meas = b->peep_acc / b->peep_n;
    uint64_t prev = atomic_load(&shm->breath_start_ns);
    if (prev && now > prev) shm->rr_meas = 60e9f / (float)(now - prev);

    if (b->vte_ml < s->alarm_vt_low_ml) b->alarms |= ALM_LOW_VT; else b->alarms &= ~ALM_LOW_VT;
    if (b->vol_ml < 60.0f && b->ppeak > s->peep_cmh2o + 0.7f * s->pinsp_cmh2o)
        b->alarms |= ALM_OCCLUSION;
    else
        b->alarms &= ~ALM_OCCLUSION;
    if (b->ppeak <= s->alarm_ppeak) b->alarms &= ~ALM_HIGH_PRESSURE;
    if (b->vte_ml > 100.0f) b->last_good_ns = now;
    b->vt_last = b->vte_ml;
    b->vte_ml = 0;
    b->vol_ml = 0; b->ppeak = 0; b->peep_acc = 0; b->peep_n = 0; b->insp_cut = 0;
}

static void *control_thread(void *arg)
{
    (void)arg;
    pthread_setname_np(0, "control");
    uint32_t cur_prio = PRIO_CONTROL;
    tidal_set_fifo(cur_prio);
    atomic_store(&shm->ctl_prio, cur_prio);

    /* Fixed-priority channel: receiving the timer pulse must not change our priority;
     * we decide it ourselves (see the degraded-priority demo). */
    int chid = ChannelCreate(_NTO_CHF_PRIVATE | _NTO_CHF_FIXED_PRIORITY);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, PRIO_CONTROL, PULSE_TICK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) < 0) {
        perror("ventd: timer_create");
        exit(1);
    }
    uint64_t t0 = (tidal_now_ns() / TIDAL_PERIOD_NS + 20) * TIDAL_PERIOD_NS;
    struct itimerspec its = {
        .it_value = { (time_t)(t0 / 1000000000ull), (long)(t0 % 1000000000ull) },
        .it_interval = { 0, TIDAL_PERIOD_NS },
    };
    timer_settime(tid, TIMER_ABSTIME, &its, NULL);

    tidal_settings_t s;
    settings_read(&s);
    breath_acc_t b = { .last_good_ns = tidal_now_ns() };
    float u = resume_mode ? shm->last_blower_cmd : s.peep_cmh2o;
    float integ = resume_mode ? shm->integ : 0.0f;
    uint32_t seq = 0;
    uint64_t ncyc = 0, t_first = 0, prev_now = 0, prev_wake = 0, ticks = 0;
    int was_mine = 0;
    tidal_xfer_t x;
    struct _pulse p;

    if (!resume_mode || atomic_load(&shm->breath_start_ns) == 0)
        atomic_store(&shm->breath_start_ns, t0);

    for (;;) {
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) < 0) continue;
        uint64_t now = tidal_now_ns();
        /* real elapsed time since the previous cycle (robust to a lost timer tick) */
        float dt = prev_now ? (float)(now - prev_now) / 1e9f : 0.001f;
        if (dt < 0.0002f) dt = 0.0002f;
        if (dt > 0.005f) dt = 0.005f;
        prev_now = now;

        /* ---- timing: period jitter ----
         * jitter = |actual interval - k*P|, where P is the timer's true period
         * (a whole number of kernel ticks; under virtualisation not exactly
         * 1.000 ms) estimated continuously as elapsed time / ticks seen, and k
         * is the number of ticks the interval spans (k > 1 means the timer
         * skipped ticks, which we count separately). No reference grid is
         * needed, so the metric cannot drift. */
        uint64_t lat = 0;
        ncyc++;
        if (ncyc == 1) {
            t_first = now;
        } else {
            double iv = (double)(now - prev_wake);
            double p_est = ticks ? (double)(prev_wake - t_first) / (double)ticks : (double)TIDAL_PERIOD_NS;
            double k = iv / p_est;
            uint64_t kk = k < 1.5 ? 1 : (uint64_t)(k + 0.5);
            ticks += kk;
            if (ncyc > CAL_CYCLES && k < 0.25) {
                /* a timer pulse that queued up while this thread could not run
                 * (e.g. demoted below a CPU storm): it is stale, so do not run a
                 * control cycle on it - count it as a missed cycle and wait for
                 * the next fresh tick instead of bursting through the backlog */
                atomic_fetch_add(&shm->skipped, 1);
                prev_wake = now;
                continue;
            }
            if (ncyc > CAL_CYCLES) {
                if (kk > 1) atomic_fetch_add(&shm->skipped, kk - 1);
                double d = iv - (double)kk * p_est;
                lat = (uint64_t)(d < 0 ? -d : d);
                if (lat > 500000) atomic_fetch_add(&shm->deadline_miss, 1);
                if ((ncyc & 1023) == 0) atomic_store(&shm->period_ps, (uint64_t)(p_est * 1000.0));
            }
        }
        prev_wake = now;
        if (ncyc > CAL_CYCLES) {
            unsigned bi = (unsigned)(lat / LAT_BUCKET_NS);
            if (bi >= LAT_BUCKETS) bi = LAT_BUCKETS - 1;
            atomic_fetch_add_explicit(&shm->lat_hist[bi], 1, memory_order_relaxed);
            if (lat > atomic_load(&shm->lat_max_ns)) atomic_store(&shm->lat_max_ns, (uint32_t)lat);
        }

        /* ---- priority requested by the operator (demo of a non-RT configuration) ---- */
        uint32_t want = atomic_load(&shm->want_prio);
        if (want != cur_prio) {
            struct sched_param sp = { .sched_priority = (int)want };
            pthread_setschedparam(pthread_self(), want == PRIO_CONTROL ? SCHED_FIFO : SCHED_RR, &sp);
            cur_prio = want;
            atomic_store(&shm->ctl_prio, cur_prio);
        }

        if ((atomic_load_explicit(&shm->settings_gen, memory_order_relaxed) & 1) == 0)
            settings_read(&s);

        /* ---- I/O: command in, sample out, one message ---- */
        x.cmd.owner = was_mine ? OWNER_VENTD : OWNER_NONE;
        x.cmd.seq = ++seq;
        x.cmd.blower_cmh2o = u;
        x.cmd.exhale_open = 0;
        if (devctl(hw_fd, DCMD_TIDAL_XFER, &x, sizeof x, NULL) != EOK) continue;
        int mine = (x.out.owner == OWNER_VENTD);
        if (mine && !was_mine) b.partial = 1;     /* ownership arrived mid-breath */
        float paw = x.out.paw_cmh2o, flow = x.out.flow_lpm;

        /* ---- breath state machine ---- */
        uint64_t bs = atomic_load(&shm->breath_start_ns);
        if (mine) {
            int insp = breath_in_insp(&s, now, bs) && !b.insp_cut;
            int trig = !insp && !(b.alarms & ALM_DISCONNECT) && flow > s.trigger_lpm &&
                       (float)(now - bs) / 1e9f > s.ti_s + 0.25f;
            if (breath_due(&s, now, bs) || trig) {
                end_of_breath(&b, &s, now);
                atomic_store(&shm->breath_start_ns, now);
                shm->vol_disp = 0;
                atomic_fetch_add(&shm->breath_count, 1);
                atomic_store(&shm->breath_triggered, (uint32_t)(trig && !breath_due(&s, now, bs)));
                bs = now;
            }
        }
        int insp = breath_in_insp(&s, now, bs) && !b.insp_cut;
        float target = insp ? breath_target(&s, now, bs) : s.peep_cmh2o;
        if (insp && paw > s.alarm_ppeak) {                 /* pressure limit: cycle to exhale */
            b.alarms |= ALM_HIGH_PRESSURE;
            b.insp_cut = 1;
            target = s.peep_cmh2o;
        }

        /* ---- PI + bounded feed-forward (shared with the guard, breath.h) ---- */
        if (mine) {
            u = pc_law(target, paw, flow, &integ, dt, s.peep_cmh2o);
        } else {
            integ = 0;                                     /* standby: start bumpless */
            float z = 0;
            u = pc_law(target, paw, flow, &z, 0, s.peep_cmh2o);
        }

        /* ---- volume, monitoring, alarms ---- */
        if (mine) {
            if (insp && flow > 0) b.vol_ml += flow / 60.0f * dt * 1000.0f;   /* L/min -> mL */
            if (!insp && flow < 0) b.vte_ml -= flow / 60.0f * dt * 1000.0f;
            shm->vol_disp += flow / 60.0f * dt * 1000.0f;
            if (shm->vol_disp < 0) shm->vol_disp = 0;
            if (paw > b.ppeak) b.ppeak = paw;
            if (!insp && breath_due(&s, now + 100000000ull, bs)) { b.peep_acc += paw; b.peep_n++; }
            /* disconnect: a large flow keeps leaving the circuit for 600 ms while the
             * airway pressure cannot build (an intact circuit fills within ~0.5 s) */
            if (flow > 40.0f && paw < s.peep_cmh2o + 0.5f * s.pinsp_cmh2o) { if (++b.disc_ms > 600) b.alarms |= ALM_DISCONNECT; b.ok_ms = 0; }
            else if (++b.ok_ms > 1000) { b.alarms &= ~ALM_DISCONNECT; b.disc_ms = 0; }
            if (paw == b.last_paw) { if (++b.stuck_n > 300) b.alarms |= ALM_SENSOR; }
            else { b.stuck_n = 0; b.alarms &= ~ALM_SENSOR; }
            b.last_paw = paw;
            if ((float)(now - b.last_good_ns) / 1e9f > s.apnea_s) b.alarms |= ALM_APNEA;
            else b.alarms &= ~ALM_APNEA;
            uint32_t keep = atomic_load(&shm->alarms) & ALM_CONTROLLER;   /* owned by guard */
            atomic_store(&shm->alarms, b.alarms | keep);
            atomic_fetch_or(&shm->alarms_latched, b.alarms);
            atomic_store(&shm->breath_phase, (uint32_t)insp);
            shm->last_blower_cmd = u;
            shm->integ = integ;
        }
        if (mine || x.out.owner == OWNER_NONE) {
            tidal_frame_t f = { .t_ns = now, .paw = paw, .flow = flow, .vol_ml = shm->vol_disp,
                                .target = target, .phase = (uint16_t)insp,
                                .owner = (uint16_t)x.out.owner,
                                .alarms = atomic_load(&shm->alarms), .lat_ns = (uint32_t)lat };
            tidal_push_frame(shm, &f);
        }
        was_mine = mine;

        if (guard_coid >= 0) MsgSendPulse(guard_coid, PRIO_GUARD, PULSE_HEARTBEAT, (int)(seq & 0x7fffffff));
        atomic_fetch_add_explicit(&shm->cycles, 1, memory_order_relaxed);
        uint64_t exec = tidal_now_ns() - now;
        if (exec > atomic_load(&shm->exec_max_ns)) atomic_store(&shm->exec_max_ns, (uint32_t)exec);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "r")) != -1) {
        if (opt == 'r') resume_mode = 1;
    }
    slog2_buffer_set_config_t cfg = { .buffer_set_name = "ventd", .num_buffers = 1,
        .verbosity_level = SLOG2_INFO, .buffer_config = { { .buffer_name = "ventd", .num_pages = 4 } } };
    slog2_register(&cfg, &slog, 0);

    for (int i = 0; i < 100 && !shm; i++) { shm = tidal_shm_map(0); if (!shm) usleep(50000); }
    for (int i = 0; i < 100 && hw_fd < 0; i++) { hw_fd = open(TIDAL_HW_PATH, O_RDWR); if (hw_fd < 0) usleep(50000); }
    if (!shm || hw_fd < 0) {
        fprintf(stderr, "ventd: lungsim not running (%s)\n", strerror(errno));
        return 1;
    }
    if (mlockall(MCL_CURRENT | MCL_FUTURE) < 0) perror("ventd: mlockall");
    atomic_store(&shm->ventd_pid, getpid());
    LOG(SLOG2_INFO, "ventd start pid %d resume %d", getpid(), resume_mode);

    tidal_set_fifo(PRIO_SETTINGS);          /* main thread only waits */
    pthread_t st, ct;
    pthread_create(&st, NULL, settings_thread, NULL);
    connect_guard();
    pthread_create(&ct, NULL, control_thread, NULL);
    printf("ventd: running (pid %d%s)\n", getpid(), resume_mode ? ", resumed" : "");
    fflush(stdout);
    pthread_join(ct, NULL);
    return 0;
}
