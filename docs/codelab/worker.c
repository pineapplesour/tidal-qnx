/* Step 4: a worker that says hello to the supervisor and sends a heartbeat
 * pulse every millisecond. Build: qcc -Vgcc_ntox86_64 -o worker worker.c
 * SPDX-License-Identifier: Apache-2.0 */
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>

#define HEARTBEAT (_PULSE_CODE_MINAVAIL + 1)

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    int coid = name_open("codelab/guard", 0);          /* found via the path namespace */
    if (coid < 0) { perror("name_open"); return 1; }
    struct { uint16_t type, subtype; } hello = { _IO_MAX + 1, 0 };   /* HELLO, see guard.c */
    int ok;
    MsgSend(coid, &hello, sizeof hello, &ok, sizeof ok);  /* guard now knows our connection */
    printf("worker %d: connected\n", getpid());
    for (unsigned n = 0;; n++) {
        MsgSendPulse(coid, 40, HEARTBEAT, (int)n);
        usleep(1000);
    }
}
