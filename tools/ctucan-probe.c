/*
 * ctucan-probe: find the CTU CAN FD PCI card (QEMU ctucan_pci), map its BARs and
 * read identification registers. First proof that QNX 8.0 can talk to the chip.
 * Run as root (needs I/O privity): sudo ./ctucan-probe
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <pci/pci.h>

#define CTU_VID          0x1760u
#define CTU_DID          0xff00u
#define CTU_CORE_STRIDE  0x4000u   /* cores sit at BAR1 + n * 0x4000 */
#define CTU_ID_MAGIC     0xCAFDu   /* DEVICE_ID[15:0] of every CTU CAN FD core */

/* CTU CAN FD core register offsets (CTU datasheet / register map) */
#define REG_DEVICE_ID    0x00      /* [15:0] 0xCAFD, [23:16] minor, [31:24] major */
#define REG_MODE         0x04      /* [15:0] MODE, [31:16] SETTINGS */
#define REG_STATUS       0x08

static inline uint32_t rd32(volatile uint8_t *base, unsigned off)
{
    return *(volatile uint32_t *)(base + off);
}

int main(void)
{
    printf("ctucan-probe: looking for PCI %04x:%04x\n", CTU_VID, CTU_DID);
    pci_bdf_t bdf = pci_device_find(0, CTU_VID, CTU_DID, PCI_CCODE_ANY);
    if (bdf == PCI_BDF_NONE) {
        printf("FAIL: device not found (is QEMU started with -device ctucan_pci?)\n");
        return 1;
    }
    printf("found at B%u:D%u:F%u\n", PCI_BUS(bdf), PCI_DEV(bdf), PCI_FUNC(bdf));

    pci_err_t err;
    pci_devhdl_t hdl = pci_device_attach(bdf, pci_attachFlags_e_OWNER, &err);
    if (hdl == NULL) {
        printf("FAIL: pci_device_attach: %s\n", pci_strerror(err));
        return 1;
    }

    if (ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)(uintptr_t)_NTO_IO_LEVEL_1) == -1) {
        perror("FAIL: ThreadCtl(_NTO_TCTL_IO) (run as root)");
        return 1;
    }

    pci_ba_t ba[6];
    int_t nba = 6;
    err = pci_device_read_ba(hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);
    if (err != PCI_ERR_OK) {
        printf("FAIL: pci_device_read_ba: %s\n", pci_strerror(err));
        return 1;
    }
    printf("%d address spaces\n", (int)nba);

    volatile uint8_t *bar[6] = {0};
    for (int i = 0; i < nba; i++) {
        printf("  BAR%d addr=0x%" PRIx64 " size=0x%" PRIx64 " %s\n", (int)ba[i].bar_num,
               (uint64_t)ba[i].addr, ba[i].size, ba[i].type == pci_asType_e_MEM ? "MEM" : "IO");
        if (ba[i].type != pci_asType_e_MEM || ba[i].bar_num < 0 || ba[i].bar_num > 5) continue;
        void *p = mmap_device_memory(NULL, ba[i].size, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, ba[i].addr);
        if (p == MAP_FAILED) { perror("  mmap_device_memory"); continue; }
        bar[ba[i].bar_num] = p;
    }

    int cores_ok = 0;
    if (bar[0]) printf("BAR0[0x0000] (PCI bridge id) = 0x%08x\n", rd32(bar[0], 0x0));
    if (bar[1]) {
        for (unsigned c = 0; c < 2; c++) {
            volatile uint8_t *core = bar[1] + c * CTU_CORE_STRIDE;
            uint32_t id = rd32(core, REG_DEVICE_ID);
            printf("core %u: DEVICE_ID=0x%08x (magic %s, version %u.%u) MODE=0x%08x STATUS=0x%08x\n",
                   c, id, (id & 0xffff) == CTU_ID_MAGIC ? "OK" : "BAD",
                   (id >> 24) & 0xff, (id >> 16) & 0xff,
                   rd32(core, REG_MODE), rd32(core, REG_STATUS));
            if ((id & 0xffff) == CTU_ID_MAGIC) cores_ok++;
        }
    }

    pci_irq_t irq[4];
    int_t nirq = 4;
    err = pci_device_read_irq(hdl, &nirq, irq);
    if (err == PCI_ERR_OK) {
        printf("%d IRQ(s):", (int)nirq);
        for (int i = 0; i < nirq; i++) printf(" %d", (int)irq[i]);
        printf("\n");
    } else {
        printf("pci_device_read_irq: %s\n", pci_strerror(err));
    }

    pci_device_detach(hdl);
    printf("%s: %d CTU CAN FD core(s) answered\n", cores_ok ? "PASS" : "FAIL", cores_ok);
    return cores_ok ? 0 : 1;
}
