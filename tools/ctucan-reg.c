/*
 * ctucan-reg: read or write 32-bit registers of one CTU core through the PCI mapping, for tests
 * and bring-up (scripts/driver-gaps.sh). It attaches without OWNER, with MULTI, so it can run next to
 * a serving back end. It writes whatever it is told: use it on the QEMU test VM.
 *   ctucan-reg [-c core] r <off>            print the register
 *   ctucan-reg [-c core] w <off> <value>    write it (then print it back)
 *   ctucan-reg [-c core] s <off> <set> [clr] read, set bits, clear bits, write, print
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "ctucan_regs.h"
#include "ctucan_hw.h"

int main(int argc, char **argv)
{
    int opt, core = 0;
    while ((opt = getopt(argc, argv, "c:")) != -1) if (opt == 'c') core = atoi(optarg);
    if (argc - optind < 2) { fprintf(stderr, "usage: %s [-c core] r off | w off val | s off set [clr]\n", argv[0]); return 2; }
    struct ctu_dev d;
    if (ctu_open_flags(&d, pci_attachFlags_e_MULTI | pci_attachFlags_e_OWNER) != 0 || core >= d.ncores) { fprintf(stderr, "ctucan-reg: no core %d\n", core); return 1; }
    const char *c = argv[optind];
    unsigned off = (unsigned)strtoul(argv[optind + 1], NULL, 0);
    volatile uint8_t *k = d.core[core];
    if (c[0] == 'w') ctu_wr(k, off, (uint32_t)strtoul(argv[optind + 2], NULL, 0));
    else if (c[0] == 's') {
        uint32_t v = ctu_rd(k, off) | (uint32_t)strtoul(argv[optind + 2], NULL, 0);
        if (argc - optind > 3) v &= ~(uint32_t)strtoul(argv[optind + 3], NULL, 0);
        ctu_wr(k, off, v);
    }
    printf("core%d [0x%02x] = 0x%08x\n", core, off, ctu_rd(k, off));
    ctu_close(&d);
    return 0;
}
