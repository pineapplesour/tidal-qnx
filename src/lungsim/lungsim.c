/*
 * lungsim - simulated ventilator hardware + patient lung, published as a
 * QNX resource manager at /dev/tidal/hw.
 *
 * The control software talks to it exactly as it would talk to a real
 * blower/sensor driver: open() + devctl(). One devctl round trip per control
 * cycle carries the actuator command in and the latest sensor sample out.
 *
 * Physics (single-compartment lung, turbine blower with active exhalation):
 *   blower:  Pb' = (cmd - Pb) / tau
 *   circuit: Paw = (Pb/Rin + Palv/Raw) / (1/Rin + 1/Raw + 1/Rleak)
 *   lung:    Palv = V/C - Pmus(t),  V' = (Paw - Palv)/Raw
 *   sensors: Paw and blower-outlet flow (Pb - Paw)/Rin, with noise
 *
 * Actuator ownership is arbitrated here: only the safety guard may change
 * the owner, and commands from anyone else are counted and dropped. If no
 * accepted command arrives for 100 ms the "hardware" stops the blower,
 * which is what would happen to a patient if the controller simply died.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include "tidal.h"

#define SUBSTEPS 4
#define R_IN     2.0f      /* blower-to-wye resistance cmH2O/(L/s) */
#define TAU_S    0.015f    /* blower motor time constant */
#define HW_WATCHDOG_NS (100ull * 1000000ull)

static tidal_shm_t *shm;
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;

/* plant state (guarded by mtx) */
static tidal_patient_t pat = { .r_cmh2o_lps = 10.0f, .c_ml_cmh2o = 40.0f,
                               .effort_cmh2o = 0.0f, .effort_bpm = 18.0f,
                               .fault = FAULT_NONE };
static float vol_l;          /* lung volume above FRC */
static float pb;             /* blower actual */
static float cmd_pb;         /* last accepted command */
static uint32_t owner = OWNER_NONE;
static uint32_t seq_applied;
static uint32_t rejected;
static uint64_t last_cmd_ns;      /* hardware watchdog window */
static uint64_t last_accept_ns;   /* time of the last accepted blower command, from anyone */
static int handover_pending;      /* owner changed; the next accepted command closes the gap */
static float paw_meas, flow_meas, paw_stuck;
static uint64_t sample_ns;
static uint32_t rng = 0x12345678u;

static float noise(float amp)
{
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return amp * (((float)(rng & 0xffff) / 32768.0f) - 1.0f);
}

static float pmus_at(double t_s)
{
    if (pat.effort_cmh2o <= 0.0f || pat.effort_bpm <= 0.0f) {
        return 0.0f;
    }
    double period = 60.0 / pat.effort_bpm;
    double ph = fmod(t_s, period);
    const double dur = 0.8;                 /* inspiratory effort lasts 0.8 s */
    if (ph > dur) {
        return 0.0f;
    }
    return pat.effort_cmh2o * (float)sin(M_PI * ph / dur);
}

static void plant_step(uint64_t now)
{
    const float dt = 0.001f / SUBSTEPS;
    double t_s = now / 1e9;
    float raw = pat.r_cmh2o_lps;
    float rleak = 1e6f;
    if (pat.fault == FAULT_OCCLUSION) {
        raw *= 60.0f;
    }
    if (pat.fault == FAULT_DISCONNECT) {
        rleak = 0.4f;
        raw = 1e5f;                          /* patient side open: lung sees nothing */
    }
    if (owner == OWNER_NONE || (now - last_cmd_ns) > HW_WATCHDOG_NS) {
        cmd_pb = 0.0f;                       /* hardware watchdog: stop blower */
    }
    float c_l = pat.c_ml_cmh2o / 1000.0f;
    float paw = 0, qin = 0;
    for (int i = 0; i < SUBSTEPS; i++) {
        pb += (cmd_pb - pb) * (dt / TAU_S);
        if (pb < 0) pb = 0;
        float palv = vol_l / c_l - pmus_at(t_s + i * dt);
        paw = (pb / R_IN + palv / raw) / (1.0f / R_IN + 1.0f / raw + 1.0f / rleak);
        float qpat = (paw - palv) / raw;
        qin = (pb - paw) / R_IN;
        vol_l += qpat * dt;
        if (vol_l < -0.3f) vol_l = -0.3f;    /* cannot empty below residual volume */
    }
    float p = paw + noise(0.08f);
    if (pat.fault == FAULT_SENSOR_STUCK) {
        p = paw_stuck;
    } else {
        paw_stuck = p;
    }
    paw_meas = p;
    flow_meas = qin * 60.0f + noise(0.25f);
    sample_ns = now;
}

