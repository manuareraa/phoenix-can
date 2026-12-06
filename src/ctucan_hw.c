/*
 * Phoenix CAN: low-level access to CTU CAN FD cores on QNX 8.0.
 * Clean-room: written from the register facts in include/ctucan_regs.h.
 * Tested only against QEMU 8.2.2's ctucan_pci model, which ignores bit timing (BTR/BTR_FD)
 * and sends instantly. Real silicon also needs BTR set and a wait for bus integration.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <stdint.h>
#include <sys/neutrino.h>
#include "ctucan_regs.h"
#include "ctucan_hw.h"

static const uint8_t dlc_len[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64};

uint8_t ctu_dlc_to_len(uint8_t dlc) { return dlc_len[dlc & 0xF]; }

uint8_t ctu_len_to_dlc(uint8_t len)
{
    for (uint8_t d = 0; d < 16; d++)
        if (dlc_len[d] >= len) return d;
    return 15;
}

uint32_t ctu_rd(volatile uint8_t *core, unsigned off) { return *(volatile uint32_t *)(core + off); }
void ctu_wr(volatile uint8_t *core, unsigned off, uint32_t v) { *(volatile uint32_t *)(core + off) = v; }

#ifdef PH_PCI_DIRECT
/*
 * aarch64 (QEMU "virt") without pci-server: the SDP ships no pci_hw module for a generic ECAM host, so
 * pci-server cannot start there. This path finds the CTU CAN FD card through the ECAM window, gives
 * its BARs fixed addresses in the host's 32-bit MMIO window (nothing else assigns them: no firmware),
 * switches memory decoding and bus mastering on, and derives the interrupt from the virt board's
 * INTx wiring (SPI 3 + (slot + pin - 1) mod 4; GIC interrupt id = 32 + SPI). It stands in for libpci
 * only for this QEMU board and is not a PCI stack [I: the numbers come from QEMU's virt DT, dumped
 * with -machine virt,dumpdtb]. The x86 build does not use it.
 */
