/*
 * lungsim - the blower/sensor driver, published as a QNX resource manager at
 * /dev/tidal/hw. The hardware itself (blower motor, sensors, patient lung) is
 * simulated by a separate process, tidal-plant; this driver talks to it
 * through a register block, as a real driver would talk to a board.
 *
 * The control software talks to the driver exactly as it would talk to a
 * real one: open() + devctl(). One devctl round trip per control cycle
 * carries the actuator command in and the latest sensor sample out.
 *
 * Actuator ownership is arbitrated here: only the safety guard may change
 * the owner, and commands from anyone else are counted and dropped.
 *
 * The driver can die like any process. The hardware keeps running (and stops
 * the blower by itself after 100 ms without a command); the guard notices the
 * failed or timed-out devctl, starts a new driver and re-registers with it.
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
#include <secpol/secpol.h>
#include "tidal.h"

static tidal_shm_t *shm;
static uint32_t guard_type;      /* tidal_guard_t under a security policy, else 0 */
static tidal_hwregs_t *hw;
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;

static uint32_t owner = OWNER_NONE;
static uint32_t seq_applied;
static uint32_t rejected;
static uint64_t last_accept_ns;   /* time of the last accepted blower command, from anyone */
static int handover_pending;      /* owner changed; the next accepted command closes the gap */

static void write_cmd(float v, uint64_t now)
{
    uint32_t bits; memcpy(&bits, &v, sizeof bits);
    atomic_store(&hw->cmd_bits, bits);
    atomic_store(&hw->cmd_ns, now);
}

static void read_sensors(tidal_sample_t *o)
{
    for (;;) {
        uint32_t a = atomic_load(&hw->s_seq);
        if (a & 1) continue;
        o->paw_cmh2o = hw->paw; o->flow_lpm = hw->flow; o->blower_actual = hw->pb; o->t_ns = hw->t_ns;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load(&hw->s_seq) == a) return;
    }
}

static void write_patient(const tidal_patient_t *p)
{
    atomic_fetch_add(&hw->pat_seq, 1);
    atomic_thread_fence(memory_order_release);
    hw->pat = *p;
    atomic_thread_fence(memory_order_release);
    atomic_fetch_add(&hw->pat_seq, 1);
}

static void read_patient(tidal_patient_t *p)
{
    for (;;) {
        uint32_t a = atomic_load(&hw->pat_seq);
        if (a & 1) continue;
        *p = hw->pat;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load(&hw->pat_seq) == a) return;
    }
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
    atomic_store(&shm->drv_busy_ns, tidal_now_ns());   /* liveness, for the guard's hang check */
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
            float c = x->cmd.blower_cmh2o;
            if (!isfinite(c) || c < 0) c = 0;
            if (c > 60) c = 60;              /* hardware pressure relief */
            write_cmd(c, now);
            seq_applied = x->cmd.seq;
            last_accept_ns = now;
        } else if (x->cmd.owner != OWNER_NONE) {
            rejected++;
        }
        read_sensors(&x->out);
        x->out.seq_applied = seq_applied;
        x->out.owner = owner;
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
            /* Under the security policy root is not enough: the caller must also run
             * in the guard's type, which only the start script can give it. A root
             * controller (tidal_ventd_t) cannot register while the guard restarts. */
            if (guard_type && ctp->info.type_id != guard_type) return EPERM;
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
        if (o->owner == OWNER_NONE) write_cmd(0.0f, tidal_now_ns());   /* nobody: blower off */
        pthread_mutex_unlock(&mtx);
        atomic_store(&shm->owner, o->owner);
        break;
    }
    case DCMD_TIDAL_SET_PATIENT: {
        if (short_msg(msg, sizeof(tidal_patient_t))) return EINVAL;
        if (!writer) return EPERM;
        tidal_patient_t np = *(tidal_patient_t *)data;
        if (!isfinite(np.c_ml_cmh2o) || np.c_ml_cmh2o < 5) np.c_ml_cmh2o = 5;
        if (!isfinite(np.r_cmh2o_lps) || np.r_cmh2o_lps < 1) np.r_cmh2o_lps = 1;
        pthread_mutex_lock(&mtx);
        write_patient(&np);
        pthread_mutex_unlock(&mtx);
        break;
    }
    case DCMD_TIDAL_GET_PATIENT:
        if (short_msg(msg, sizeof(tidal_patient_t))) return EINVAL;
        read_patient((tidal_patient_t *)data);
        nbytes = sizeof(tidal_patient_t);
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
        if (to_ventd) { owner = OWNER_VENTD; handover_pending = 1; }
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
    guard_type = tidal_policy_type("tidal_guard_t");
    (void)argc; (void)argv;
    shm = tidal_shm_map(1);
    if (!shm) {
        perror("lungsim: shm");
        return 1;
    }
    for (int i = 0; i < 100 && !hw; i++) { hw = tidal_hwregs_map(0); if (!hw) usleep(50000); }
    if (!hw) { fprintf(stderr, "lungsim: no hardware (is tidal-plant running?)\n"); return 1; }
    /* A restarted driver: the gap the blower saw while no driver existed is
     * measured from the last command the previous instance wrote. */
    last_accept_ns = atomic_load(&hw->cmd_ns);
    handover_pending = last_accept_ns != 0;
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
    /* root may open it for writing; the web server's group (uid/gid 1001,
     * no root) may open it read-only, also after it has dropped root and the
     * guard has restarted the driver */
    iofunc_attr_init(&attr, S_IFCHR | 0640, NULL, NULL);
    attr.uid = 0;
    attr.gid = TIDAL_WEB_UID;

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    /* secpol_resmgr_attach: under a security policy the channel behind
     * /dev/tidal/hw gets the type the policy names (allow_attach), and only the
     * types allowed to connect to it can open the driver at all. */
    if (secpol_resmgr_attach(NULL, dpp, &rattr, TIDAL_HW_PATH, _FTYPE_ANY, 0, &cfuncs, &iofuncs, &attr, NULL) < 0) {
        perror("lungsim: resmgr_attach");
        return 1;
    }

    atomic_store(&shm->owner, OWNER_NONE);
    atomic_fetch_add(&shm->driver_gen, 1);      /* clients waiting for a new driver may open it now */
    printf("lungsim: %s ready (pid %d, driver generation %u)\n", TIDAL_HW_PATH, getpid(), atomic_load(&shm->driver_gen));
    fflush(stdout);
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if (dispatch_block(ctp) == NULL) continue;
        dispatch_handler(ctp);
    }
}
