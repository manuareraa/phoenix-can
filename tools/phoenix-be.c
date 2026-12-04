/*
 * phoenix-be: the crash-prone back end. Opens /phoenix-canN (made by phoenix-fe) and owns
 * one CTU core. Restart it with phoenix-sup or HAM; it recovers without resetting the core.
 *   phoenix-be [-u unit] [-c core] [-q]
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "phoenix_be.h"

int main(int argc, char **argv)
{
    unsigned unit = 0; int opt;
    struct be_opts o = { .core = 0 };
    while ((opt = getopt(argc, argv, "u:c:q")) != -1) {
        if (opt == 'u') unit = (unsigned)strtoul(optarg, NULL, 0);
        else if (opt == 'c') o.core = atoi(optarg);
        else if (opt == 'q') o.quiet = 1;
        else { fprintf(stderr, "usage: %s [-u unit] [-c core] [-q]\n", argv[0]); return 2; }
    }
    struct ph_shm *s = NULL;
    for (int i = 0; i < 50 && !(s = ph_shm_open(unit)); i++) usleep(100000);   /* front end may still be starting */
    if (!s) return 1;
    return be_run(s, &o);
}
