/*
 * Breath timing shared by ventd (primary controller) and tidal-guard (backup).
 * Both compute the pressure target from the same shared breath state, so a
 * takeover in either direction continues the breath that is in progress.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef TIDAL_BREATH_H
#define TIDAL_BREATH_H
#include "tidal.h"

#define R_CIRCUIT 2.0f        /* blower-to-wye resistance used for feed-forward */

/* Pressure target for time t inside the current breath. */
static inline float breath_target(const tidal_settings_t *s, uint64_t t_ns, uint64_t start_ns)
{
    float dt = (float)((int64_t)(t_ns - start_ns)) / 1e9f;
    if (dt < 0) dt = 0;
    if (dt < s->ti_s) {
        float rise = s->rise_ms / 1000.0f;
        float k = rise > 0.0f ? dt / rise : 1.0f;
        if (k > 1.0f) k = 1.0f;
        return s->peep_cmh2o + s->pinsp_cmh2o * k;
    }
    return s->peep_cmh2o;
}

/* Returns 1 if a new mandatory breath is due at t. */
static inline int breath_due(const tidal_settings_t *s, uint64_t t_ns, uint64_t start_ns)
{
    float period = 60.0f / (s->rate_bpm > 1.0f ? s->rate_bpm : 1.0f);
    return (float)((int64_t)(t_ns - start_ns)) / 1e9f >= period;
}

static inline int breath_in_insp(const tidal_settings_t *s, uint64_t t_ns, uint64_t start_ns)
{
    return (float)((int64_t)(t_ns - start_ns)) / 1e9f < s->ti_s;
}

/* Pressure-control law used by both ventd and the guard, so a backup breath
 * is the same breath: PI on airway pressure plus a bounded feed-forward of the
 * circuit drop (bounded so a leak cannot wind the blower up to full pressure). */
#define PC_KP 0.6f
#define PC_KI 25.0f           /* 1/s */
#define PC_IMAX 10.0f
#define PC_FFMAX 6.0f
static inline float pc_law(float target, float paw, float flow_lpm, float *integ, float dt, float floor_cmh2o)
{
    float err = target - paw;
    float i_prev = *integ;
    *integ += PC_KI * err * dt;
    if (*integ > PC_IMAX) *integ = PC_IMAX;
    if (*integ < -PC_IMAX) *integ = -PC_IMAX;
    float ff = R_CIRCUIT * flow_lpm / 60.0f;
    if (ff > PC_FFMAX) ff = PC_FFMAX;
    if (ff < -PC_FFMAX) ff = -PC_FFMAX;
    float u = target + ff + PC_KP * err + *integ;
    /* The blower is never commanded below PEEP: airway pressure must not be
     * pulled under PEEP at the start of exhalation. While clamped, stop
     * integrating downwards (anti-windup). */
    if (u < floor_cmh2o) {
        u = floor_cmh2o;
        if (err < 0) *integ = i_prev;
    }
    if (u < 0) u = 0;
    if (u > 60) u = 60;
    return u;
}
#endif
