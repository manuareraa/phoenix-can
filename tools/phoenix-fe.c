/*
 * phoenix-fe: the stable front end. Creates /phoenix-canN and serves /dev/canN/{rx0,tx0}.
 *   phoenix-fe [-u unit] [-q] [-c] [-m mode]
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "phoenix_fe.h"

int main(int argc, char **argv)
{
    unsigned unit = 0; int quiet = 0, clean = 0, opt, reused = 0;
    while ((opt = getopt(argc, argv, "u:qcm:")) != -1) {
        if (opt == 'u') unit = (unsigned)strtoul(optarg, NULL, 0);
        else if (opt == 'q') quiet = 1;
        else if (opt == 'c') clean = 1;
        else if (opt == 'm') ph_fe_dev_mode = (unsigned)strtoul(optarg, NULL, 8) & 0777;
        else { fprintf(stderr, "usage: %s [-u unit] [-q] [-c] [-m mode]\n  -c  clean start (default: reuse /phoenix-canN, i.e. a restart)\n  -m  octal mode of /dev/canN/rx0 and tx0 (default 0660)\n", argv[0]); return 2; }
    }
    struct ph_shm *s = clean ? ph_shm_create(unit) : ph_shm_attach(unit, &reused);
    if (s && reused && !quiet) fprintf(stderr, "phoenix-fe: reusing /phoenix-can%u (front-end restart)\n", unit);
    if (!s) return 1;
    return fe_run(s, unit, quiet);
}
