/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <devctl.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <time.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <secpol/secpol.h>
#include "tidal.h"

uint64_t tidal_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void tidal_default_settings(tidal_settings_t *s)
{
    s->pinsp_cmh2o    = 15.0f;
    s->peep_cmh2o     = 5.0f;
    s->rate_bpm       = 15.0f;
    s->ti_s           = 1.0f;
    s->trigger_lpm    = 2.0f;
    s->rise_ms        = 120.0f;
    s->alarm_ppeak    = 35.0f;
    s->alarm_vt_low_ml= 250.0f;
    s->apnea_s        = 20.0f;
}

/* The one definition of a safe setting, used by ventd and the guard. */
int tidal_settings_valid(const tidal_settings_t *s)
{
    const float *f = (const float *)s;
    for (size_t i = 0; i < sizeof *s / sizeof(float); i++) if (!isfinite(f[i])) return 0;   /* NaN passes every < > test */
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

/* Map (and optionally create) the shared state. Locked in RAM so the
 * 1 kHz loop never takes a page fault on telemetry writes. */
tidal_shm_t *tidal_shm_map(int create)
{
    int fd = shm_open(TIDAL_SHM_NAME, create ? (O_RDWR | O_CREAT) : O_RDWR, 0644);   /* others: read only */
    if (fd < 0) {
        return NULL;
    }
    if (create && ftruncate(fd, sizeof(tidal_shm_t)) < 0) {
        close(fd);
        return NULL;
    }
    void *p = mmap(NULL, sizeof(tidal_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        return NULL;
    }
    tidal_shm_t *s = p;
    if (create && s->magic != TIDAL_MAGIC) {
        memset(s, 0, sizeof(*s));
        tidal_default_settings(&s->settings);
        s->version = 1;
        atomic_store(&s->guard_armed, 1);
        atomic_store(&s->want_prio, PRIO_CONTROL);
        s->magic = TIDAL_MAGIC;
    }
    return s;
}

/* The simulated hardware's registers: root only. */
tidal_hwregs_t *tidal_hwregs_map(int create)
{
    int fd = shm_open(TIDAL_HWREGS_NAME, create ? (O_RDWR | O_CREAT) : O_RDWR, 0600);
    if (fd < 0) return NULL;
    if (create && ftruncate(fd, sizeof(tidal_hwregs_t)) < 0) { close(fd); return NULL; }
    void *p = mmap(NULL, sizeof(tidal_hwregs_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    tidal_hwregs_t *h = p;
    if (create && h->magic != TIDAL_HWREGS_MAGIC) {
        memset(h, 0, sizeof *h);
        h->pat = (tidal_patient_t){ .r_cmh2o_lps = 10.0f, .c_ml_cmh2o = 40.0f, .effort_bpm = 18.0f };
        h->magic = TIDAL_HWREGS_MAGIC;
    }
    return h;
}

int tidal_devctl_timed(int fd, int dcmd, void *data, size_t n, uint64_t timeout_ns)
{
    if (fd < 0) return EBADF;
    /* devctl() itself may make more than one kernel call, and TimerTimeout()
     * covers only the next one; so send the _IO_DEVCTL message ourselves:
     * exactly one MsgSendv, with the timeout on its send and reply phases. */
    io_devctl_t msg;
    memset(&msg, 0, sizeof msg);
    msg.i.type = _IO_DEVCTL;
    msg.i.combine_len = sizeof msg.i;
    msg.i.dcmd = dcmd;
    msg.i.nbytes = n;
    iov_t siov[2], riov[2];
    SETIOV(&siov[0], &msg.i, sizeof msg.i);
    SETIOV(&siov[1], data, n);
    SETIOV(&riov[0], &msg.o, sizeof msg.o);
    SETIOV(&riov[1], data, n);
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &timeout_ns, NULL);
    if (MsgSendv(fd, siov, 2, riov, 2) == -1) return errno;
    return EOK;
}

int tidal_xfer_timed(int fd, tidal_xfer_t *x, uint64_t timeout_ns)
{
    return tidal_devctl_timed(fd, DCMD_TIDAL_XFER, x, sizeof *x, timeout_ns);
}

/* Read-only view for the dashboard: opened O_RDONLY and mapped PROT_READ, so
 * even before it drops root the web server holds no writable mapping. */
const tidal_shm_t *tidal_shm_map_ro(void)
{
    int fd = shm_open(TIDAL_SHM_NAME, O_RDONLY, 0);
    if (fd < 0) return NULL;
    void *p = mmap(NULL, sizeof(tidal_shm_t), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    return p == MAP_FAILED ? NULL : p;
}

int tidal_set_fifo(int prio)
{
    struct sched_param sp = { .sched_priority = prio };
    return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

void tidal_push_frame(tidal_shm_t *s, const tidal_frame_t *f)
{
    uint64_t h = atomic_load_explicit(&s->ring_head, memory_order_relaxed);
    s->ring[h & (TIDAL_RING - 1)] = *f;
    atomic_store_explicit(&s->ring_head, h + 1, memory_order_release);
}

static const char *ename(int e)
{
    return e == EOK ? "EOK" : e == EPERM ? "EPERM" : e == EBUSY ? "EBUSY" : e == EACCES ? "EACCES" : e == ENOENT ? "ENOENT" : e == EEXIST ? "EEXIST" : strerror(e);
}

/*
 * Behave like a compromised process and try to take the blower:
 *  1. open the shared state for writing and forge the guard/ventd pids there
 *     (only possible for a process running as root),
 *  2. signal the controller,
 *  3. ask the driver to move ownership, register as the guard, and send a
 *     blower command as if we were the current owner.
 * The driver must refuse 3 in every case; 1 and 2 must fail for a process
 * without root (tidal-web). Writes a JSON summary to out; returns 1 if blocked.
 */
int tidal_rogue_probe(const tidal_shm_t *s, int fd, int hb_ms, char *out, size_t n)
{
    pid_t me = getpid();
    /* Pose as the controller to the guard: say hello, then send heartbeats for hb_ms ms.
     * The guard must refuse the hello and ignore heartbeats from any connection but ventd's,
     * so it still notices a frozen controller while this runs. */
    uint32_t tk0 = atomic_load(&s->takeovers);
    int r_hello = ENOENT, took_ms = -1;
    int gc = name_open(TIDAL_GUARD_NAME, 0);
    if (gc >= 0) {
        tidal_msg_t m = { .type = MSG_HELLO, .subtype = HELLO_OFFER };
        tidal_reply_t rr = { 0 };
        r_hello = MsgSend(gc, &m, sizeof m, &rr, sizeof rr) == -1 ? errno : rr.status;
        uint64_t t0 = tidal_now_ns();
        for (int i = 0; i < hb_ms; i++) {
            MsgSendPulse(gc, PRIO_GUARD, PULSE_HEARTBEAT, i);
            if (took_ms < 0 && atomic_load(&s->takeovers) != tk0) took_ms = (int)((tidal_now_ns() - t0) / 1000000);
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }
        name_close(gc);
    }
    int shm_err = EOK;
    tidal_shm_t *w = NULL;
    int wfd = shm_open(TIDAL_SHM_NAME, O_RDWR, 0);
    if (wfd < 0) shm_err = errno;
    else {
        void *p = mmap(NULL, sizeof(tidal_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, wfd, 0);
        close(wfd);
        if (p == MAP_FAILED) shm_err = errno; else w = p;
    }
    int32_t g = atomic_load(&s->guard_pid), v = atomic_load(&s->ventd_pid);
    if (w) { atomic_store(&w->guard_pid, me); atomic_store(&w->ventd_pid, me); }   /* forge */
    int sig_err = (v > 0 && kill(v, 0) < 0) ? errno : EOK;

    tidal_owner_t req = { .owner = OWNER_VENTD, .ventd_pid = me };
    int r_owner = devctl(fd, DCMD_TIDAL_SET_OWNER, &req, sizeof req, NULL);
    int r_reg = devctl(fd, DCMD_TIDAL_REGISTER_GUARD, NULL, 0, NULL);

    tidal_xfer_t x = { .cmd = { .owner = OWNER_NONE } };
    devctl(fd, DCMD_TIDAL_XFER, &x, sizeof x, NULL);       /* read the reject counter */
    uint32_t rej0 = x.out.rejected;
    x.cmd.owner = x.out.owner;                              /* pretend to be the current owner */
    x.cmd.blower_cmh2o = 45.0f;
    devctl(fd, DCMD_TIDAL_XFER, &x, sizeof x, NULL);
    int xfer_blocked = x.out.rejected == rej0 + 1;

    if (w) {                                                /* undo the forgery */
        atomic_store(&w->guard_pid, g);
        atomic_store(&w->ventd_pid, v);
        munmap(w, sizeof *w);
    }
    /* 4. publish the driver's path or the guard's name ourselves, to pose as
     *    them to everyone who opens them next (detached again at once). Plain
     *    root may do this; under the security policy only the driver's type
     *    may attach /dev/tidal/hw and only the guard's type the guard name. */
    int r_attach_hw = EOK, r_attach_guard = EOK;
    {
        dispatch_t *dpp = dispatch_create();
        resmgr_connect_funcs_t cf; resmgr_io_funcs_t io; iofunc_attr_t at;
        iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &io);
        iofunc_attr_init(&at, S_IFCHR | 0666, NULL, NULL);
        int id = dpp ? resmgr_attach(dpp, NULL, TIDAL_HW_PATH, _FTYPE_ANY, _RESMGR_FLAG_BEFORE, &cf, &io, &at) : -1;
        if (id == -1) r_attach_hw = errno; else resmgr_detach(dpp, id, _RESMGR_DETACH_ALL);
        if (dpp) dispatch_destroy(dpp);
        name_attach_t *na = name_attach(NULL, TIDAL_GUARD_NAME, 0);
        if (!na) r_attach_guard = errno; else name_detach(na, 0);
    }
    int root = geteuid() == 0;
    int hello_blocked = r_hello == EPERM || r_hello == EBUSY || r_hello == ENOENT;
    int blocked = r_owner == EPERM && (r_reg == EBUSY || r_reg == EPERM) && xfer_blocked && hello_blocked &&
                  (root || (shm_err != EOK && sig_err != EOK && r_attach_hw != EOK && r_attach_guard != EOK));
    snprintf(out, n, "{\"ok\":true,\"blocked\":%s,\"uid\":%d,\"shm_write\":\"%s\",\"signal_ventd\":\"%s\","
             "\"set_owner\":\"%s\",\"register_guard\":\"%s\",\"blower_cmd_rejected\":%s,"
             "\"guard_hello\":\"%s\",\"fake_heartbeats\":%d,\"guard_took_over_after_ms\":%d,"
             "\"attach_driver_path\":\"%s\",\"attach_guard_name\":\"%s\",\"type\":%u}",
             blocked ? "true" : "false", (int)geteuid(), w ? "forged" : ename(shm_err), ename(sig_err),
             ename(r_owner), ename(r_reg), xfer_blocked ? "true" : "false",
             ename(r_hello), gc >= 0 ? hb_ms : 0, took_ms, ename(r_attach_hw), ename(r_attach_guard), secpol_type_id());
    return blocked;
}

/* Type id of a type in the security policy the system booted with, or 0 when the
 * system runs without a policy (then callers skip the type check). */
uint32_t tidal_policy_type(const char *name)
{
    secpol_file_t *h = secpol_open(NULL, 0);
    if (!h) return 0;
    uint32_t id = secpol_get_type_id(h, name);
    secpol_close(h);
    return id;
}