static void *plant_thread(void *arg)
{
    (void)arg;
    tidal_set_fifo(PRIO_PLANT);
    pthread_setname_np(0, "plant");
    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, PRIO_PLANT, PULSE_TICK, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { .it_value = { 0, 1000000 }, .it_interval = { 0, 1000000 } };
    timer_settime(tid, 0, &its, NULL);
    struct _pulse p;
    for (;;) {
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) < 0) continue;
        pthread_mutex_lock(&mtx);
        plant_step(tidal_now_ns());
        pthread_mutex_unlock(&mtx);
    }
    return NULL;
}

/* Who may drive the blower is decided here, from the driver's own state and
 * from sender pids the kernel attaches to each message - never from shared
 * memory, which a misbehaving controller could overwrite. */
static pid_t auth_guard = -1;    /* registered by the guard itself */
static pid_t auth_ventd = -1;    /* named by the guard when it hands control over */
static void *guard_ocb;          /* the guard's open file: when it closes, the guard is gone */

static int owner_pid(uint32_t o)
{
    if (o == OWNER_VENTD) return auth_ventd;
    if (o == OWNER_GUARD) return auth_guard;
    return -1;
}

/* every command must carry at least the payload its dcmd declares */
static int short_msg(const io_devctl_t *msg, size_t need)
{
    return msg->i.nbytes < need;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) {
        return status;
    }
    void *data = _DEVCTL_DATA(msg->i);
    int nbytes = 0;
    pid_t caller = ctp->info.pid;
    int writer = (ocb->ioflag & _IO_FLAG_WR) != 0;     /* opened O_WRONLY / O_RDWR */

    switch (msg->i.dcmd) {
    case DCMD_TIDAL_XFER: {
        if (short_msg(msg, sizeof(tidal_xfer_t))) return EINVAL;
        tidal_xfer_t *x = data;
        uint64_t now = tidal_now_ns();
        pthread_mutex_lock(&mtx);
        if (writer && x->cmd.owner == owner && owner != OWNER_NONE && caller == owner_pid(owner)) {
            if (handover_pending) {
                /* actuator gap of this handover: last command of the previous
                 * owner -> first command of the new one */
                if (last_accept_ns) {
                    atomic_store(&shm->last_gap_us, (uint32_t)((now - last_accept_ns) / 1000));
                    atomic_fetch_add(&shm->handovers, 1);
                }
                handover_pending = 0;
            }
            cmd_pb = x->cmd.blower_cmh2o;
            if (cmd_pb < 0) cmd_pb = 0;
            if (cmd_pb > 60) cmd_pb = 60;    /* hardware pressure relief */
            seq_applied = x->cmd.seq;
            last_cmd_ns = now;
            last_accept_ns = now;
        } else if (x->cmd.owner != OWNER_NONE) {
            rejected++;
        }
        x->out.t_ns = sample_ns;
        x->out.seq_applied = seq_applied;
        x->out.owner = owner;
        x->out.paw_cmh2o = paw_meas;
        x->out.flow_lpm = flow_meas;
        x->out.blower_actual = pb;
        x->out.rejected = rejected;
        pthread_mutex_unlock(&mtx);
        nbytes = sizeof(*x);
        break;
    }
    case DCMD_TIDAL_REGISTER_GUARD:
        /* Only a root process with the driver open for writing may register,
         * and only one: a new guard may register once the previous guard's
         * connection has closed (see io_close_ocb). The uid comes from the
         * kernel's view of the caller, not from anything the caller sends. */
        if (!writer) return EPERM;
        {
            struct _client_info *ci = NULL;
            int uid_ok = iofunc_client_info_ext(ctp, 0, &ci, 0) == EOK && ci && ci->cred.euid == 0;
            if (ci) iofunc_client_info_ext_free(&ci);
            if (!uid_ok) return EPERM;
        }
        if (auth_guard > 0 && auth_guard != caller) return EBUSY;
        pthread_mutex_lock(&mtx);
        auth_guard = caller;
        guard_ocb = ocb;
        pthread_mutex_unlock(&mtx);
        atomic_store(&shm->guard_pid, caller);
        printf("lungsim: guard registered, pid %d\n", caller);
        fflush(stdout);
        break;
    case DCMD_TIDAL_SET_OWNER: {
        if (short_msg(msg, sizeof(tidal_owner_t))) return EINVAL;
        tidal_owner_t *o = data;
        if (o->owner > OWNER_GUARD) return EINVAL;
        if (!writer) return EPERM;
        /* Only the registered safety guard may move actuator ownership. */
        if (auth_guard <= 0 || caller != auth_guard) return EPERM;
        if (o->owner == OWNER_VENTD && o->ventd_pid <= 0) return EINVAL;
        pthread_mutex_lock(&mtx);
        if (o->owner != owner) handover_pending = 1;
        owner = o->owner;
        if (o->owner == OWNER_VENTD) auth_ventd = o->ventd_pid;
        last_cmd_ns = tidal_now_ns();       /* new owner gets a fresh watchdog window */
        pthread_mutex_unlock(&mtx);
        atomic_store(&shm->owner, o->owner);
        break;
    }
    case DCMD_TIDAL_SET_PATIENT: {
        if (short_msg(msg, sizeof(tidal_patient_t))) return EINVAL;
        if (!writer) return EPERM;
        tidal_patient_t *np = data;
        pthread_mutex_lock(&mtx);
        pat = *np;
        if (pat.c_ml_cmh2o < 5) pat.c_ml_cmh2o = 5;
        if (pat.r_cmh2o_lps < 1) pat.r_cmh2o_lps = 1;
        pthread_mutex_unlock(&mtx);
        break;
    }
    case DCMD_TIDAL_GET_PATIENT:
        if (short_msg(msg, sizeof(tidal_patient_t))) return EINVAL;
        pthread_mutex_lock(&mtx);
        *(tidal_patient_t *)data = pat;
        pthread_mutex_unlock(&mtx);
        nbytes = sizeof(pat);
        break;
    default:
        return ENOSYS;
    }
    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.nbytes = nbytes;
    SETIOV(ctp->iov, &msg->o, sizeof(msg->o) + nbytes);
    return _RESMGR_NPARTS(1);
}