#include <fcntl.h>
#include <unistd.h>
#include <sys/file.h>
#define PH_ECAM_BASE   0x4010000000ull   /* virt high ECAM */
#define PH_MMIO_BASE   0x10000000ull     /* virt 32-bit PCI MMIO window 0x10000000..0x3efeffff */
static uint32_t cfg_rd32(volatile uint8_t *c, unsigned off) { return *(volatile uint32_t *)(c + off); }
static void     cfg_wr32(volatile uint8_t *c, unsigned off, uint32_t v) { *(volatile uint32_t *)(c + off) = v; }
static int ctu_open_direct(struct ctu_dev *d)
{
    volatile uint8_t *ecam = mmap_device_memory(NULL, 0x100000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, PH_ECAM_BASE);
    if (ecam == MAP_FAILED) { perror("ctu: mmap ECAM"); return -1; }
    int dev = -1;
    for (int i = 0; i < 32; i++)
        if (cfg_rd32(ecam + ((unsigned)i << 15), 0) == (((uint32_t)CTU_PCI_DID << 16) | CTU_PCI_VID)) { dev = i; break; }
    if (dev < 0) { fprintf(stderr, "ctu: device %04x:%04x not found (ECAM scan)\n", CTU_PCI_VID, CTU_PCI_DID); goto fail; }
    volatile uint8_t *cfg = ecam + ((unsigned)dev << 15);
    int lk = open("/dev/shmem/.ph-pci.lock", O_CREAT | O_RDWR, 0600);
    if (lk >= 0) flock(lk, LOCK_EX);
    if ((cfg_rd32(cfg, 0x04) & 2u) == 0) {      /* memory decoding off: not set up yet */
        for (unsigned bar = 0; bar < 6; bar++) {
            unsigned off = 0x10 + 4 * bar;
            uint32_t old = cfg_rd32(cfg, off);
            if (old & 1u) continue;             /* I/O BAR: not used on this board */
            cfg_wr32(cfg, off, 0xffffffffu);
            uint32_t m = cfg_rd32(cfg, off) & ~0xfu;
            int is64 = ((old & 6u) == 4u);
            if (m == 0) { cfg_wr32(cfg, off, 0); if (is64) bar++; continue; }
            uint32_t size = ~m + 1u;            /* 32-bit sizing; BARs here are small */
            uint64_t addr = PH_MMIO_BASE + (uint64_t)dev * 0x1000000ull + (uint64_t)bar * 0x400000ull;
            if (size > 0x400000u) { fprintf(stderr, "ctu: BAR%u too large (0x%x)\n", bar, size); }
            cfg_wr32(cfg, off, (uint32_t)addr);
            if (is64) { cfg_wr32(cfg, off + 4, 0); bar++; }
        }
        cfg_wr32(cfg, 0x04, (cfg_rd32(cfg, 0x04) & 0xffffu) | 0x6u);   /* MEM + bus master */
    }
    if (lk >= 0) { flock(lk, LOCK_UN); close(lk); }
    uint32_t b1 = cfg_rd32(cfg, 0x10 + 4 * CTU_CORE_BAR) & ~0xfu;
    unsigned pin = (cfg_rd32(cfg, 0x3c) >> 8) & 0xffu;
    d->irq = pin ? (int)(32 + 3 + ((unsigned)dev + pin - 1) % 4) : -1;
    d->bar1_size = (uint64_t)CTU_MAX_CORES * CTU_CORE_STRIDE;
    d->bar1_phys = b1;
    void *p = mmap_device_memory(NULL, d->bar1_size, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, b1);
    munmap_device_memory((void *)ecam, 0x100000);
    ecam = MAP_FAILED;
    if (p == MAP_FAILED) { perror("ctu: mmap BAR1"); return -1; }
    d->bar1 = p;
    for (unsigned c = 0; c < CTU_MAX_CORES && (c + 1) * CTU_CORE_STRIDE <= d->bar1_size; c++) {
        volatile uint8_t *core = d->bar1 + c * CTU_CORE_STRIDE;
        if ((ctu_rd(core, CTU_DEVICE_ID) & 0xFFFF) != CTU_ID_MAGIC) break;
        d->core[d->ncores++] = core;
    }
    if (d->ncores > 0) return 0;
    fprintf(stderr, "ctu: no CTU CAN FD core answered in BAR1\n");
    ctu_close(d);
    return -1;
fail:
    if (ecam != MAP_FAILED) munmap_device_memory((void *)ecam, 0x100000);
    return -1;
}
#endif
int ctu_open(struct ctu_dev *d) { return ctu_open_flags(d, pci_attachFlags_e_OWNER); }

int ctu_open_flags(struct ctu_dev *d, int attach_flags)
{
    memset(d, 0, sizeof(*d));
    d->irq = -1;
#ifdef PH_PCI_DIRECT
    (void)attach_flags;
    return ctu_open_direct(d);
#endif
    pci_bdf_t bdf = pci_device_find(0, CTU_PCI_VID, CTU_PCI_DID, PCI_CCODE_ANY);
    if (bdf == PCI_BDF_NONE) { fprintf(stderr, "ctu: device %04x:%04x not found\n", CTU_PCI_VID, CTU_PCI_DID); return -1; }

    pci_err_t err;
    d->hdl = pci_device_attach(bdf, (pci_attachFlags_t)attach_flags, &err);
    if (d->hdl == NULL) { fprintf(stderr, "ctu: attach: %s\n", pci_strerror(err)); return -1; }

    /* I/O privity. Tested on the QNX 8.0 x86_64 VM (2026-12-04): MMIO to the mapped BAR works
     * without it (plain loads and MOVS), but libpci's pci_device_read_ba() faults (SIGSEGV) without
     * it; libpci appears to reach PCI config space with port I/O [I]. So privity is needed for the
     * PCI set-up only: phoenix-be gives it up for good once set up (be_drop_priv). */
#ifndef PH_NO_IOPRIV   /* -DPH_NO_IOPRIV: test build without I/O privity (shows the libpci fault) */
    if (ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)(uintptr_t)_NTO_IO_LEVEL_1) == -1) { perror("ctu: ThreadCtl(IO)"); goto fail; }
