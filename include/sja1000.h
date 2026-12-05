/*
 * Phoenix CAN: NXP SJA1000 (PeliCAN mode) on a Kvaser PCIcan-style card, QNX 8.0.
 * Clean-room: register addresses and bits from the public SJA1000 data sheet (NXP, "SJA1000
 * Stand-alone CAN controller", PeliCAN mode) and the register behaviour of QEMU 8.2.2's kvaser_pci
 * model (read for facts only; no code copied from its GPL sources).
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SJA1000_H
#define SJA1000_H
#include <stdint.h>
#include <stdbool.h>
#include <pci/pci.h>
#include "ctucan_hw.h"     /* struct ctu_frame: the frame type the shared memory carries */

/* Kvaser PCIcan: AMCC S5920 PCI bridge. BAR0 = S5920 registers, BAR1 = SJA1000 registers,
 * BAR2 = Xilinx glue; all three are I/O space (port I/O, not MMIO). */
#define SJA_PCI_VID        0x10E8u
#define SJA_PCI_DID        0x8406u
#define SJA_BAR_S5920      0
#define SJA_BAR_REGS       1
#define S5920_INTCSR       0x38u         /* 32-bit; bit 13 enables the add-on (SJA1000) interrupt */
#define S5920_INTCSR_ADDON 0x00002000u

/* PeliCAN registers (operating mode unless noted) */
#define SJA_MOD    0     /* mode */
#define SJA_CMR    1     /* command (write only) */
#define SJA_SR     2     /* status */
#define SJA_IR     3     /* interrupt (reading clears it) */
#define SJA_IER    4     /* interrupt enable */
#define SJA_BTR0   6     /* bus timing 0 (reset mode) */
#define SJA_BTR1   7     /* bus timing 1 (reset mode) */
#define SJA_OCR    8     /* output control (reset mode) */
#define SJA_FRAME  16    /* 13 bytes: read = RX buffer (head of the RX FIFO), write = TX buffer */
#define SJA_ACR0   16    /* acceptance code 0..3 (reset mode) */
#define SJA_AMR0   20    /* acceptance mask 0..3 (reset mode); 1 bits = don't care */
#define SJA_CDR    31    /* clock divider; bit 7 selects PeliCAN mode */

#define SJA_MOD_RM   0x01u   /* reset mode */
#define SJA_MOD_AFM  0x08u   /* single acceptance filter */
#define SJA_CMR_TR   0x01u   /* transmission request */
#define SJA_CMR_AT   0x02u   /* abort transmission */
#define SJA_CMR_RRB  0x04u   /* release receive buffer: drops the frame at the head of the RX FIFO */
#define SJA_CMR_CDO  0x08u   /* clear data overrun */
#define SJA_SR_RBS   0x01u   /* receive buffer status: at least one frame in the RX FIFO */
#define SJA_SR_DOS   0x02u   /* data overrun */
#define SJA_SR_TBS   0x04u   /* transmit buffer released (CPU may write it) */
#define SJA_SR_TCS   0x08u   /* last requested transmission completed */
#define SJA_CDR_PELICAN 0x80u
#define SJA_FI_FF    0x80u   /* frame info: extended frame */
#define SJA_FI_RTR   0x40u   /* frame info: remote frame */
#define SJA_FRAME_BYTES 13u

struct sja_dev {
    pci_devhdl_t hdl;
    uintptr_t    io;         /* SJA1000 register base (port) */
    uintptr_t    s5920;      /* S5920 register base (port) */
    uint64_t     io_phys;
    int          irq;
};

/* Opens the card and gains I/O privity for the calling thread (port I/O needs it for life). */
int  sja_open(struct sja_dev *d);
void sja_close(struct sja_dev *d);
uint8_t sja_rd(const struct sja_dev *d, unsigned reg);
void    sja_wr(const struct sja_dev *d, unsigned reg, uint8_t v);
/* Reset and set up: PeliCAN, accept every ID, interrupts off at the card, operating mode, RX FIFO
 * emptied. Returns the number of stale frames it released, or -1. */
int  sja_init(const struct sja_dev *d);
bool sja_enabled(const struct sja_dev *d);      /* PeliCAN and in operating mode */
/* RX: read the head frame's 13 bytes. Reading does not remove it (only CMR.RRB does). */
void sja_peek_raw(const struct sja_dev *d, uint8_t raw[SJA_FRAME_BYTES]);
void sja_decode(const uint8_t raw[SJA_FRAME_BYTES], struct ctu_frame *f);
/* TX: can this frame go out on a classic CAN controller? (no FD, at most 8 data bytes) */
bool sja_frame_ok(const struct ctu_frame *f);
void sja_fill(const struct sja_dev *d, const struct ctu_frame *f);   /* TX buffer; needs SR.TBS */
#endif
