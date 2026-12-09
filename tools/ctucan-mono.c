/*
 * ctucan-mono: the BASELINE. A conventional single-process driver built from the same code:
 * resource manager and hardware access in one process, state in private memory, and the core
 * is reset at every start. A supervisor (QPLMS, HAM or phoenix-sup) restarts it after a kill.
 *   ctucan-mono [-u unit] [-c core] [-n] [-q]
 *   -n: do not reset a core that is already enabled (a fairer baseline: nothing in the FIFO is thrown
 *       away, but the driver has no saved state, so a frame cut mid-read leaves the FIFO misaligned
 *       and a TX frame in flight is unknown).
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include "phoenix_be.h"
#include "phoenix_fe.h"

static struct be_opts o = { .core = 0, .reset_always = 1 };
static struct ph_shm *s;

static void *be_thread(void *arg) { (void)arg; be_run(s, &o); exit(1); }

int main(int argc, char **argv)
{
    unsigned unit = 0; int opt;
    while ((opt = getopt(argc, argv, "u:c:nqb:d:k:T:")) != -1) {
        if (opt == 'u') unit = (unsigned)strtoul(optarg, NULL, 0);
        else if (opt == 'c') o.core = atoi(optarg);
        else if (opt == 'q') o.quiet = 1;
        else if (opt == 'b' || opt == 'd' || opt == 'k' || opt == 'T') {
            if (be_opt_timing(&o, opt, optarg) != 1) { fprintf(stderr, "ctucan-mono: bad value '%s' for -%c\n", optarg, opt); return 2; }
        }
        else if (opt == 'n') { o.reset_always = 0; o.reuse_hw = 1; }
        else { fprintf(stderr, "usage: %s [-u unit] [-c core] [-n] [-q] [-b bps] [-d bps] [-k clock_hz] [-T hz]\n", argv[0]); return 2; }
    }
    if (be_opts_check_timing(&o) != 0) return 2;
    s = aligned_alloc(PH_PAGE, sizeof(*s));   /* page-aligned like the shared parts; private: dies with the process, like any driver's state */
    if (!s) return 1;
    ph_shm_init(s);
    pthread_t t;
    if (pthread_create(&t, NULL, be_thread, NULL) != 0) return 1;
    return fe_run(s, unit, o.quiet);
}