#endif

    pci_ba_t ba[6];
    int_t nba = 6;
    err = pci_device_read_ba(d->hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);
    if (err != PCI_ERR_OK) { fprintf(stderr, "ctu: read_ba: %s\n", pci_strerror(err)); goto fail; }
    for (int i = 0; i < nba; i++) {
        if (ba[i].bar_num != CTU_CORE_BAR || ba[i].type != pci_asType_e_MEM) continue;
        void *p = mmap_device_memory(NULL, ba[i].size, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, ba[i].addr);
        if (p == MAP_FAILED) { perror("ctu: mmap BAR1"); goto fail; }
        d->bar1 = p;
        d->bar1_size = ba[i].size;
        d->bar1_phys = ba[i].addr;
    }
    if (d->bar1 == NULL) { fprintf(stderr, "ctu: BAR1 not found\n"); goto fail; }

    for (unsigned c = 0; c < CTU_MAX_CORES && (c + 1) * CTU_CORE_STRIDE <= d->bar1_size; c++) {
        volatile uint8_t *core = d->bar1 + c * CTU_CORE_STRIDE;
        if ((ctu_rd(core, CTU_DEVICE_ID) & 0xFFFF) != CTU_ID_MAGIC) break;
        d->core[d->ncores++] = core;
    }

    pci_irq_t irq[2];
    int_t nirq = 2;
    if (pci_device_read_irq(d->hdl, &nirq, irq) == PCI_ERR_OK && nirq > 0) d->irq = (int)irq[0];
    if (d->ncores > 0) return 0;
    fprintf(stderr, "ctu: no CTU CAN FD core answered in BAR1\n");

fail:
    ctu_close(d);
    return -1;
}


void ctu_close(struct ctu_dev *d)
{
    if (d->bar1) munmap_device_memory((void *)d->bar1, d->bar1_size);
    if (d->hdl) pci_device_detach(d->hdl);
    memset(d, 0, sizeof(*d));
    d->irq = -1;
}

int ctu_reset(volatile uint8_t *core)
{
    ctu_wr(core, CTU_MODE, CTU_MODE_RST);
    /* The core clears RST itself when the reset is done. */
    int i;
    for (i = 0; i < 1000 && (ctu_rd(core, CTU_MODE) & CTU_MODE_RST); i++) {}
    if (ctu_rd(core, CTU_MODE) & CTU_MODE_RST) return -1;
    /* TX_PRIORITY is 0 at power-on and RST does not change it. In QEMU 8.2.2's model a
     * READY buffer whose priority is 0 is never sent (checked on the VM; newer upstream
     * QEMU changed the pick loop). Give all four buffers the same non-zero priority. With
     * equal priorities the lowest-numbered READY buffer goes first, so callers that keep
     * more than one frame in flight must not rely on send order (see ctu_send). */
    ctu_wr(core, CTU_TX_PRIORITY, 0x1111u);
    return 0;
}

void ctu_enable(volatile uint8_t *core, bool fd)
{
    ctu_wr(core, CTU_MODE, (fd ? CTU_MODE_FDE : 0) | CTU_SET_ENA);
}

unsigned ctu_rx_pending(volatile uint8_t *core)
{
    return CTU_RXS_FRC(ctu_rd(core, CTU_RX_STATUS));
}

