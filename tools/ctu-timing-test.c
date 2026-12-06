/*
 * ctu-timing-test: host-side unit test of src/ctucan_timing.c (no QNX needed).
 *   gcc -Wall -Iinclude -o /tmp/ctu-timing-test tools/ctu-timing-test.c src/ctucan_timing.c && /tmp/ctu-timing-test
 * Checks that every accepted rate decodes back to exactly the requested rate, fields stay inside the
 * datasheet ranges, and bad rates are refused. SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include "ctucan_timing.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void check_ok(uint32_t clk, uint32_t nb, uint32_t db)
{
    struct ctu_timing t;
    int r = ctu_timing_calc(clk, nb, db, 0, 0, &t);
    CHECK(r == 0, "clk %u %u/%u refused (%d)", clk, nb, db, r);
    if (r) return;
    struct ctu_bt n, d;
    ctu_btr_decode(t.btr, &n); ctu_btr_fd_decode(t.btr_fd, &d);
    CHECK(ctu_bt_rate(clk, &n) == nb, "nominal rate %u != %u", ctu_bt_rate(clk, &n), nb);
    CHECK(ctu_bt_rate(clk, &d) == (db ? db : nb), "data rate %u != %u", ctu_bt_rate(clk, &d), db ? db : nb);
    unsigned ntq = 1 + n.prop + n.ph1 + n.ph2, dtq = 1 + d.prop + d.ph1 + d.ph2;
    CHECK(n.brp >= 1 && n.brp <= 255 && d.brp >= 1 && d.brp <= 255, "brp out of range");
    CHECK(ntq >= 8 && dtq >= 5, "bit time too short: %u/%u TQ", ntq, dtq);
    CHECK(n.ph2 >= 2 && d.ph2 >= 2 && 1 + n.prop + n.ph1 > 2 && 1 + d.prop + d.ph1 > 2, "datasheet minimum segments");
    CHECK(n.sjw >= 1 && n.sjw <= n.ph2 && n.sjw <= n.ph1 && d.sjw >= 1 && d.sjw <= d.ph2 && d.sjw <= d.ph1, "sjw");
    CHECK(n.prop <= 127 && n.ph1 <= 63 && n.ph2 <= 63 && d.prop <= 63 && d.ph1 <= 31 && d.ph2 <= 31, "field width");
    unsigned nsp = ctu_bt_sample_pm(&n), dsp = ctu_bt_sample_pm(&d);
    /* within about one and a half time quanta of the request (800 / 750): with 5..10 TQ per bit the
     * PH2 >= 2 rule and the integer split cannot do better */
    CHECK((unsigned)abs((int)nsp - 800) <= 1500u / ntq + 1 && (unsigned)abs((int)dsp - 750) <= 1500u / dtq + 1,
          "sample point %u/%u permille (%u/%u TQ)", nsp, dsp, ntq, dtq);
    struct ctu_bt n2, d2;
    ctu_btr_decode(ctu_btr_encode(&n), &n2); ctu_btr_fd_decode(ctu_btr_fd_encode(&d), &d2);
    CHECK(n2.brp == n.brp && n2.prop == n.prop && n2.ph1 == n.ph1 && n2.ph2 == n.ph2 && n2.sjw == n.sjw, "nominal round trip");
    CHECK(d2.brp == d.brp && d2.prop == d.prop && d2.ph1 == d.ph1 && d2.ph2 == d.ph2 && d2.sjw == d.sjw, "data round trip");
}

static void check_bad(uint32_t clk, uint32_t nb, uint32_t db, int want)
{
    struct ctu_timing t;
    int r = ctu_timing_calc(clk, nb, db, 0, 0, &t);
    CHECK(r == want, "clk %u %u/%u: got %d, wanted %d", clk, nb, db, r, want);
}

