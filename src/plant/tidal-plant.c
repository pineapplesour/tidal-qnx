/*
 * tidal-plant - the simulated hardware: blower motor, airway sensors and the
 * patient's lung. It plays the part of a real ventilator board, so it is a
 * separate process from the driver (lungsim): if the driver crashes, the
 * blower and the patient carry on, and the board's own watchdog stops the
 * blower if no command arrives for 100 ms.
 *
 * Interface: a register block in shared memory (/tidal_hwregs, root only),
 * standing in for memory-mapped I/O. Only the driver writes the command
 * register; the plant writes the sensor registers every millisecond.
 *
 * Physics (single-compartment lung, turbine blower with active exhalation):
 *   blower:  Pb' = (cmd - Pb) / tau
 *   circuit: Paw = (Pb/Rin + Palv/Raw) / (1/Rin + 1/Raw + 1/Rleak)
 *   lung:    Palv = V/C - Pmus(t),  V' = (Paw - Palv)/Raw
 *   sensors: Paw and blower-outlet flow (Pb - Paw)/Rin, with noise
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include "tidal.h"

#define SUBSTEPS 4
#define R_IN     2.0f      /* blower-to-wye resistance cmH2O/(L/s) */
#define TAU_S    0.015f    /* blower motor time constant */
#define HW_WATCHDOG_NS (100ull * 1000000ull)

static tidal_shm_t *shm;          /* instrumentation only (gap and watchdog counters) */
static tidal_hwregs_t *hw;
static tidal_patient_t pat;
static float vol_l, pb, paw_stuck;
static uint32_t rng = 0x12345678u;

static float noise(float amp)
{
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return amp * (((float)(rng & 0xffff) / 32768.0f) - 1.0f);
}

static float pmus_at(double t_s)
{
    if (pat.effort_cmh2o <= 0.0f || pat.effort_bpm <= 0.0f) return 0.0f;
    double period = 60.0 / pat.effort_bpm;
    double ph = fmod(t_s, period);
    const double dur = 0.8;                 /* inspiratory effort lasts 0.8 s */
    if (ph > dur) return 0.0f;
    return pat.effort_cmh2o * (float)sin(M_PI * ph / dur);
}

static void read_patient(void)
{
    for (;;) {
        uint32_t a = atomic_load(&hw->pat_seq);
        if (a & 1) continue;
        tidal_patient_t p = hw->pat;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load(&hw->pat_seq) == a) { pat = p; return; }
    }
}

int main(void)
{
    shm = tidal_shm_map(1);
    hw = tidal_hwregs_map(1);
    if (!shm || !hw) { perror("tidal-plant: shm"); return 1; }
    mlockall(MCL_CURRENT | MCL_FUTURE);
    atomic_store(&shm->plant_pid, getpid());
    tidal_set_fifo(PRIO_PLANT);
    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, PRIO_PLANT, PULSE_TICK, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { .it_value = { 0, 1000000 }, .it_interval = { 0, 1000000 } };
    timer_settime(tid, 0, &its, NULL);
    printf("tidal-plant: blower, sensors and lung running (pid %d)\n", getpid());
    fflush(stdout);

    uint64_t prev_cmd_ns = 0, prev_tick = 0, paused_ns = 0;   /* paused_ns: VM pauses since the last command */
    int tripped = 0;
    struct _pulse p;
    for (;;) {
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) < 0) continue;
        uint64_t now = tidal_now_ns();
        read_patient();
        /* The board shares the VM with the software it watches. When the hypervisor
         * does not run the VM, the simulated lung does not advance either (it steps a
         * fixed 1 ms per tick), so that time is not time without a command. */
        if (prev_tick && now - prev_tick > 5000000ull) {
            uint64_t lost = now - prev_tick - 1000000ull;
            paused_ns += lost;
            atomic_fetch_add(&shm->vm_pauses, 1);
            if (lost / 1000 > atomic_load(&shm->vm_pause_max_us)) atomic_store(&shm->vm_pause_max_us, (uint32_t)(lost / 1000));
        }
        prev_tick = now;

        /* command register and the board's own watchdog */
        uint64_t cns = atomic_load(&hw->cmd_ns);
        uint32_t bits = atomic_load(&hw->cmd_bits);
        float cmd; memcpy(&cmd, &bits, sizeof cmd);
        if (cns != prev_cmd_ns) {
            if (prev_cmd_ns && cns > prev_cmd_ns) {
                uint64_t g = cns - prev_cmd_ns;
                g = g > paused_ns ? g - paused_ns : 0;
                uint32_t gap = (uint32_t)(g / 1000);
                if (gap > (uint32_t)atomic_load(&shm->hw_gap_max_us)) atomic_store(&shm->hw_gap_max_us, gap);
                if (gap > 3000) atomic_store(&shm->hw_last_gap_us, gap);
            }
            prev_cmd_ns = cns;
            paused_ns = 0;
            tripped = 0;
        }
        if (!isfinite(cmd) || cmd < 0) cmd = 0;
        if (cmd > 60) cmd = 60;                       /* pressure relief valve */
        if (!cns || (now > cns && now - cns > HW_WATCHDOG_NS + paused_ns)) {
            if (cns && !tripped) { tripped = 1; atomic_fetch_add(&shm->hw_wd_trips, 1); }
            cmd = 0;                                  /* watchdog: stop the blower */
        }

        const float dt = 0.001f / SUBSTEPS;
        double t_s = now / 1e9;
        float raw = pat.r_cmh2o_lps, rleak = 1e6f;
        if (pat.fault == FAULT_OCCLUSION) raw *= 60.0f;
        if (pat.fault == FAULT_DISCONNECT) { rleak = 0.4f; raw = 1e5f; }   /* patient side open */
        float c_l = pat.c_ml_cmh2o / 1000.0f;
        float paw = 0, qin = 0;
        for (int i = 0; i < SUBSTEPS; i++) {
            pb += (cmd - pb) * (dt / TAU_S);
            if (pb < 0) pb = 0;
            float palv = vol_l / c_l - pmus_at(t_s + i * dt);
            paw = (pb / R_IN + palv / raw) / (1.0f / R_IN + 1.0f / raw + 1.0f / rleak);
            float qpat = (paw - palv) / raw;
            qin = (pb - paw) / R_IN;
            vol_l += qpat * dt;
            if (vol_l < -0.3f) vol_l = -0.3f;        /* cannot empty below residual volume */
        }
        float pm = paw + noise(0.08f);
        if (pat.fault == FAULT_SENSOR_STUCK) pm = paw_stuck; else paw_stuck = pm;

        atomic_fetch_add(&hw->s_seq, 1);              /* odd: writing */
        atomic_thread_fence(memory_order_release);
        hw->paw = pm;
        hw->flow = qin * 60.0f + noise(0.25f);
        hw->pb = pb;
        hw->t_ns = now;
        atomic_thread_fence(memory_order_release);
        atomic_fetch_add(&hw->s_seq, 1);
    }
}
