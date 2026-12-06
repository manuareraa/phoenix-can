/*
 * phoenix-be: the crash-prone back end. Opens /phoenix-canN (made by phoenix-fe) and owns
 * one CTU core. Restart it with phoenix-sup or HAM; it recovers without resetting the core.
 *   phoenix-be [-u unit] [-c core] [-p n] [-e n] [-a m] [-w s] [-q]
 *   phoenix-be -C [-u unit]   live-update check: is /phoenix-canN compatible with this build? Prints
 *         why not, touches nothing, exits 0 (compatible), 3 (incompatible) or 1 (missing).
 *   -p n  crash-loop guard: after n restarts in a row that made no progress, drop the frame in hand
 *         (default 3, 0 = off). See docs/DESIGN.md "Poison frames".
 *   -e n  escalation ladder: reset the controller at the n-th start in a row that follows a TX
 *         hardware stall (default 2: one plain restart first; 0 = never reset).
 *   -a m  raise the alarm instead of resetting once m resets happened within the window (default 3,
 *         0 = never).   -w s  that window in seconds (default 60). See docs/DESIGN.md "Escalation ladder".
 *   -P prio  run every back-end thread (the RX loop and the TX thread it creates) as SCHED_FIFO at
 *         prio, and lock all memory (mlockall), so page faults and round-robin time slicing cannot
 *         delay it. Default: off (the inherited priority and policy, normally 10 round-robin). Under
 *         the security policy, phx_be_t would need the "priority" and "mem_lock" abilities for this.
 *   -b bps  nominal bit rate (default 500000)   -d bps  data bit rate (default 2000000; 0 = same as nominal)
 *   -k hz   the core's system clock (default 80000000; the integrator's choice: the CTU core is an IP block)
 *   -T hz   rate of the controller time base for RX timestamps (default: -k). BTR/BTR_FD are programmed at
 *         the start that resets the core and read back; a restart that does not reset keeps what the core holds.
 *         Rates are never rounded: a rate the clock cannot make exactly is refused (exit 2). See docs/DESIGN.md
 *         "Controller gaps".
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include "phoenix_be.h"

int main(int argc, char **argv)
{
    unsigned unit = 0; int opt, check = 0, prio = 0;
    struct be_opts o = { .core = 0, .loop_n = 3, .esc_n = 2, .alarm_m = 3, .esc_win_s = 60 };
    while ((opt = getopt(argc, argv, "u:c:p:e:a:w:qCP:b:d:k:T:")) != -1) {
        if (opt == 'u') unit = (unsigned)strtoul(optarg, NULL, 0);
        else if (opt == 'c') o.core = atoi(optarg);
        else if (opt == 'p') o.loop_n = atoi(optarg);
        else if (opt == 'e') o.esc_n = atoi(optarg);
        else if (opt == 'a') o.alarm_m = atoi(optarg);
        else if (opt == 'w') o.esc_win_s = atoi(optarg);
        else if (opt == 'q') o.quiet = 1;
        else if (opt == 'C') check = 1;
        else if (opt == 'P') prio = atoi(optarg);
        else if (opt == 'b' || opt == 'd' || opt == 'k' || opt == 'T') {
            if (be_opt_timing(&o, opt, optarg) != 1) { fprintf(stderr, "phoenix-be: bad value '%s' for -%c\n", optarg, opt); return 2; }
        }
        else { fprintf(stderr, "usage: %s [-u unit] [-c core] [-p loop_n] [-e esc_n] [-a alarm_m] [-w window_s] [-P fifo_prio] [-b nominal_bps] [-d data_bps] [-k clock_hz] [-T timebase_hz] [-q] | -C [-u unit]\n", argv[0]); return 2; }
    }
    if (!check && be_opts_check_timing(&o) != 0) return 2;
    if (check) {
        printf("phoenix-be: this build is software v%u, layout v%u size %zu\n",
               (unsigned)PH_BE_SW_VERSION, PH_VERSION, sizeof(struct ph_shm));
        int rc = ph_shm_check(unit, 1);
        return rc == 0 ? 0 : rc == -1 ? 1 : 3;
    }
    if (prio > 0) {   /* before be_run, so the TX thread it creates inherits it (PTHREAD_INHERIT_SCHED) */
        struct sched_param sp = { .sched_priority = prio };
        int e = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        if (e) { fprintf(stderr, "phoenix-be: SCHED_FIFO %d refused: %s\n", prio, strerror(e)); return 1; }
        if (mlockall(MCL_CURRENT | MCL_FUTURE) == -1) { fprintf(stderr, "phoenix-be: mlockall: %s\n", strerror(errno)); return 1; }
        if (!o.quiet) fprintf(stderr, "phoenix-be: SCHED_FIFO priority %d, memory locked\n", prio);
    }
    struct ph_shm *s = NULL;
    for (int i = 0; i < 50 && !(s = ph_shm_open(unit)); i++) usleep(100000);   /* front end may still be starting */
    if (!s) return 1;
    return be_run(s, &o);
}
