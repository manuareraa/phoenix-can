/*
 * Phoenix CAN: low-level access to an SJA1000 on a Kvaser PCIcan-style card, QNX 8.0.
 * Clean-room, from the SJA1000 data sheet (PeliCAN mode) and register facts; see include/sja1000.h.
 * Tested only against QEMU 8.2.2's kvaser_pci model, which ignores bit timing and sends instantly.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <stdint.h>
#include <sys/neutrino.h>
#include <hw/inout.h>
#include "sja1000.h"

uint8_t sja_rd(const struct sja_dev *d, unsigned reg) { return in8(d->io + reg); }
void    sja_wr(const struct sja_dev *d, unsigned reg, uint8_t v) { out8(d->io + reg, v); }

int sja_open(struct sja_dev *d)
{
    memset(d, 0, sizeof(*d));
    d->irq = -1;
    pci_bdf_t bdf = pci_device_find(0, SJA_PCI_VID, SJA_PCI_DID, PCI_CCODE_ANY);
    if (bdf == PCI_BDF_NONE) { fprintf(stderr, "sja: device %04x:%04x not found\n", SJA_PCI_VID, SJA_PCI_DID); return -1; }
    pci_err_t err;
    d->hdl = pci_device_attach(bdf, pci_attachFlags_e_OWNER, &err);
    if (d->hdl == NULL) { fprintf(stderr, "sja: attach: %s\n", pci_strerror(err)); return -1; }
    /* The registers are in I/O space: every access is an in/out instruction, which needs I/O
     * privity for as long as the driver runs (unlike the CTU CAN FD back end, whose MMIO needs
     * none after set-up). */
    if (ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)(uintptr_t)_NTO_IO_LEVEL_1) == -1) { perror("sja: ThreadCtl(IO)"); goto fail; }
    pci_ba_t ba[6];
    int_t nba = 6;
    err = pci_device_read_ba(d->hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);
    if (err != PCI_ERR_OK) { fprintf(stderr, "sja: read_ba: %s\n", pci_strerror(err)); goto fail; }
    for (int i = 0; i < nba; i++) {
        if (ba[i].type != pci_asType_e_IO) continue;
        uintptr_t p = mmap_device_io(ba[i].size, ba[i].addr);
        if (p == (uintptr_t)MAP_DEVICE_FAILED) { perror("sja: mmap_device_io"); goto fail; }
        if (ba[i].bar_num == SJA_BAR_REGS) { d->io = p; d->io_phys = ba[i].addr; }
        else if (ba[i].bar_num == SJA_BAR_S5920) d->s5920 = p;
    }
    if (d->io == 0 || d->s5920 == 0) { fprintf(stderr, "sja: BAR0/BAR1 I/O ranges not found\n"); goto fail; }
    pci_irq_t irq[2];
    int_t nirq = 2;
    if (pci_device_read_irq(d->hdl, &nirq, irq) == PCI_ERR_OK && nirq > 0) d->irq = (int)irq[0];
    return 0;
fail:
    sja_close(d);
    return -1;
}

void sja_close(struct sja_dev *d)
{
    if (d->hdl) pci_device_detach(d->hdl);
    memset(d, 0, sizeof(*d));
    d->irq = -1;
}

bool sja_enabled(const struct sja_dev *d)
{
    return (sja_rd(d, SJA_CDR) & SJA_CDR_PELICAN) && !(sja_rd(d, SJA_MOD) & SJA_MOD_RM);
}

