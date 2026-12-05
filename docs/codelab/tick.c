/* Step 2: a 1 kHz loop driven by a timer pulse, with period-jitter measurement.
 * Build: qcc -Vgcc_ntox86_64 -o tick tick.c        Run: on -p 50f ./tick
 * SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <sys/neutrino.h>

static long long now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

int main(void)
{
    /* A private channel only we receive on. FIXED_PRIORITY: receiving a pulse
     * must not change the priority we chose for this thread. */
    int chid = ChannelCreate(_NTO_CHF_PRIVATE | _NTO_CHF_FIXED_PRIORITY);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, 50, _PULSE_CODE_MINAVAIL, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { .it_value = { 0, 1000000 }, .it_interval = { 0, 1000000 } };
    timer_settime(tid, 0, &its, NULL);

    enum { N = 5000 };
    long long *t = malloc(N * sizeof *t);
    struct _pulse p;
    for (int i = 0; i < N; i++) {
        MsgReceivePulse(chid, &p, sizeof p, NULL);     /* sleeps until the next tick */
        t[i] = now_ns();
        /* ... your control law goes here ... */
    }
    double period = (double)(t[N - 1] - t[0]) / (N - 1);
    long long worst = 0;
    int over50 = 0;
    for (int i = 1; i < N; i++) {
        long long d = llabs((t[i] - t[i - 1]) - (long long)period);
        if (d > worst) worst = d;
        if (d > 50000) over50++;
    }
    printf("cycles %d  mean period %.3f us  worst |jitter| %.1f us  >50us: %d\n",
           N, period / 1000, worst / 1000.0, over50);
    return 0;
}
