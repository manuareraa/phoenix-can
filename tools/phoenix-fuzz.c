// SPDX-License-Identifier: Apache-2.0
/*
 * phoenix-fuzz: throw malformed and random devctls at phoenix-fe and check that neither the front
 * end nor the back end dies or changes generation. Known CAN devctls get random sizes and
 * contents; random dcmd values cover the rest. Blocking reads are cut short by a timer, which
 * exercises the unblock path. Open/close churn is mixed in.
 *   sudo phoenix-fuzz [-u unit] [-n iterations] [-s seed]
 * Prints: FUZZ iterations=.. seed=.. fe_alive=0|1 fe_gen_change=.. be_gen_change=.. and errno counts.
 * Copyright 2026 Phoenix CAN authors. Apache-2.0.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/time.h>
#include <sys/can_dcmd.h>
#include "phoenix_shm.h"

static void on_alarm(int sig) { (void)sig; }

static const int known[] = {
    CAN_DEVCTL_GET_MID, CAN_DEVCTL_SET_MID, CAN_DEVCTL_GET_MFILTER, CAN_DEVCTL_SET_MFILTER,
    CAN_DEVCTL_GET_PRIO, CAN_DEVCTL_SET_PRIO, CAN_DEVCTL_GET_TIMESTAMP, CAN_DEVCTL_SET_TIMESTAMP,
    CAN_DEVCTL_READ_CANMSG_EXT, CAN_DEVCTL_WRITE_CANMSG_EXT, CAN_DEVCTL_ERROR, CAN_DEVCTL_DEBUG_INFO,
    CAN_DEVCTL_GET_INFO, CAN_DEVCTL_GET_STATS, CAN_DEVCTL_RX_FRAME_RAW_NOBLOCK,
    CAN_DEVCTL_RX_FRAME_RAW_BLOCK, CAN_DEVCTL_TX_FRAME_RAW,
};
#define NKNOWN (sizeof(known) / sizeof(known[0]))

static unsigned long long rnd_state;
static unsigned rnd(void) { rnd_state = rnd_state * 6364136223846793005ull + 1442695040888963407ull; return (unsigned)(rnd_state >> 33); }

int main(int argc, char **argv)
{
    unsigned unit = 0, iters = 20000, seed = (unsigned)time(NULL);
    int opt;
    while ((opt = getopt(argc, argv, "u:n:s:")) != -1) {
        if (opt == 'u') unit = (unsigned)strtoul(optarg, NULL, 0);
        else if (opt == 'n') iters = (unsigned)strtoul(optarg, NULL, 0);
        else if (opt == 's') seed = (unsigned)strtoul(optarg, NULL, 0);
        else { fprintf(stderr, "usage: %s [-u unit] [-n iterations] [-s seed]\n", argv[0]); return 2; }
    }
    rnd_state = seed;
    struct ph_shm *s = ph_shm_view(unit);
    if (!s) { printf("FAIL: no /phoenix-can%u\n", unit); return 1; }
    int fe_pid = atomic_load(&s->fe_pid);
    unsigned fe_gen = atomic_load(&s->fe_generation), be_gen = atomic_load(&s->generation);
    signal(SIGALRM, on_alarm);   /* no SA_RESTART: a blocked devctl returns EINTR */

    char rx[64], tx[64];
    snprintf(rx, sizeof(rx), "/dev/can%u/rx0", unit);
    snprintf(tx, sizeof(tx), "/dev/can%u/tx0", unit);
    unsigned ok = 0, err[128] = {0}, other = 0, opens_failed = 0;
    static unsigned char buf[4096];

    for (unsigned it = 0; it < iters; it++) {
        int is_rx = rnd() & 1;
        int fd = open(is_rx ? rx : tx, O_RDWR | ((rnd() & 3) ? O_NONBLOCK : 0));
        if (fd == -1) { opens_failed++; usleep(1000); continue; }
        unsigned calls = 1 + rnd() % 8;
        for (unsigned c = 0; c < calls; c++) {
            int dcmd;
            unsigned r = rnd() % 10;
            if (r < 7) dcmd = known[rnd() % NKNOWN];
            else if (r < 9) dcmd = (int)rnd();                          /* anything at all */
            else dcmd = __DIOTF(_DCMD_MISC, rnd() & 0xFF, CAN_MSG);    /* right size, unknown command */
            size_t n;
            switch (rnd() % 5) {
            case 0: n = 0; break;
            case 1: n = rnd() % 8; break;
            case 2: n = sizeof(CAN_MSG) - 1 + rnd() % 3; break;
            case 3: n = rnd() % sizeof(buf); break;
            default: n = sizeof(CAN_MSG); break;
            }
            for (size_t i = 0; i < n; i++) buf[i] = (unsigned char)rnd();
            if (rnd() & 1) { CAN_MSG *m = (CAN_MSG *)buf; if (n >= sizeof(*m)) m->len = (uint8_t)(rnd() % 80); }
            struct itimerval tv = { {0, 0}, {0, 2000 + rnd() % 8000} };  /* cut blocking reads short */
            setitimer(ITIMER_REAL, &tv, NULL);
            int e = devctl(fd, dcmd, n ? buf : NULL, n, NULL);
            struct itimerval z = { {0, 0}, {0, 0} };
            setitimer(ITIMER_REAL, &z, NULL);
            if (e == EOK) ok++; else if (e > 0 && e < 128) err[e]++; else other++;
        }
        close(fd);
        if ((it % 1000) == 999 && atomic_load(&s->fe_pid) != fe_pid) break;
    }

    /* The mailbox ID and filter are shared by every client and now filter frames (MFILTER != 0), so the random
     * SET_MID / SET_MFILTER calls above would leave later clients with a filter nobody asked for. Put them back. */
    {
        int fd = open(rx, O_RDWR | O_NONBLOCK);
        if (fd != -1) { uint32_t z = 0; devctl(fd, CAN_DEVCTL_SET_MFILTER, &z, sizeof(z), NULL); devctl(fd, CAN_DEVCTL_SET_MID, &z, sizeof(z), NULL); close(fd); }
    }
    int alive = kill(fe_pid, 0) == 0 && atomic_load(&s->fe_pid) == fe_pid;
    printf("errno counts: EOK %u", ok);
    for (int e = 1; e < 128; e++) if (err[e]) printf(", %s %u", strerror(e), err[e]);
    printf(", other %u, opens failed %u\n", other, opens_failed);
    printf("FUZZ iterations=%u seed=%u fe_alive=%d fe_gen_change=%u be_gen_change=%u q_overflows=%llu\n",
           iters, seed, alive, atomic_load(&s->fe_generation) - fe_gen, atomic_load(&s->generation) - be_gen,
           (unsigned long long)atomic_load(&s->q_overflows));
    return alive && atomic_load(&s->fe_generation) == fe_gen && atomic_load(&s->generation) == be_gen ? 0 : 1;
}
