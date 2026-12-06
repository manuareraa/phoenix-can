/* CTU CAN FD bit timing arithmetic. Clean-room: from the datasheet's register layout. SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <string.h>
#include "ctucan_timing.h"

struct lim { unsigned prop, ph1, ph2, min_tq; };
static const struct lim LIM_NOM  = { 127, 63, 63, 8 };
static const struct lim LIM_DATA = { 63, 31, 31, 5 };

/* Largest sync-inclusive bit time the fields can express. */
static unsigned max_tq(const struct lim *l) { return 1 + l->prop + l->ph1 + l->ph2; }

static int split(const struct lim *l, unsigned tq, unsigned sp_pm, struct ctu_bt *b, unsigned brp)
{
    if (tq < l->min_tq || tq > max_tq(l)) return -1;
    unsigned ph2 = tq - (tq * sp_pm + 500u) / 1000u;           /* time after the sample point */
    if (ph2 < 2) ph2 = 2;
    if (ph2 > l->ph2) ph2 = l->ph2;
    if (tq < 1 + 2 + ph2) return -1;
    unsigned rest = tq - 1 - ph2;                              /* PROP + PH1 */
    if (rest < 2) return -1;
    unsigned ph1 = rest / 2;
    if (ph1 > l->ph1) ph1 = l->ph1;
    unsigned prop = rest - ph1;
    if (prop > l->prop) { prop = l->prop; ph1 = rest - prop; if (ph1 > l->ph1) return -1; }
    if (prop < 1) { prop = 1; ph1 = rest - 1; }
    unsigned sjw = tq / 10; if (sjw < 1) sjw = 1;
    if (sjw > ph2) sjw = ph2;
    if (sjw > ph1) sjw = ph1;
    if (sjw > 31) sjw = 31;
    b->brp = brp; b->prop = prop; b->ph1 = ph1; b->ph2 = ph2; b->sjw = sjw;
    return 0;
}

static int solve(const struct lim *l, uint32_t clk, uint32_t bps, unsigned sp, struct ctu_bt *b)
{
    for (unsigned brp = 1; brp <= 255; brp++) {          /* smallest prescaler first: finest time quantum */
        uint64_t per = (uint64_t)bps * brp;
        if (per > clk || clk % per) continue;
        if (split(l, (unsigned)(clk / per), sp, b, brp) == 0) return 0;
    }
    return -ENOTSUP;
}

int ctu_timing_calc(uint32_t clk_hz, uint32_t nom_bps, uint32_t data_bps,
                    unsigned nom_sp_pm, unsigned data_sp_pm, struct ctu_timing *t)
{
    if (clk_hz == 0 || nom_bps == 0) return -EINVAL;
    if (data_bps == 0) data_bps = nom_bps;
    if (data_bps < nom_bps) return -EINVAL;
    if (nom_bps > CTU_MAX_NOM_BPS || data_bps > CTU_MAX_DATA_BPS) return -ERANGE;
    if (!nom_sp_pm) nom_sp_pm = 800;
    if (!data_sp_pm) data_sp_pm = 750;
    if (nom_sp_pm < 500 || nom_sp_pm > 950 || data_sp_pm < 500 || data_sp_pm > 950) return -EINVAL;
    memset(t, 0, sizeof(*t));
    t->clk_hz = clk_hz; t->nom_bps = nom_bps; t->data_bps = data_bps;
    t->nom_sp_pm = nom_sp_pm; t->data_sp_pm = data_sp_pm;
    int r = solve(&LIM_NOM, clk_hz, nom_bps, nom_sp_pm, &t->nom);
    if (r) return r;
    r = solve(&LIM_DATA, clk_hz, data_bps, data_sp_pm, &t->data);
    if (r) return r;
    t->btr = ctu_btr_encode(&t->nom);
    t->btr_fd = ctu_btr_fd_encode(&t->data);
    return 0;
}

uint32_t ctu_btr_encode(const struct ctu_bt *b)
{
    return (b->prop & 0x7Fu) | ((b->ph1 & 0x3Fu) << 7) | ((b->ph2 & 0x3Fu) << 13) |
           ((b->brp & 0xFFu) << 19) | ((b->sjw & 0x1Fu) << 27);
}
uint32_t ctu_btr_fd_encode(const struct ctu_bt *b)
{
    return (b->prop & 0x3Fu) | ((b->ph1 & 0x1Fu) << 7) | ((b->ph2 & 0x1Fu) << 13) |
           ((b->brp & 0xFFu) << 19) | ((b->sjw & 0x1Fu) << 27);
}
void ctu_btr_decode(uint32_t v, struct ctu_bt *b)
{
    b->prop = v & 0x7Fu; b->ph1 = (v >> 7) & 0x3Fu; b->ph2 = (v >> 13) & 0x3Fu;
    b->brp = (v >> 19) & 0xFFu; b->sjw = (v >> 27) & 0x1Fu;
}
void ctu_btr_fd_decode(uint32_t v, struct ctu_bt *b)
{
    b->prop = v & 0x3Fu; b->ph1 = (v >> 7) & 0x1Fu; b->ph2 = (v >> 13) & 0x1Fu;
    b->brp = (v >> 19) & 0xFFu; b->sjw = (v >> 27) & 0x1Fu;
}
uint32_t ctu_bt_rate(uint32_t clk_hz, const struct ctu_bt *b)
{
    uint64_t tq = 1u + b->prop + b->ph1 + b->ph2;
    if (!b->brp) return 0;
    return (uint32_t)(clk_hz / (tq * b->brp));
}
unsigned ctu_bt_sample_pm(const struct ctu_bt *b)
{
    unsigned tq = 1u + b->prop + b->ph1 + b->ph2;
    return (1000u * (1u + b->prop + b->ph1) + tq / 2) / tq;
}
