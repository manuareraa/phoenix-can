/*
 * phoenix-be: the crash-prone back end. Opens /phoenix-canN (made by phoenix-fe) and owns
 * one CTU core. Restart it with phoenix-sup or HAM; it recovers without resetting the core.
 *   phoenix-be [-u unit] [-c core] [-p n] [-q]
 *   phoenix-be -C [-u unit]   live-update check: is /phoenix-canN compatible with this build? Prints
 *         why not, touches nothing, exits 0 (compatible), 3 (incompatible) or 1 (missing).
 *   -p n  crash-loop guard: after n restarts in a row that made no progress, drop the frame in hand
 *         (default 3, 0 = off). See docs/DESIGN.md "Poison frames".
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "phoenix_be.h"

int main(int argc, char **argv)
{
    unsigned unit = 0; int opt, check = 0;
    struct be_opts o = { .core = 0, .loop_n = 3 };
    while ((opt = getopt(argc, argv, "u:c:p:qC")) != -1) {
        if (opt == 'u') unit = (unsigned)strtoul(optarg, NULL, 0);
        else if (opt == 'c') o.core = atoi(optarg);
        else if (opt == 'p') o.loop_n = atoi(optarg);
        else if (opt == 'q') o.quiet = 1;
        else if (opt == 'C') check = 1;
        else { fprintf(stderr, "usage: %s [-u unit] [-c core] [-p loop_n] [-q] | -C [-u unit]\n", argv[0]); return 2; }
    }
    if (check) {
        printf("phoenix-be: this build is software v%u, layout v%u size %zu\n",
               (unsigned)PH_BE_SW_VERSION, PH_VERSION, sizeof(struct ph_shm));
        int rc = ph_shm_check(unit, 1);
        return rc == 0 ? 0 : rc == -1 ? 1 : 3;
    }
    struct ph_shm *s = NULL;
    for (int i = 0; i < 50 && !(s = ph_shm_open(unit)); i++) usleep(100000);   /* front end may still be starting */
    if (!s) return 1;
    return be_run(s, &o);
}
