/*
 * Phoenix CAN back end. SPDX-License-Identifier: Apache-2.0
 */
#ifndef PHOENIX_BE_H
#define PHOENIX_BE_H
#include "phoenix_shm.h"

#ifndef PH_BE_SW_VERSION
#define PH_BE_SW_VERSION 1u   /* back-end software version; make EXTRA=-DPH_BE_SW_VERSION=2 builds "v2" for the live-update test */
#endif

struct be_opts {
    int core;          /* CTU core index on the card */
    int reset_always;  /* 1 = behave like a conventional driver: reset the core at every start */
    int reuse_hw;      /* 1 = baseline without the reset (ctucan-mono -n): keep an enabled core as it is,
                          but with no saved state to recover from (private memory died with the process) */
    int quiet;
    int loop_n;        /* crash-loop guard: act after this many no-progress restarts in a row; 0 = off */
};

int be_run(struct ph_shm *s, const struct be_opts *o);   /* does not return unless it fails */

#endif