/* A process's files are closed by the kernel when it dies, so this runs when
 * the guard exits for any reason. Fail-operational: if the guard was driving,
 * give the blower back to the last controller it named, if that process still
 * exists; otherwise the 100 ms hardware watchdog stops the blower as before.
 * A restarted guard can then register again. */
static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    if (ocb == guard_ocb) {
        pthread_mutex_lock(&mtx);
        pid_t old = auth_guard;
        auth_guard = -1;
        guard_ocb = NULL;
        int to_ventd = owner == OWNER_GUARD && auth_ventd > 0 && kill(auth_ventd, 0) == 0;
        if (to_ventd) { owner = OWNER_VENTD; last_cmd_ns = tidal_now_ns(); handover_pending = 1; }
        uint32_t o = owner;
        pthread_mutex_unlock(&mtx);
        atomic_store(&shm->guard_pid, 0);
        atomic_store(&shm->owner, o);
        printf("lungsim: guard pid %d gone%s\n", old,
               to_ventd ? ", blower returned to ventd" : o == OWNER_VENTD ? ", ventd keeps the blower" : "");
        fflush(stdout);
    }
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    shm = tidal_shm_map(1);
    if (!shm) {
        perror("lungsim: shm");
        return 1;
    }
    atomic_store(&shm->lungsim_pid, getpid());

    dispatch_t *dpp = dispatch_create_channel(-1, DISPATCH_FLAG_NOLOCK);
    if (!dpp) {
        perror("lungsim: dispatch_create");
        return 1;
    }
    static resmgr_connect_funcs_t cfuncs;
    static resmgr_io_funcs_t iofuncs;
    static iofunc_attr_t attr;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
    iofuncs.devctl = io_devctl;
    iofuncs.close_ocb = io_close_ocb;
    iofunc_attr_init(&attr, S_IFCHR | 0660, NULL, NULL);

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    if (resmgr_attach(dpp, &rattr, TIDAL_HW_PATH, _FTYPE_ANY, 0, &cfuncs, &iofuncs, &attr) < 0) {
        perror("lungsim: resmgr_attach");
        return 1;
    }

    pthread_attr_t pa;
    pthread_attr_init(&pa);
    pthread_t th;
    pthread_create(&th, &pa, plant_thread, NULL);

    printf("lungsim: %s ready (R=%.0f C=%.0f)\n", TIDAL_HW_PATH, pat.r_cmh2o_lps, pat.c_ml_cmh2o);
    fflush(stdout);
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if (dispatch_block(ctp) == NULL) continue;
        dispatch_handler(ctp);
    }
}
