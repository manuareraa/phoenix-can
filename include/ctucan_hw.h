/*
 * Phoenix CAN: low-level access to CTU CAN FD cores on QNX 8.0.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef CTUCAN_HW_H
#define CTUCAN_HW_H

#include <stdint.h>
#include <stdbool.h>
#include <pci/pci.h>
#include "ctucan_timing.h"

#define CTU_MAX_CORES 2

struct ctu_frame {
    uint64_t ts;        /* controller RX timestamp (TIMESTAMP_U:L words); 0 for TX frames and when the controller gives none */
    uint32_t id;        /* 11-bit or 29-bit identifier */
    bool     ide;       /* extended (29-bit) identifier */
    bool     fdf;       /* CAN FD frame */
    bool     brs;       /* FD bit-rate switch */
    bool     rtr;       /* remote frame (classic only) */
    uint8_t  len;       /* data bytes: 0..8, 12, 16, 20, 24, 32, 48, 64 */
    uint8_t  data[64];
};

struct ctu_dev {
    pci_devhdl_t       hdl;
    volatile uint8_t  *bar1;
    uint64_t           bar1_size;
    uint64_t           bar1_phys;   /* physical address of BAR1 (for the security policy's mem_phys range) */
    volatile uint8_t  *core[CTU_MAX_CORES];
    int                ncores;
    int                irq;     /* -1 if unknown */
};

int  ctu_open(struct ctu_dev *d);            /* find, attach (owner), map; needs root */
int  ctu_open_flags(struct ctu_dev *d, int attach_flags);   /* OWNER|MULTI (on every attach) lets several processes map it */
void ctu_close(struct ctu_dev *d);

uint32_t ctu_rd(volatile uint8_t *core, unsigned off);
void     ctu_wr(volatile uint8_t *core, unsigned off, uint32_t v);

int  ctu_reset(volatile uint8_t *core);                       /* hard reset, leaves core disabled; -1 if RST never clears */
/* Program BTR and BTR_FD (only while SETTINGS.ENA = 0), then read both back. 0; -EBUSY if the core is
 * enabled (the registers ignore writes then); -EIO if a read-back differs from what was written. */
int  ctu_timing_apply(volatile uint8_t *core, const struct ctu_timing *t);
/* What the core holds now: decoded registers and the rates they give at clk_hz. */
void ctu_timing_read(volatile uint8_t *core, uint32_t clk_hz, uint32_t *btr, uint32_t *btr_fd,
                     uint32_t *nom_bps, uint32_t *data_bps);

/* Fault confinement as the core reports it (0 error-active, 1 error-passive, 2 bus-off). */
struct ctu_fault { unsigned state; unsigned rec, tec, err_norm, err_fd; bool ewl; };
/* Ask a bus-off node to reintegrate (COMMAND.ERCRST: keeps the RX FIFO and the TX buffers; test builds fake it). */
void ctu_fault_ercrst(volatile uint8_t *core);
void ctu_fault_read(volatile uint8_t *core, struct ctu_fault *f);

void ctu_enable(volatile uint8_t *core, bool fd);             /* SETTINGS.ENA (+ MODE.FDE) */
int  ctu_send(volatile uint8_t *core, const struct ctu_frame *f);  /* 0 queued, -1 no free buffer or core disabled */
int  ctu_fill(volatile uint8_t *core, int buf, const struct ctu_frame *f); /* write frame into an EMPTY TX buffer, no send; -1 if not EMPTY/disabled */
int  ctu_recv(volatile uint8_t *core, struct ctu_frame *f);        /* 1 got frame, 0 empty */
unsigned ctu_rx_pending(volatile uint8_t *core);

uint8_t ctu_len_to_dlc(uint8_t len);   /* rounds up to the next valid length */
uint8_t ctu_dlc_to_len(uint8_t dlc);

#endif
