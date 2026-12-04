/*
 * ctucan-diag: step through reset / enable / one send on core0 and dump registers after
 * each step, to see how the (emulated) core reacts. sudo ./ctucan-diag
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include "ctucan_regs.h"
#include "ctucan_hw.h"

static void dump(struct ctu_dev *d, const char *what)
{
    printf("-- %s\n", what);
    for (int c = 0; c < d->ncores; c++) {
        volatile uint8_t *k = d->core[c];
        printf("  core%d MODE=%08x STATUS=%08x INT_STAT=%08x TX_STATUS=%08x RX_STATUS=%08x RX_FR=%u TX_FR=%u\n", c,
               ctu_rd(k, CTU_MODE), ctu_rd(k, CTU_STATUS), ctu_rd(k, CTU_INT_STAT), ctu_rd(k, CTU_TX_STATUS),
               ctu_rd(k, CTU_RX_STATUS), ctu_rd(k, CTU_RX_FR_CTR), ctu_rd(k, CTU_TX_FR_CTR));
    }
}

int main(void)
{
    struct ctu_dev d;
    if (ctu_open(&d) != 0) return 1;
    dump(&d, "after open");
    for (int c = 0; c < d.ncores; c++) ctu_reset(d.core[c]);
    dump(&d, "after reset");
    for (int c = 0; c < d.ncores; c++) ctu_enable(d.core[c], true);
    dump(&d, "after 32-bit enable (MODE word = FDE|ENA)");
    struct ctu_frame f = { .id = 0x123, .len = 8, .data = {1, 2, 3, 4, 5, 6, 7, 8} };
    printf("send rc=%d\n", ctu_send(d.core[0], &f));
    dump(&d, "after send on core0");
    struct ctu_frame g = {0};
    int got = ctu_recv(d.core[1], &g);
    printf("core1 recv=%d id=%x len=%u d0=%u\n", got, g.id, g.len, got ? g.data[0] : 0);
    ctu_close(&d);
    return 0;
}
