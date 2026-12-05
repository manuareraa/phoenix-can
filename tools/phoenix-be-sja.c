/*
 * phoenix-be-sja: the Phoenix back end for an SJA1000 (Kvaser PCIcan-style card, classic CAN).
 * Drop-in for phoenix-be: same shared memory, same front end, same supervisors.
 *   phoenix-be-sja [-u unit] [-r] [-q]     -r: reset the controller at every start (a conventional driver)
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "phoenix_be.h"

int be_run_sja(struct ph_shm *s, const struct be_opts *o);

int main(int argc, char **argv)
{
    unsigned unit = 0; int opt;
    struct be_opts o = { 0 };
    while ((opt = getopt(argc, argv, "u:c:rq")) != -1) {
        if (opt == 'u') unit = (unsigned)strtoul(optarg, NULL, 0);
        else if (opt == 'c') { /* accepted for drop-in use with phoenix-be command lines; one controller */ }
        else if (opt == 'r') o.reset_always = 1;
        else if (opt == 'q') o.quiet = 1;
        else { fprintf(stderr, "usage: %s [-u unit] [-r] [-q]\n", argv[0]); return 2; }
    }
    struct ph_shm *s = NULL;
    for (int i = 0; i < 50 && !(s = ph_shm_open(unit)); i++) usleep(100000);
    if (!s) return 1;
    return be_run_sja(s, &o);
}
