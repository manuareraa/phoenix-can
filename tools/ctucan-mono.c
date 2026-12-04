/*
 * ctucan-mono: the BASELINE. A conventional single-process driver built from the same code:
 * resource manager and hardware access in one process, state in private memory, and the core
 * is reset at every start. This is what a plain HAM restart gives you.
 *   ctucan-mono [-u unit] [-c core] [-q]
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
    while ((opt = getopt(argc, argv, "u:c:q")) != -1) {
        if (opt == 'u') unit = (unsigned)strtoul(optarg, NULL, 0);
        else if (opt == 'c') o.core = atoi(optarg);
        else if (opt == 'q') o.quiet = 1;
        else { fprintf(stderr, "usage: %s [-u unit] [-c core] [-q]\n", argv[0]); return 2; }
    }
    s = malloc(sizeof(*s));               /* private: dies with the process, like any driver's state */
    if (!s) return 1;
    ph_shm_init(s);
    pthread_t t;
    if (pthread_create(&t, NULL, be_thread, NULL) != 0) return 1;
    return fe_run(s, unit, o.quiet);
}
