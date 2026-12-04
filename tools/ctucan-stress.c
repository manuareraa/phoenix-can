/*
 * ctucan-stress: adversarial tests for the CTU CAN FD hw layer. Each test prints PASS/FAIL.
 *   sudo ./ctucan-stress
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <sys/neutrino.h>
#include "ctucan_regs.h"
#include "ctucan_hw.h"

static struct ctu_dev d;
static int fails;
#define A d.core[0]
#define B d.core[1]

static void result(const char *name, int ok, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#include <stdarg.h>
static void result(const char *name, int ok, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    printf("%s  %-28s ", ok ? "PASS" : "FAIL", name);
    vprintf(fmt, ap); printf("\n");
    va_end(ap);
    if (!ok) fails++;
}

static void fresh(void)
{
    for (int c = 0; c < 2; c++) {
        ctu_reset(d.core[c]);
        ctu_wr(d.core[c], CTU_INT_ENA_CLR, CTU_INT_ALL);
        ctu_wr(d.core[c], CTU_INT_STAT, CTU_INT_ALL);
        ctu_enable(d.core[c], true);
    }
}

static void fill(struct ctu_frame *f, uint32_t id, int ide, int fdf, int len, unsigned seed)
{
    memset(f, 0, sizeof(*f));
    f->id = id; f->ide = ide; f->fdf = fdf; f->brs = fdf; f->len = (uint8_t)len;
    for (int b = 0; b < len; b++) f->data[b] = (uint8_t)(seed * 13u + (unsigned)b);
}

static int eq(const struct ctu_frame *a, const struct ctu_frame *b)
{
    return a->id == b->id && a->ide == b->ide && a->fdf == b->fdf && a->brs == b->brs &&
           a->rtr == b->rtr && a->len == b->len && memcmp(a->data, b->data, a->len) == 0;
}

int main(void)
{
    if (ctu_open(&d) != 0 || d.ncores < 2) { printf("FAIL: open\n"); return 1; }
    struct ctu_frame f, g;

    /* 1. Checker can fail: a corrupted copy must not compare equal. */
    fill(&f, 0x123, 0, 1, 64, 1); g = f; g.data[63] ^= 1;
    int e1 = eq(&f, &g); g = f; g.id ^= 1; int e2 = eq(&f, &g);
    result("checker-detects-corruption", !e1 && !e2, "byte flip eq=%d, id flip eq=%d", e1, e2);

    /* 2. Receiver disabled: frame must NOT arrive (proves the test can see loss). */
    fresh(); ctu_wr(B, CTU_MODE, CTU_MODE_FDE);   /* ENA off on B */
    fill(&f, 0x55, 0, 0, 8, 2); ctu_send(A, &f);
    int got = ctu_recv(B, &g);
    result("rx-disabled-drops", got == 0, "got=%d", got);

    /* 3. ID edge cases. */
    fresh();
    uint32_t ids[][2] = {{0, 0}, {0x7FF, 0}, {0x400, 0}, {0, 1}, {0x1FFFFFFF, 1}, {0x00040000, 1}, {0x3FFFF, 1}};
    int ok3 = 1;
    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        fill(&f, ids[i][0], (int)ids[i][1], 0, 3, i); ctu_send(A, &f);
        if (!ctu_recv(B, &g) || !eq(&f, &g)) { ok3 = 0; printf("   id %x ide %u -> got id %x ide %d\n", ids[i][0], ids[i][1], g.id, g.ide); }
    }
    result("id-edges", ok3, "11-bit 0/0x7FF/0x400, 29-bit 0/0x1FFFFFFF/0x40000/0x3FFFF");

    /* 4. Every DLC length, classic and FD. */
    int ok4 = 1;
    static const uint8_t lens[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64};
    for (unsigned i = 0; i < sizeof(lens); i++)
        for (int fd = 0; fd < 2; fd++) {
            if (!fd && lens[i] > 8) continue;
            fill(&f, 0x200 + i, 0, fd, lens[i], i); ctu_send(A, &f);
            if (!ctu_recv(B, &g) || !eq(&f, &g)) { ok4 = 0; printf("   len %u fd %d -> got len %u\n", lens[i], fd, g.len); }
        }
    result("all-dlc-lengths", ok4, "0..8 classic, 0..64 FD");

    /* 5. Odd lengths round up to the next DLC (e.g. 13 -> 16), padding zero. */
    fill(&f, 0x300, 0, 1, 13, 5); ctu_send(A, &f);
    got = ctu_recv(B, &g);
    result("fd-len-13-rounds-to-16", got && g.len == 16 && memcmp(f.data, g.data, 13) == 0,
           "got=%d len=%u", got, g.len);

    /* 6. Classic frame asked for 12 bytes is clamped to 8. */
    fill(&f, 0x301, 0, 0, 12, 6); ctu_send(A, &f);
    got = ctu_recv(B, &g);
    result("classic-len-clamped-to-8", got && g.len == 8 && !g.fdf, "got=%d len=%u fdf=%d", got, g.len, g.fdf);

    /* 7. Remote (RTR) frame. */
    fill(&f, 0x0AB, 0, 0, 4, 7); f.rtr = true; memset(f.data, 0, sizeof(f.data)); ctu_send(A, &f);
    got = ctu_recv(B, &g);
    result("rtr-frame", got && g.rtr && g.id == 0xAB && g.len == 4 && ctu_rx_pending(B) == 0,
           "got=%d rtr=%d id=%x len=%u leftover=%u", got, g.rtr, g.id, g.len, ctu_rx_pending(B));

    /* 8. Queue depth + order: 100 frames sent before any read. */
    fresh();
    for (unsigned i = 0; i < 100; i++) { fill(&f, i, 0, 0, 8, i); ctu_send(A, &f); }
    unsigned pend = ctu_rx_pending(B), inorder = 0;
    for (unsigned i = 0; i < 100; i++) { fill(&f, i, 0, 0, 8, i); if (ctu_recv(B, &g) && eq(&f, &g)) inorder++; }
    result("fifo-100-in-order", pend == 100 && inorder == 100 && ctu_rx_pending(B) == 0,
           "pending=%u in-order=%u", pend, inorder);

    /* 9. Overflow: 64-byte FD frames until the 8 KiB FIFO is full. Expect DOR + DOI, the
     *    frames that fit intact, and recovery after CDO + RRB. */
    fresh();
    unsigned sent = 0;
    for (unsigned i = 0; i < 150; i++) { fill(&f, i, 0, 1, 64, i); if (ctu_send(A, &f) == 0) sent++; }
    uint32_t st = ctu_rd(B, CTU_STATUS), is = ctu_rd(B, CTU_INT_STAT);
    unsigned kept = ctu_rx_pending(B), intact = 0;
    for (unsigned i = 0; i < kept; i++) { fill(&f, i, 0, 1, 64, i); if (ctu_recv(B, &g) && eq(&f, &g)) intact++; }
    result("overflow-flags", (st & CTU_ST_DOR) && (is & CTU_INT_DOI), "STATUS=%08x INT_STAT=%08x", st, is);
    result("overflow-kept-intact", kept > 0 && intact == kept, "sent=%u kept=%u intact=%u", sent, kept, intact);
    ctu_wr(B, CTU_COMMAND, CTU_CMD_CDO | CTU_CMD_RRB);
    ctu_wr(B, CTU_INT_STAT, CTU_INT_ALL);
    fill(&f, 0x77, 0, 0, 8, 9); ctu_send(A, &f);
    got = ctu_recv(B, &g);
    result("overflow-recovery", got && eq(&f, &g) && !(ctu_rd(B, CTU_STATUS) & CTU_ST_DOR),
           "got=%d STATUS=%08x", got, ctu_rd(B, CTU_STATUS));

    /* 10. Reset of receiver drops pending frames. */
    fresh();
    for (unsigned i = 0; i < 5; i++) { fill(&f, i, 0, 0, 8, i); ctu_send(A, &f); }
    ctu_reset(B); ctu_enable(B, true);
    result("reset-clears-rx", ctu_rx_pending(B) == 0, "pending after reset=%u", ctu_rx_pending(B));

    /* 11. Sending while the core is disabled is refused (the model would silently drop it). */
    fresh(); ctu_wr(A, CTU_MODE, CTU_MODE_FDE);   /* ENA off */
    fill(&f, 0x10, 0, 0, 1, 1);
    int rc = ctu_send(A, &f);
    result("send-refused-when-disabled", rc == -1 && CTU_TXS_STATE(ctu_rd(A, CTU_TX_STATUS), 0) == CTU_TXS_ETY && !ctu_recv(B, &g),
           "rc=%d TX_STATUS=%08x", rc, ctu_rd(A, CTU_TX_STATUS));

    /* 11b. FD padding: len 10 goes out as 12; the two pad bytes must be 0, not caller memory. */
    fresh();
    fill(&f, 0x31, 0, 1, 10, 3); f.data[10] = 0xEE; f.data[11] = 0xEE;
    ctu_send(A, &f); got = ctu_recv(B, &g);
    result("fd-padding-is-zero", got && g.len == 12 && g.data[10] == 0 && g.data[11] == 0 && memcmp(f.data, g.data, 10) == 0,
           "got=%d len=%u pad=%02x %02x", got, g.len, g.data[10], g.data[11]);

    /* 11c. A classic frame with DLC 12 (legal on the wire, means 8 bytes) must read back as len 8.
     * Written straight into TX buffer 0, because ctu_send itself never produces one. */
    fresh();
    {
        volatile uint8_t *tb = A + CTU_TXTB(0);
        ctu_wr(tb, CTU_FRM_FORMAT, 12u | ((3u + 2u) << 11));
        ctu_wr(tb, CTU_FRM_ID, 0x55u << CTU_ID_BASE_SHIFT);
        ctu_wr(tb, CTU_FRM_TS_L, 0); ctu_wr(tb, CTU_FRM_TS_U, 0);
        ctu_wr(tb, CTU_FRM_DATA, 0x04030201u); ctu_wr(tb, CTU_FRM_DATA + 4, 0x08070605u);
        ctu_wr(A, CTU_TX_COMMAND, CTU_TXC_TXCR | CTU_TXC_TXB(0));
        got = ctu_recv(B, &g);
        result("classic-dlc12-reads-len8", got && !g.fdf && g.len == 8 && g.data[7] == 8, "got=%d len=%u", got, g.len);
    }

    /* 11d. QEMU 8.2.2 quirk the reset code works around: priority 0 is never sent,
     * and RST leaves TX_PRIORITY alone. */
    fresh(); ctu_wr(A, CTU_TX_PRIORITY, 0);
    fill(&f, 0x66, 0, 0, 2, 4); ctu_send(A, &f);
    unsigned st0 = CTU_TXS_STATE(ctu_rd(A, CTU_TX_STATUS), 0); got = ctu_recv(B, &g);
    ctu_wr(A, CTU_TX_PRIORITY, 0x4321); ctu_wr(A, CTU_MODE, CTU_MODE_RST);
    uint32_t pr = ctu_rd(A, CTU_TX_PRIORITY);
    printf("INFO  qemu-prio0                   buffer state=%u (1=stuck READY) delivered=%d; TX_PRIORITY after RST=%04x\n", st0, got, pr);

    /* 12. Interrupts: no frame -> no IRQ (timeout); RXI masked -> no IRQ; frame -> IRQ. */
    fresh();
    struct sigevent ev; SIGEV_INTR_INIT(&ev);
    int iid = InterruptAttachEvent(d.irq, &ev, _NTO_INTR_FLAGS_TRK_MSK);
    if (iid == -1) { result("irq-attach", 0, "%s", strerror(errno)); }
    else {
        uint64_t to;
        ctu_wr(B, CTU_INT_ENA_SET, CTU_INT_RXI);
        to = 50000000; TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_INTR, NULL, &to, NULL);
        int w = InterruptWait(0, NULL); int er = errno;
        result("irq-none-without-frame", w == -1 && er == ETIMEDOUT, "wait=%d errno=%d", w, er);
        if (w != -1) InterruptUnmask(d.irq, iid);

        ctu_wr(B, CTU_INT_MASK_SET, CTU_INT_RXI);
        fill(&f, 0x88, 0, 0, 2, 1); ctu_send(A, &f);
        to = 50000000; TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_INTR, NULL, &to, NULL);
        w = InterruptWait(0, NULL); er = errno;
        result("irq-none-when-masked", w == -1 && er == ETIMEDOUT && ctu_recv(B, &g) == 1,
               "wait=%d errno=%d INT_STAT=%08x", w, er, ctu_rd(B, CTU_INT_STAT));
        if (w != -1) { ctu_wr(B, CTU_INT_STAT, CTU_INT_ALL); InterruptUnmask(d.irq, iid); }
        ctu_wr(B, CTU_INT_MASK_CLR, CTU_INT_ALL);

        fill(&f, 0x99, 0, 0, 2, 1); ctu_send(A, &f);
        to = 50000000; TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_INTR, NULL, &to, NULL);
        w = InterruptWait(0, NULL);
        uint32_t s2 = ctu_rd(B, CTU_INT_STAT);
        ctu_wr(B, CTU_INT_STAT, s2);
        got = ctu_recv(B, &g);
        uint32_t s3 = ctu_rd(B, CTU_INT_STAT);
        result("irq-on-frame-and-ack", w != -1 && (s2 & CTU_INT_RXI) && got && !(s3 & CTU_INT_RXI),
               "wait=%d INT_STAT before=%08x after=%08x", w, s2, s3);
        if (w != -1) InterruptUnmask(d.irq, iid);

        /* After ack + unmask, the level line must be low: next wait times out. */
        to = 50000000; TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_INTR, NULL, &to, NULL);
        w = InterruptWait(0, NULL); er = errno;
        result("irq-line-low-after-ack", w == -1 && er == ETIMEDOUT, "wait=%d errno=%d", w, er);
        if (w != -1) InterruptUnmask(d.irq, iid);
        ctu_wr(B, CTU_INT_ENA_CLR, CTU_INT_ALL);
        InterruptDetach(iid);
    }

    ctu_close(&d);
    printf("%s: %d failing test(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
