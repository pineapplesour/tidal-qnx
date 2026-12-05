/* Step 4-5: a supervisor that learns about worker death from the kernel,
 * detects a hung worker from missing heartbeats, and respawns it.
 * Build: qcc -Vgcc_ntox86_64 -o guard guard.c     Run: ./guard ./worker
 * SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>

#define TICK      (_PULSE_CODE_MINAVAIL + 0)
#define HEARTBEAT (_PULSE_CODE_MINAVAIL + 1)
#define HELLO     (_IO_MAX + 1)          /* message types above _IO_MAX are ours */
extern char **environ;

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static pid_t start(char *path)
{
    pid_t pid;
    char *argv[] = { path, NULL };
    int r = posix_spawn(&pid, path, NULL, NULL, argv, environ);
    if (r != 0) {                       /* never use pid after a failed spawn: kill(-1) hits everything */
        printf("guard: cannot start %s: %s\n", path, strerror(r));
        return -1;
    }
    printf("guard: started %s pid %d\n", path, pid);
    return pid;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: guard ./worker\n"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    /* name_attach() creates a channel that receives _PULSE_CODE_DISCONNECT
     * whenever a client connection goes away - including when the client dies. */
    name_attach_t *att = name_attach(NULL, "codelab/guard", 0);
    int self = ConnectAttach(0, 0, att->chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, self, 45, TICK, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { { 0, 10000000 }, { 0, 10000000 } };     /* check every 10 ms */
    timer_settime(tid, 0, &its, NULL);

    pid_t worker = start(argv[1]);
    int worker_scoid = -1;
    long long last_hb = now_ms();
    union { struct _pulse p; struct { uint16_t type, subtype; } hdr; } msg;
    struct _msg_info info;
    for (;;) {
        int rcvid = MsgReceive(att->chid, &msg, sizeof msg, &info);
        if (rcvid > 0) {                                  /* a message, not a pulse */
            if (msg.hdr.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
            if (msg.hdr.type != HELLO || info.pid != worker) {  /* the kernel tells us who sent it */
                MsgError(rcvid, EPERM);
                continue;
            }
            worker_scoid = info.scoid;                    /* remember the worker's connection */
            int ok = 1;
            MsgReply(rcvid, EOK, &ok, sizeof ok);
            continue;
        }
        if (rcvid < 0) continue;
        switch (msg.p.code) {
        case HEARTBEAT:
            /* count heartbeats only on the worker's own connection: anyone can
             * open our name and send pulses, but not on the worker's scoid */
            if (msg.p.scoid == worker_scoid) last_hb = now_ms();
            break;
        case _PULSE_CODE_DISCONNECT:
            if (msg.p.scoid == worker_scoid) {
                printf("guard: kernel says worker %d is gone -> respawn\n", worker);
                worker = start(argv[1]);
                worker_scoid = -1;
                last_hb = now_ms();
            }
            ConnectDetach(msg.p.scoid);
            break;
        case TICK:
            if (now_ms() - last_hb > 500) {
                if (worker > 0) {
                    printf("guard: no heartbeat for 500 ms -> kill %d\n", worker);
                    kill(worker, SIGKILL);                /* the disconnect pulse will follow ... */
                }
                if (worker_scoid < 0) worker = start(argv[1]);  /* ... unless it died before hello */
                last_hb = now_ms();
            }
            break;
        }
    }
}
