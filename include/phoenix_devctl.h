/*
 * Phoenix CAN private devctls on /dev/canN/rx0 and tx0, next to the standard <sys/can_dcmd.h> set.
 * tools/phoenix-stat.c is the client. SPDX-License-Identifier: Apache-2.0
 */
#ifndef PHOENIX_DEVCTL_H
#define PHOENIX_DEVCTL_H
#include <stdint.h>
#include <devctl.h>

#define PHOENIX_HEALTH_VERSION 2u

/* Everything an operator or a monitor needs to judge the driver, in one call. */
struct phoenix_health {
    uint32_t version;                 /* PHOENIX_HEALTH_VERSION */
    uint32_t be_generation, fe_generation, be_state;   /* be_state: 0 none, 1 recovering, 2 serving */
    uint32_t alarm;                   /* 1: escalation alarm latched (TX parked, RX served) */
    uint32_t stall_starts, esc_win_count;
    uint32_t tx_backlog;              /* frames queued for TX, not yet sent */
    uint64_t alarm_age_ms;            /* 0 if no alarm */
    uint64_t rx, tx, rx_lost, rx_resumed, tx_recovered_tok, tx_resent, tx_errors,
             core_resets, hw_stalls, esc_resets, esc_rx_lost, alarms,
             poison_rx, poison_tx, poison_flush, overruns, hb_fail;
    uint64_t fe_ring_errors;          /* v2: impossible RX ring values from the back end, refused */
};

#define PHOENIX_FAULT_VERSION 1u

/* Fault confinement and bit timing of the controller, as the back end last sampled them. */
struct phoenix_fault {
    uint32_t version;                 /* PHOENIX_FAULT_VERSION */
    uint32_t state;                   /* 0 error-active, 1 error-passive, 2 bus-off, 3 integrating */
    uint32_t rec, tec, err_norm, err_fd;
    uint32_t event_seq;               /* +1 at every state change: poll it to see events you missed */
    uint32_t pad;
    uint64_t event_age_ms;            /* since the last state change; 0 if none yet */
    uint64_t err_warning, err_passive, bus_off, bus_off_recovered;   /* transitions since the shared memory was made */
    uint32_t clk_hz, nom_bps, data_bps, btr, btr_fd, ts_hz, timing_ok;
    uint32_t btr_set, btr_fd_set;     /* the BTR/BTR_FD words the last controller reset wrote (the registers may read back 0 on QEMU) */
    uint32_t pad2;
};

#define PHOENIX_DEVCTL_GET_HEALTH  __DIOF(_DCMD_MISC, 0x50, struct phoenix_health)
/* Clear a latched alarm (root only): the back end restarts, and that start resets the controller. */
#define PHOENIX_DEVCTL_CLEAR_ALARM __DION(_DCMD_MISC, 0x51)

#define PHOENIX_DEVCTL_GET_FAULT   __DIOF(_DCMD_MISC, 0x52, struct phoenix_fault)

#endif
