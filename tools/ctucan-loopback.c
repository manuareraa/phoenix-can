/*
 * ctucan-loopback: send frames from one CTU CAN FD core to the other over the shared
 * (emulated) CAN bus and check every byte comes back. Both directions, classic and FD
 * frames, 11- and 29-bit IDs.
 *
 *   sudo ./ctucan-loopback [-n frames] [-i]
 *     -n N   frames per direction (default 1000)
 *     -i     interrupt mode: wait for the RX interrupt (InterruptAttachEvent +
 *            InterruptWait) instead of polling. Also prints the send+wake round trip.
 *            In QEMU the frame and the interrupt arrive inside the sender's TX_COMMAND
 *            write, so that figure is the cost of ctu_send in a VM, not real IRQ latency.
 *
 * Needs QEMU: -object can-bus,id=cb0 -device ctucan_pci,canbus0=cb0,canbus1=cb0
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include "ctucan_regs.h"
#include "ctucan_hw.h"

/* Every valid FD length. */
static const uint8_t fd_lens[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64};

/* Small xorshift so the fields vary independently (no parity coupling between them). */
static uint32_t mix(uint32_t x) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x * 2654435761u; }

static void make_frame(struct ctu_frame *f, unsigned i)
{
    uint32_t r = mix(i + 1u), r2 = mix(r);
    memset(f, 0, sizeof(*f));
    f->fdf = (r & 1u) != 0;
    f->brs = f->fdf && (r & 2u) != 0;
    f->ide = (r & 4u) != 0;
    f->rtr = !f->fdf && (r & 0x38u) == 0;              /* about 1 in 16 classic frames */
    f->id  = f->ide ? (r2 & CTU_ID_EXT_MASK) : (r2 & 0x7FFu);  /* whole 29- and 11-bit ranges */
    f->len = f->fdf ? fd_lens[(r >> 8) % sizeof(fd_lens)] : (uint8_t)((r >> 8) % 9u);
    for (unsigned b = 0; b < f->len; b++) f->data[b] = (uint8_t)(mix(r2 + b) >> 7);
}

static int same(const struct ctu_frame *a, const struct ctu_frame *b)
{
    return a->id == b->id && a->ide == b->ide && a->fdf == b->fdf && a->brs == b->brs &&
           a->rtr == b->rtr && a->len == b->len && memcmp(a->data, b->data, a->len) == 0;
}

static int wait_irq(int64_t timeout_ns)
{
    uint64_t t = (uint64_t)timeout_ns;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_INTR, NULL, &t, NULL);
    return InterruptWait(0, NULL);
}