int ctu_fill(volatile uint8_t *core, int buf, const struct ctu_frame *f)
{
    if (!(ctu_rd(core, CTU_MODE) & CTU_SET_ENA)) return -1;
    if (CTU_TXS_STATE(ctu_rd(core, CTU_TX_STATUS), buf) != CTU_TXS_ETY) return -1;
    uint8_t dlc = ctu_len_to_dlc(f->len);
    uint8_t len = ctu_dlc_to_len(dlc);
    if (!f->fdf && len > 8) { dlc = 8; len = 8; }
    unsigned words = (len + 3u) / 4u;

    uint32_t ff = dlc | (f->ide ? CTU_FF_IDE : 0) | (f->fdf ? CTU_FF_FDF : 0)
                | (f->fdf && f->brs ? CTU_FF_BRS : 0) | (!f->fdf && f->rtr ? CTU_FF_RTR : 0)
                | ((3u + words) << 11);
    uint32_t id = f->ide ? (f->id & CTU_ID_EXT_MASK) : ((f->id & 0x7FFu) << CTU_ID_BASE_SHIFT);

    volatile uint8_t *tb = core + CTU_TXTB(buf);
    ctu_wr(tb, CTU_FRM_FORMAT, ff);
    ctu_wr(tb, CTU_FRM_ID, id);
    ctu_wr(tb, CTU_FRM_TS_L, 0);
    ctu_wr(tb, CTU_FRM_TS_U, 0);
    for (unsigned w = 0; w < words; w++) {
        uint32_t v = 0;
        /* Bytes past f->len (FD padding up to the next valid length) are sent as 0. */
        for (unsigned b = 0; b < 4 && w * 4 + b < len && w * 4 + b < f->len; b++)
            v |= (uint32_t)f->data[w * 4 + b] << (8 * b);
        ctu_wr(tb, CTU_FRM_DATA + 4 * w, v);
    }
    return 0;
}

int ctu_send(volatile uint8_t *core, const struct ctu_frame *f)
{
    /* The core silently ignores TX_COMMAND while disabled, so say so instead of "sent". */
    if (!(ctu_rd(core, CTU_MODE) & CTU_SET_ENA)) return -1;
    uint32_t st = ctu_rd(core, CTU_TX_STATUS);
    int buf = -1;
    for (int n = 0; n < CTU_TXTB_COUNT && buf < 0; n++) {
        unsigned s = CTU_TXS_STATE(st, n);
        if (s == CTU_TXS_TOK || s == CTU_TXS_ERR || s == CTU_TXS_ABT) {
            ctu_wr(core, CTU_TX_COMMAND, CTU_TXC_TXCE | CTU_TXC_TXB(n));   /* hand it back to "empty" */
            s = CTU_TXS_STATE(ctu_rd(core, CTU_TX_STATUS), n);
        }
        if (s == CTU_TXS_ETY) buf = n;
    }
    if (buf < 0) return -1;

    ctu_fill(core, buf, f);
    ctu_wr(core, CTU_TX_COMMAND, CTU_TXC_TXCR | CTU_TXC_TXB(buf));
    return 0;
}

int ctu_recv(volatile uint8_t *core, struct ctu_frame *f)
{
    if (ctu_rx_pending(core) == 0) return 0;
    uint32_t ff = ctu_rd(core, CTU_RX_DATA);
    unsigned rw = CTU_FF_RWCNT(ff);          /* words still to read for this frame */
    uint32_t id = rw > 0 ? ctu_rd(core, CTU_RX_DATA) : 0;
    if (rw > 1) (void)ctu_rd(core, CTU_RX_DATA);   /* timestamp low */
    if (rw > 2) (void)ctu_rd(core, CTU_RX_DATA);   /* timestamp high */

    memset(f, 0, sizeof(*f));
    f->ide = (ff & CTU_FF_IDE) != 0;
    f->fdf = (ff & CTU_FF_FDF) != 0;
    f->brs = (ff & CTU_FF_BRS) != 0;
    f->rtr = (ff & CTU_FF_RTR) != 0;
    f->id  = f->ide ? (id & CTU_ID_EXT_MASK) : ((id >> CTU_ID_BASE_SHIFT) & 0x7FFu);
    f->len = ctu_dlc_to_len(CTU_FF_DLC(ff));
    if (!f->fdf && f->len > 8) f->len = 8;   /* classic DLC 9..15 still means 8 bytes */

    for (unsigned w = 0; w + 3 < rw; w++) {
        uint32_t v = ctu_rd(core, CTU_RX_DATA);
        for (unsigned b = 0; b < 4; b++)
            if (w * 4 + b < sizeof(f->data)) f->data[w * 4 + b] = (uint8_t)(v >> (8 * b));
    }
    return 1;
}