int sja_init(const struct sja_dev *d)
{
    /* Interrupts off at the bridge: this driver polls. */
    out32(d->s5920 + S5920_INTCSR, in32(d->s5920 + S5920_INTCSR) & ~S5920_INTCSR_ADDON);
    /* Reset request first (bit 0 of register 0 in both BasicCAN and PeliCAN), then PeliCAN: the
     * data sheet allows CDR writes only in reset mode. */
    sja_wr(d, SJA_MOD, SJA_MOD_RM);
    sja_wr(d, SJA_CDR, SJA_CDR_PELICAN);
    sja_wr(d, SJA_MOD, SJA_MOD_RM);
    int i;
    for (i = 0; i < 1000 && !(sja_rd(d, SJA_MOD) & SJA_MOD_RM); i++) {}
    if (!(sja_rd(d, SJA_MOD) & SJA_MOD_RM)) { fprintf(stderr, "sja: reset mode not entered\n"); return -1; }
    for (unsigned k = 0; k < 4; k++) { sja_wr(d, SJA_ACR0 + k, 0x00); sja_wr(d, SJA_AMR0 + k, 0xFF); }  /* accept all */
    sja_wr(d, SJA_BTR0, 0x00);   /* 500 kbit/s with the card's 16 MHz clock [I]; QEMU ignores timing */
    sja_wr(d, SJA_BTR1, 0x1C);
    sja_wr(d, SJA_OCR, 0xDA);    /* normal output mode, push-pull (the usual value for these cards) */
    sja_wr(d, SJA_IER, 0x00);
    sja_wr(d, SJA_MOD, SJA_MOD_AFM);                       /* leave reset mode */
    for (i = 0; i < 1000 && (sja_rd(d, SJA_MOD) & SJA_MOD_RM); i++) {}
    if (sja_rd(d, SJA_MOD) & SJA_MOD_RM) { fprintf(stderr, "sja: operating mode not entered\n"); return -1; }
    /* A reset need not empty the RX FIFO (QEMU 8.2.2 keeps it): release whatever is left from
     * before, so a fresh start never delivers stale frames. */
    int n = 0;
    while ((sja_rd(d, SJA_SR) & SJA_SR_RBS) && n < 64) { sja_wr(d, SJA_CMR, SJA_CMR_RRB); n++; }
    if (sja_rd(d, SJA_SR) & SJA_SR_DOS) sja_wr(d, SJA_CMR, SJA_CMR_CDO);
    return n;
}

void sja_peek_raw(const struct sja_dev *d, uint8_t raw[SJA_FRAME_BYTES])
{
    for (unsigned i = 0; i < SJA_FRAME_BYTES; i++) raw[i] = sja_rd(d, SJA_FRAME + i);
}

void sja_decode(const uint8_t raw[SJA_FRAME_BYTES], struct ctu_frame *f)
{
    memset(f, 0, sizeof(*f));
    uint8_t fi = raw[0];
    f->ide = (fi & SJA_FI_FF) != 0;
    f->rtr = (fi & SJA_FI_RTR) != 0;
    f->len = fi & 0x0F;
    if (f->len > 8) f->len = 8;
    const uint8_t *data;
    if (f->ide) {
        f->id = ((uint32_t)raw[1] << 21) | ((uint32_t)raw[2] << 13) | ((uint32_t)raw[3] << 5) | (raw[4] >> 3);
        data = raw + 5;
    } else {
        f->id = ((uint32_t)raw[1] << 3) | (raw[2] >> 5);
        data = raw + 3;
    }
    if (!f->rtr) memcpy(f->data, data, f->len);
}

bool sja_frame_ok(const struct ctu_frame *f) { return !f->fdf && f->len <= 8; }

void sja_fill(const struct sja_dev *d, const struct ctu_frame *f)
{
    uint8_t len = f->len > 8 ? 8 : f->len;
    sja_wr(d, SJA_FRAME, (uint8_t)((f->ide ? SJA_FI_FF : 0) | (f->rtr ? SJA_FI_RTR : 0) | len));
    unsigned at;
    if (f->ide) {
        uint32_t id = f->id & 0x1FFFFFFFu;
        sja_wr(d, SJA_FRAME + 1, (uint8_t)(id >> 21));
        sja_wr(d, SJA_FRAME + 2, (uint8_t)(id >> 13));
        sja_wr(d, SJA_FRAME + 3, (uint8_t)(id >> 5));
        sja_wr(d, SJA_FRAME + 4, (uint8_t)(id << 3));
        at = 5;
    } else {
        uint32_t id = f->id & 0x7FFu;
        sja_wr(d, SJA_FRAME + 1, (uint8_t)(id >> 3));
        sja_wr(d, SJA_FRAME + 2, (uint8_t)(id << 5));
        at = 3;
    }
    if (!f->rtr)
        for (unsigned i = 0; i < len; i++) sja_wr(d, SJA_FRAME + at + i, f->data[i]);
}
