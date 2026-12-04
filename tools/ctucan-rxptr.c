/*
 * ctucan-rxptr: one-off probe of RX_POINTERS and RX_MEM_INFO behaviour (units, wrap),
 * and of two processes attaching the card SHARED. Facts feed docs/DESIGN.md.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "ctucan_regs.h"
#include "ctucan_hw.h"

int main(void)
{
    struct ctu_dev d, d2;
    if (ctu_open_flags(&d, (pci_attachFlags_e_OWNER | pci_attachFlags_e_MULTI)) != 0 || d.ncores < 2) { printf("FAIL open\n"); return 1; }
    int second = ctu_open_flags(&d2, (pci_attachFlags_e_OWNER | pci_attachFlags_e_MULTI));
    printf("second SHARED attach in same process: %s\n", second == 0 ? "ok" : "failed");
    if (second == 0) ctu_close(&d2);
    volatile uint8_t *tx = d.core[0], *rx = d.core[1];
    for (int c = 0; c < 2; c++) { ctu_reset(d.core[c]); ctu_enable(d.core[c], true); }
    printf("empty: ptrs=%08x mem=%08x\n", ctu_rd(rx, CTU_RX_POINTERS), ctu_rd(rx, CTU_RX_MEM_INFO));
    struct ctu_frame f = {0}; f.fdf = 1; f.len = 64; f.id = 0x123;
    ctu_send(tx, &f);
    printf("1 frame: ptrs=%08x mem=%08x rxs=%08x\n", ctu_rd(rx, CTU_RX_POINTERS), ctu_rd(rx, CTU_RX_MEM_INFO), ctu_rd(rx, CTU_RX_STATUS));
    for (int w = 0; w < 3; w++) {
        (void)ctu_rd(rx, CTU_RX_DATA);
        printf("after %d word(s): ptrs=%08x mem=%08x rxs=%08x\n", w + 1, ctu_rd(rx, CTU_RX_POINTERS), ctu_rd(rx, CTU_RX_MEM_INFO), ctu_rd(rx, CTU_RX_STATUS));
    }
    /* fill and wrap: send/receive 200 frames, watch pointer max */
    unsigned maxp = 0; struct ctu_frame g;
    while (ctu_recv(rx, &g)) {}
    /* partial frame left from above is consumed by ctu_recv misaligned; flush instead */
    ctu_wr(rx, CTU_COMMAND, CTU_CMD_RRB);
    for (int i = 0; i < 400; i++) {
        ctu_send(tx, &f);
        unsigned p = ctu_rd(rx, CTU_RX_POINTERS);
        if ((p & 0xFFFF) > maxp) maxp = p & 0xFFFF;
        if ((p >> 16) > maxp) maxp = p >> 16;
        ctu_recv(rx, &g);
    }
    printf("max pointer field seen over 400 FD-64 frames: %u (0x%x)\n", maxp, maxp);
    ctu_close(&d);
    return 0;
}
