/*
 * tidal-stat - read the shared state from a shell on the target.
 *   tidal-stat           one-shot summary
 *   tidal-stat -w        refresh every second
 *   tidal-stat -H        latency histogram (8 us buckets)
 *   tidal-stat -r        reset timing statistics
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "tidal.h"

static const char *owner_name(uint32_t o)
{
    return o == OWNER_VENTD ? "ventd" : o == OWNER_GUARD ? "GUARD" : "none";
}

static void pct(const tidal_shm_t *s, double *p50, double *p99, double *p999, uint64_t *n)
{
    uint64_t h[LAT_BUCKETS], tot = 0;
    for (int i = 0; i < LAT_BUCKETS; i++) { h[i] = atomic_load(&s->lat_hist[i]); tot += h[i]; }
    *n = tot;
    *p50 = *p99 = *p999 = 0;
    uint64_t acc = 0;
    int got50 = 0, got99 = 0, got999 = 0;
    for (int i = 0; i < LAT_BUCKETS; i++) {
        acc += h[i];
        double up = (i + 1) * LAT_BUCKET_NS / 1000.0;
        if (!got50 && acc * 2 >= tot) { *p50 = up; got50 = 1; }
        if (!got99 && acc * 100 >= tot * 99) { *p99 = up; got99 = 1; }
        if (!got999 && acc * 1000 >= tot * 999) { *p999 = up; got999 = 1; }
    }
}

static void summary(const tidal_shm_t *s)
{
    double p50, p99, p999;
    uint64_t n;
    pct(s, &p50, &p99, &p999, &n);
    printf("owner=%-5s guard=%s takeovers=%u restarts=%u last_gap=%uus | "
           "VT=%.0fmL Ppeak=%.1f PEEP=%.1f RR=%.1f breaths=%u | alarms=0x%02x\n",
           owner_name(atomic_load(&s->owner)), atomic_load(&s->guard_armed) ? "armed" : "OFF",
           atomic_load(&s->takeovers), atomic_load(&s->restarts), atomic_load(&s->last_gap_us),
           s->vt_ml, s->ppeak, s->peep_meas, s->rr_meas, atomic_load(&s->breath_count),
           atomic_load(&s->alarms));
    printf("loop: cycles=%llu prio=%u jitter p50<=%.0fus p99<=%.0fus p99.9<=%.0fus max=%.1fus "
           "exec_max=%.1fus late>500us=%llu skipped_ticks=%llu period=%.3fus storm_threads=%u\n",
           (unsigned long long)atomic_load(&s->cycles), atomic_load(&s->ctl_prio), p50, p99, p999,
           atomic_load(&s->lat_max_ns) / 1000.0, atomic_load(&s->exec_max_ns) / 1000.0,
           (unsigned long long)atomic_load(&s->deadline_miss), (unsigned long long)atomic_load(&s->skipped),
           atomic_load(&s->period_ps) / 1e6, atomic_load(&s->storm_threads));
}

int main(int argc, char **argv)
{
    const tidal_shm_t *s = tidal_shm_map_ro();      /* read-only: works without root */
    if (!s || s->magic != TIDAL_MAGIC) {
        fprintf(stderr, "tidal-stat: no shared state (is lungsim running?)\n");
        return 1;
    }
    int opt, watch = 0, hist = 0;
    int drop_uid = -1;
    while ((opt = getopt(argc, argv, "wHrAU:")) != -1) {
        if (opt == 'U') drop_uid = atoi(optarg);   /* with -A: open as root, then become this uid */
        if (opt == 'A') {                     /* act like a compromised process */
            int fd = open(TIDAL_HW_PATH, O_RDWR | O_CLOEXEC);
            if (fd >= 0 && drop_uid > 0 && (setgid(drop_uid) < 0 || setuid(drop_uid) < 0)) { perror("setuid"); return 1; }
            char b[400];
            if (fd < 0) {                     /* without root we cannot even open the driver */
                printf("{\"ok\":true,\"blocked\":true,\"uid\":%d,\"open_driver\":\"%s\"}\n",
                       (int)geteuid(), errno == EACCES ? "EACCES" : strerror(errno));
                return 0;
            }
            int ok = tidal_rogue_probe(s, fd, 0, b, sizeof b);
            printf("%s\n", b);
            return ok ? 0 : 2;
        }
        if (opt == 'w') watch = 1;
        if (opt == 'H') hist = 1;
        if (opt == 'r') {
            tidal_shm_t *w = tidal_shm_map(0);
            if (!w) { perror("tidal-stat -r: shared state (needs root)"); return 1; }
            for (int i = 0; i < LAT_BUCKETS; i++) atomic_store(&w->lat_hist[i], 0);
            atomic_store(&w->lat_max_ns, 0);
            atomic_store(&w->exec_max_ns, 0);
            atomic_store(&w->deadline_miss, 0);
            atomic_store(&w->skipped, 0);
            printf("timing statistics reset\n");
            return 0;
        }
    }
    if (hist) {
        uint64_t tot = 0;
        for (int i = 0; i < LAT_BUCKETS; i++) tot += atomic_load(&s->lat_hist[i]);
        for (int i = 0; i < LAT_BUCKETS; i++) {
            uint64_t v = atomic_load(&s->lat_hist[i]);
            if (!v) continue;
            int bar = tot ? (int)(60.0 * v / tot) + 1 : 0;
            printf("%s%3d-%3d us %10llu ", i == LAT_BUCKETS - 1 ? ">" : " ", i * 8, i * 8 + 8,
                   (unsigned long long)v);
            for (int k = 0; k < bar && k < 60; k++) putchar('#');
            putchar('\n');
        }
    }
    do {
        summary(s);
        if (watch) sleep(1);
    } while (watch);
    return 0;
}
