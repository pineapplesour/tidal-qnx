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
#endif
