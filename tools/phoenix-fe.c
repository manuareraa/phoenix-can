/*
 * phoenix-fe: the stable front end. Creates /phoenix-canN and serves /dev/canN/{rx0,tx0}.
 *   phoenix-fe [-u unit] [-q]
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "phoenix_fe.h"

int main(int argc, char **argv)
{
    unsigned unit = 0; int quiet = 0, opt;
    while ((opt = getopt(argc, argv, "u:q")) != -1) {
        if (opt == 'u') unit = (unsigned)strtoul(optarg, NULL, 0);
        else if (opt == 'q') quiet = 1;
        else { fprintf(stderr, "usage: %s [-u unit] [-q]\n", argv[0]); return 2; }
    }
    struct ph_shm *s = ph_shm_create(unit);
    if (!s) return 1;
    return fe_run(s, unit, quiet);
}
