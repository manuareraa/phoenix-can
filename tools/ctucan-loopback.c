/*
 * ctucan-loopback: send frames from one CTU CAN FD core to the other over the shared
 * (emulated) CAN bus and check every byte comes back. Both directions, classic and FD
 * frames, 11- and 29-bit IDs.
 *
 *   sudo ./ctucan-loopback [-n frames] [-i]
 *     -n N   frames per direction (default 1000)
 *     -i     interrupt mode: wait for the RX interrupt (InterruptAttachEvent +
 *            InterruptWait) instead of polling, and report send->wake latency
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

static const uint8_t fd_lens[] = {0, 1, 8, 12, 16, 20, 24, 32, 48, 64};

static void make_frame(struct ctu_frame *f, unsigned i)
{
    memset(f, 0, sizeof(*f));
    f->fdf = (i % 2) == 1;
    f->brs = f->fdf && (i % 4) == 1;
    f->ide = (i % 3) == 0;
    f->id  = f->ide ? ((0x1234567u + i * 7919u) & CTU_ID_EXT_MASK) : ((0x100u + i) & 0x7FFu);
    f->len = f->fdf ? fd_lens[i % sizeof(fd_lens)] : (uint8_t)(i % 9);
    for (unsigned b = 0; b < f->len; b++) f->data[b] = (uint8_t)(i * 31u + b * 7u);
}

static int same(const struct ctu_frame *a, const struct ctu_frame *b)
{
    return a->id == b->id && a->ide == b->ide && a->fdf == b->fdf && a->brs == b->brs &&
           a->len == b->len && memcmp(a->data, b->data, a->len) == 0;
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
        ctu_reset(d.core[c]);
        ctu_wr(d.core[c], CTU_INT_ENA_CLR, CTU_INT_ALL);
        ctu_wr(d.core[c], CTU_INT_STAT, CTU_INT_ALL);
        ctu_enable(d.core[c], true);
    }

    int iid = -1;
    if (use_irq) {
        if (d.irq < 0) { printf("FAIL: no IRQ number from PCI\n"); return 1; }
        struct sigevent ev;
        SIGEV_INTR_INIT(&ev);
        iid = InterruptAttachEvent(d.irq, &ev, _NTO_INTR_FLAGS_TRK_MSK);
        if (iid == -1) { printf("FAIL: InterruptAttachEvent(%d): %s\n", d.irq, strerror(errno)); return 1; }
    }

    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    unsigned total_ok = 0, total_bad = 0;

    for (int dir = 0; dir < 2; dir++) {
        volatile uint8_t *tx = d.core[dir], *rx = d.core[1 - dir];
        unsigned ok = 0, bad = 0, lost = 0;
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
                if (wait_irq(100000000) == -1) { lost++; continue; }   /* 100 ms */
                uint64_t dt = ClockCycles() - t0;
                lat_sum += dt; if (dt > lat_max) lat_max = dt;
                ctu_wr(rx, CTU_INT_STAT, ctu_rd(rx, CTU_INT_STAT));      /* ack in the core */
                got = ctu_recv(rx, &g);
                InterruptUnmask(d.irq, iid);
            } else {
                for (int spin = 0; spin < 100000 && !(got = ctu_recv(rx, &g)); spin++) {}
            }
            if (!got) { lost++; continue; }
            if (same(&f, &g)) ok++;
            else {
                bad++;
                if (bad <= 5) printf("  frame %u MISMATCH: sent id=%x len=%u fd=%d, got id=%x len=%u fd=%d\n",
                                     i, f.id, f.len, f.fdf, g.id, g.len, g.fdf);
            }
        }
        if (use_irq) ctu_wr(rx, CTU_INT_ENA_CLR, CTU_INT_ALL);

        printf("core%d -> core%d: %u ok, %u bad, %u lost (RX_FR_CTR +%u)\n", dir, 1 - dir, ok, bad, lost,
               ctu_rd(rx, CTU_RX_FR_CTR) - rxctr0);
        if (use_irq && ok + bad > 0)
            printf("  send->IRQ wake: mean %.1f us, max %.1f us\n",
                   1e6 * (double)lat_sum / (double)(ok + bad) / (double)cps, 1e6 * (double)lat_max / (double)cps);
        total_ok += ok;
        total_bad += bad + lost;
    }

    if (iid != -1) InterruptDetach(iid);
    ctu_close(&d);
    int pass = total_bad == 0 && total_ok == 2 * n;
    printf("%s: %u/%u frames round-tripped intact\n", pass ? "PASS" : "FAIL", total_ok, 2 * n);
    return pass ? 0 : 1;
}
