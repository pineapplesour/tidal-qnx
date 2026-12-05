/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <devctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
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

/* Map (and optionally create) the shared state. Locked in RAM so the
 * 1 kHz loop never takes a page fault on telemetry writes. */
tidal_shm_t *tidal_shm_map(int create)
{
    int fd = shm_open(TIDAL_SHM_NAME, create ? (O_RDWR | O_CREAT) : O_RDWR, 0660);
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

/*
 * Behave like a compromised process that can write the shared memory: forge
 * the guard/ventd pids there, then try to seize the blower through the driver.
 * The driver must refuse every attempt. Restores the forged fields afterwards.
 * Returns 1 if every attempt was blocked; writes a JSON summary to out.
 */
int tidal_rogue_probe(tidal_shm_t *s, int fd, char *out, size_t n)
{
    pid_t me = getpid();
    int32_t g = atomic_load(&s->guard_pid), v = atomic_load(&s->ventd_pid);
    atomic_store(&s->guard_pid, me);                        /* forge shared memory */
    atomic_store(&s->ventd_pid, me);

    tidal_owner_t req = { .owner = OWNER_VENTD, .ventd_pid = me };
    int r_owner = devctl(fd, DCMD_TIDAL_SET_OWNER, &req, sizeof req, NULL);
    int r_reg = devctl(fd, DCMD_TIDAL_REGISTER_GUARD, NULL, 0, NULL);

    tidal_xfer_t x = { .cmd = { .owner = OWNER_NONE } };
    devctl(fd, DCMD_TIDAL_XFER, &x, sizeof x, NULL);       /* read the reject counter */
    uint32_t rej0 = x.out.rejected;
    x.cmd.owner = atomic_load(&s->owner);                   /* pretend to be the current owner */
    x.cmd.blower_cmh2o = 45.0f;
    devctl(fd, DCMD_TIDAL_XFER, &x, sizeof x, NULL);
    int xfer_blocked = x.out.rejected == rej0 + 1;

    atomic_store(&s->guard_pid, g);                         /* undo the forgery */
    atomic_store(&s->ventd_pid, v);
    int blocked = r_owner == EPERM && r_reg == EBUSY && xfer_blocked;
    snprintf(out, n, "{\"ok\":true,\"blocked\":%s,\"set_owner\":\"%s\",\"register_guard\":\"%s\","
             "\"blower_cmd_rejected\":%s}", blocked ? "true" : "false",
             r_owner == EPERM ? "EPERM" : r_owner == EOK ? "EOK" : strerror(r_owner),
             r_reg == EBUSY ? "EBUSY" : r_reg == EOK ? "EOK" : strerror(r_reg), xfer_blocked ? "true" : "false");
    return blocked;
}
