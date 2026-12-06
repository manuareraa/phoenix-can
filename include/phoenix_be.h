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
    int esc_n;         /* escalation: reset the controller at the esc_n-th start in a row after a TX hardware
                          stall; 0 = never (the ladder stops at plain restarts) */
    int alarm_m;       /* escalation: raise the alarm instead of a reset once alarm_m resets happened inside
                          esc_win_s seconds; 0 = never */
    int esc_win_s;     /* the alarm rung's window, seconds */
    uint32_t clk_hz;   /* core clock for bit timing (0 = 80 MHz); the CTU core is an IP block, its clock is the integrator's */
    uint32_t nom_bps, data_bps;   /* bit rates (0 = 500 kbit/s and 2 Mbit/s); data 0 would mean "same as nominal" */
    uint32_t ts_hz;    /* rate of the controller time base for RX timestamps (0 = same as clk_hz) */
};

/* Parse -b/-d/-k/-T of phoenix-be and ctucan-mono into o. 1 if opt was one of them, 0 if not, -1 on a bad value. */
int be_opt_timing(struct be_opts *o, int opt, const char *arg);
/* Check the options' bit timing without touching hardware: 0 or a negative errno (message printed). */
int be_opts_check_timing(const struct be_opts *o);

int be_run(struct ph_shm *s, const struct be_opts *o);   /* does not return unless it fails */

#endif