int main(int argc, char **argv)
{
    unsigned n = 1000;
    int use_irq = 0, opt;
    while ((opt = getopt(argc, argv, "n:i")) != -1) {
        if (opt == 'n') n = (unsigned)strtoul(optarg, NULL, 0);
        else if (opt == 'i') use_irq = 1;
        else { fprintf(stderr, "usage: %s [-n frames] [-i]\n", argv[0]); return 2; }
    }

    struct ctu_dev d;
    if (ctu_open(&d) != 0 || d.ncores < 2) { printf("FAIL: need 2 CTU CAN FD cores\n"); return 1; }
    printf("ctucan-loopback: %d cores, irq %d, %u frames per direction, %s mode\n",
           d.ncores, d.irq, n, use_irq ? "interrupt" : "polled");

    for (int c = 0; c < 2; c++) {
        if (ctu_reset(d.core[c]) != 0) { printf("FAIL: core%d stuck in reset\n", c); ctu_close(&d); return 1; }
        ctu_wr(d.core[c], CTU_INT_ENA_CLR, CTU_INT_ALL);
        ctu_wr(d.core[c], CTU_INT_STAT, CTU_INT_ALL);
        ctu_enable(d.core[c], true);
    }

    int iid = -1;
    if (use_irq) {
        if (d.irq < 0) { printf("FAIL: no IRQ number from PCI\n"); ctu_close(&d); return 1; }
        struct sigevent ev;
        SIGEV_INTR_INIT(&ev);
        iid = InterruptAttachEvent(d.irq, &ev, _NTO_INTR_FLAGS_TRK_MSK);
        if (iid == -1) { printf("FAIL: InterruptAttachEvent(%d): %s\n", d.irq, strerror(errno)); ctu_close(&d); return 1; }
    }

    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    unsigned total_ok = 0, total_bad = 0;

    for (int dir = 0; dir < 2; dir++) {
        volatile uint8_t *tx = d.core[dir], *rx = d.core[1 - dir];
        unsigned ok = 0, bad = 0, lost = 0, extra = 0, spurious = 0, nwake = 0;
        uint64_t lat_sum = 0, lat_max = 0;
        uint32_t rxctr0 = ctu_rd(rx, CTU_RX_FR_CTR);
        if (use_irq) ctu_wr(rx, CTU_INT_ENA_SET, CTU_INT_RXI);

        for (unsigned i = 0; i < n; i++) {
            struct ctu_frame f, g;
            make_frame(&f, i + (unsigned)dir * 100000u);
            uint64_t t0 = ClockCycles();
            if (ctu_send(tx, &f) != 0) { printf("  frame %u: no free TX buffer\n", i); bad++; continue; }

            int got = 0;
            if (use_irq) {
                /* The line is shared, so a wake must be backed by RXI in this core. Retry a few
                 * times on spurious wakes; on timeout still unmask, in case the kernel masked
                 * the line just as the timer fired (otherwise every later wait times out). */
                for (int tries = 0; tries < 4 && !got; tries++) {
                    if (wait_irq(100000000) == -1) { InterruptUnmask(d.irq, iid); break; }   /* 100 ms */
                    uint64_t dt = ClockCycles() - t0;
                    uint32_t is = ctu_rd(rx, CTU_INT_STAT);
                    ctu_wr(rx, CTU_INT_STAT, is);                         /* ack in the core */
                    if (is & CTU_INT_RXI) {
                        got = ctu_recv(rx, &g);
                        nwake++; lat_sum += dt; if (dt > lat_max) lat_max = dt;
                    } else spurious++;
                    InterruptUnmask(d.irq, iid);
                }
            } else {
                for (int spin = 0; spin < 100000 && !(got = ctu_recv(rx, &g)); spin++) {}
            }
            /* Drain: one frame was sent, so anything else in the FIFO is a stray. Reading it
             * now keeps a stray from shifting every later comparison by one. */
            struct ctu_frame junk;
            while (ctu_recv(rx, &junk)) extra++;
            if (!got) { lost++; continue; }
            if (same(&f, &g)) ok++;
            else {
                bad++;
                if (bad <= 5) printf("  frame %u MISMATCH: sent id=%x len=%u fd=%d, got id=%x len=%u fd=%d\n",
                                     i, f.id, f.len, f.fdf, g.id, g.len, g.fdf);
            }
        }
        if (use_irq) ctu_wr(rx, CTU_INT_ENA_CLR, CTU_INT_ALL);

        uint32_t rxctr = ctu_rd(rx, CTU_RX_FR_CTR) - rxctr0;
        unsigned self_rx = ctu_rx_pending(tx);                      /* a core must not hear itself */
        printf("core%d -> core%d: %u ok, %u bad, %u lost, %u stray, %u spurious wakes (RX_FR_CTR +%u, sender RX %u)\n",
               dir, 1 - dir, ok, bad, lost, extra, spurious, rxctr, self_rx);
        if (use_irq && nwake > 0)
            printf("  send+wake round trip (VM, synchronous model): mean %.1f us, max %.1f us over %u wakes\n",
                   1e6 * (double)lat_sum / (double)nwake / (double)cps, 1e6 * (double)lat_max / (double)cps, nwake);
        total_ok += ok;
        total_bad += bad + lost + extra + (rxctr != n) + (self_rx != 0);
    }

    if (iid != -1) InterruptDetach(iid);
    ctu_close(&d);
    int pass = total_bad == 0 && total_ok == 2 * n;
    printf("%s: %u/%u frames round-tripped intact\n", pass ? "PASS" : "FAIL", total_ok, 2 * n);
    return pass ? 0 : 1;
}
