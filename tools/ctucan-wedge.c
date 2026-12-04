/*
 * ctucan-wedge: fault injector for the escalation-ladder test (scripts/wedge.sh). Writes a CTU CAN FD
 * core's TX_PRIORITY register to 0. In QEMU 8.2.2's model a READY TX buffer whose priority is 0 is
 * never sent (src/ctucan_hw.c, ctu_reset), so the next frame the driver commits stays READY forever:
 * a wedged transmitter, the controller-side fault that a process restart cannot fix (the register
 * keeps its value; only re-initialising the controller does).
 *   ctucan-wedge [-c core]            write 0 once (a one-shot wedge: a reset clears it)
 *   ctucan-wedge [-c core] -p ms      keep writing 0 every millisecond for ms ms (0 = until killed):
 *                                     a persistent fault that resets cannot clear
 *   ctucan-wedge [-c core] -r         restore 0x1111 (the value ctu_reset sets)
 * Needs root (PCI attach). SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>
#include "ctucan_hw.h"
#include "ctucan_regs.h"

static unsigned long long ms_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
}

int main(int argc, char **argv)
{
    int core = 0, opt, restore = 0; long persist = -1;
    while ((opt = getopt(argc, argv, "c:p:r")) != -1) {
        if (opt == 'c') core = atoi(optarg);
        else if (opt == 'p') persist = atol(optarg);
        else if (opt == 'r') restore = 1;
        else { fprintf(stderr, "usage: %s [-c core] [-p ms | -r]\n", argv[0]); return 2; }
    }
    struct ctu_dev d;
    if (ctu_open_flags(&d, pci_attachFlags_e_OWNER | pci_attachFlags_e_MULTI) != 0 || core >= d.ncores) {
        fprintf(stderr, "ctucan-wedge: no CTU core %d\n", core);
        return 1;
    }
    volatile uint8_t *c = d.core[core];
    uint32_t before = ctu_rd(c, CTU_TX_PRIORITY);
    uint32_t v = restore ? 0x1111u : 0u;
    ctu_wr(c, CTU_TX_PRIORITY, v);
    printf("ctucan-wedge: core %d TX_PRIORITY 0x%x -> 0x%x (TX_STATUS 0x%x)%s\n", core, before, ctu_rd(c, CTU_TX_PRIORITY),
           ctu_rd(c, CTU_TX_STATUS), restore ? " restored" : persist >= 0 ? " persistent" : " one-shot");
    fflush(stdout);
    if (!restore && persist >= 0) {
        unsigned long long t0 = ms_now(), rewrites = 0;
        while (persist == 0 || ms_now() - t0 < (unsigned long long)persist) {
            if (ctu_rd(c, CTU_TX_PRIORITY) != 0) { ctu_wr(c, CTU_TX_PRIORITY, 0); rewrites++; }
            usleep(1000);
        }
        printf("ctucan-wedge: persistent wedge ended after %llu ms, %llu rewrite(s) after resets\n", ms_now() - t0, rewrites);
    }
    ctu_close(&d);
    return 0;
}