int main(int argc, char **argv)
{
    if (argc == 4) {    /* ctu-timing-test <clk_hz> <nominal_bps> <data_bps>: print the words, for scripts/driver-gaps.sh */
        struct ctu_timing q; int r = ctu_timing_calc((uint32_t)strtoul(argv[1], 0, 0), (uint32_t)strtoul(argv[2], 0, 0), (uint32_t)strtoul(argv[3], 0, 0), 0, 0, &q);
        if (r) { printf("refused %d\n", r); return 3; }
        printf("BTR=0x%08x BTR_FD=0x%08x\n", q.btr, q.btr_fd);
        return 0;
    }
    /* the datasheet's own example: 100 MHz, 500k/2M (its example gives BRP 4/1 and 29,10,10 segments) */
    check_ok(100000000u, 500000u, 2000000u);
    /* the default: 80 MHz */
    check_ok(80000000u, 500000u, 2000000u);
    struct ctu_timing t;
    ctu_timing_calc(80000000u, 500000u, 2000000u, 0, 0, &t);
    printf("80 MHz 500k/2M: BTR=0x%08x BTR_FD=0x%08x  nominal brp %u prop %u ph1 %u ph2 %u sjw %u (SP %u pm)  data brp %u prop %u ph1 %u ph2 %u sjw %u (SP %u pm)\n",
           t.btr, t.btr_fd, t.nom.brp, t.nom.prop, t.nom.ph1, t.nom.ph2, t.nom.sjw, ctu_bt_sample_pm(&t.nom),
           t.data.brp, t.data.prop, t.data.ph1, t.data.ph2, t.data.sjw, ctu_bt_sample_pm(&t.data));
    static const uint32_t clks[] = { 20000000u, 40000000u, 50000000u, 80000000u, 100000000u, 160000000u };
    static const uint32_t noms[] = { 10000u, 20000u, 50000u, 100000u, 125000u, 250000u, 500000u, 800000u, 1000000u };
    static const uint32_t datas[] = { 0, 1000000u, 2000000u, 4000000u, 5000000u, 8000000u };
    unsigned ok = 0, refused = 0;
    for (unsigned c = 0; c < sizeof clks / sizeof *clks; c++)
        for (unsigned n = 0; n < sizeof noms / sizeof *noms; n++)
            for (unsigned d = 0; d < sizeof datas / sizeof *datas; d++) {
                if (datas[d] && datas[d] < noms[n]) continue;
                struct ctu_timing tt;
                int r = ctu_timing_calc(clks[c], noms[n], datas[d], 0, 0, &tt);
                if (r == 0) { check_ok(clks[c], noms[n], datas[d]); ok++; } else refused++;
            }
    printf("sweep: %u combinations accepted and verified, %u refused (no exact divisor / no legal bit time)\n", ok, refused);
    CHECK(ok > 100, "too few accepted: %u", ok);
    check_bad(80000000u, 0, 0, -EINVAL);                 /* zero rate */
    check_bad(0, 500000u, 0, -EINVAL);                   /* zero clock */
    check_bad(80000000u, 2000000u, 0, -ERANGE);          /* nominal above 1 Mbit/s */
    check_bad(80000000u, 500000u, 10000000u, -ERANGE);   /* data above 8 Mbit/s */
    check_bad(80000000u, 500000u, 250000u, -EINVAL);     /* data below nominal */
    check_bad(80000000u, 123457u, 0, -ENOTSUP);          /* no exact divisor */
    check_bad(80000000u, 500000u, 3000001u, -ENOTSUP);   /* no exact divisor */
    check_bad(80000000u, 1000u, 0, -ENOTSUP);            /* 1 kbit/s: BRP 255 still needs 313 TQ, the field holds 254 */
    {
        struct ctu_timing tt;
        CHECK(ctu_timing_calc(80000000u, 500000u, 0, 960, 0, &tt) == -EINVAL, "sample point 96%% accepted");
        CHECK(ctu_timing_calc(80000000u, 500000u, 0, 490, 0, &tt) == -EINVAL, "sample point 49%% accepted");
        CHECK(ctu_timing_calc(80000000u, 500000u, 0, 875, 800, &tt) == 0, "87.5%% refused");
    }
    printf("ctu-timing-test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
