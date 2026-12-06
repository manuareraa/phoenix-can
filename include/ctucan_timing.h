/*
 * CTU CAN FD bit timing: pure arithmetic, no hardware and no QNX headers, so the same code is
 * unit-tested on the build host (tools/ctu-timing-test.c) and linked into the back end.
 *
 * Facts from the CTU CAN FD datasheet v2.7 (section 2.8, BTR and BTR_FD, table 1.1) [V]:
 *   bit time = (1 sync + PROP + PH1 + PH2) time quanta, one time quantum = BRP system-clock periods
 *   BTR    : PROP [6:0], PH1 [12:7], PH2 [18:13], BRP [26:19], SJW [31:27]
 *   BTR_FD : PROP_FD [5:0], PH1_FD [11:7], PH2_FD [17:13], BRP_FD [26:19], SJW_FD [31:27]
 *   BRP 1..255; minimum bit time 8 TQ nominal, 5 TQ data; PH2 >= 2; sync+PROP+PH1 > 2
 * The sample point is after PH1. Registers are written only while SETTINGS.ENA = 0.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef CTUCAN_TIMING_H
#define CTUCAN_TIMING_H
#include <stdint.h>

#define CTU_DEFAULT_CLK_HZ   80000000u
#define CTU_DEFAULT_NOM_BPS  500000u
#define CTU_DEFAULT_DATA_BPS 2000000u
#define CTU_MAX_NOM_BPS      1000000u    /* classic CAN / CAN FD arbitration phase limit */
#define CTU_MAX_DATA_BPS     8000000u    /* the practical CAN FD data-phase limit (ISO 11898-2) */

struct ctu_bt { unsigned brp, prop, ph1, ph2, sjw; };

struct ctu_timing {
    uint32_t      clk_hz;                /* system clock the core runs from */
    uint32_t      nom_bps, data_bps;     /* requested; data_bps is never 0 here (0 means "same as nominal") */
    unsigned      nom_sp_pm, data_sp_pm; /* requested sample point, permille */
    struct ctu_bt nom, data;
    uint32_t      btr, btr_fd;           /* register values */
};

/* 0 or -EINVAL (zero rate / clock, data below nominal), -ERANGE (above the limits), -ENOTSUP (no
 * prescaler 1..255 divides the clock to this rate exactly with a legal number of time quanta). Rates
 * are never rounded: the actual rate always equals the requested one. sp_pm = 0 picks 800 (nominal),
 * 750 (data). data_bps = 0 means the same rate as nominal. */
int ctu_timing_calc(uint32_t clk_hz, uint32_t nom_bps, uint32_t data_bps,
                    unsigned nom_sp_pm, unsigned data_sp_pm, struct ctu_timing *t);

uint32_t ctu_btr_encode(const struct ctu_bt *b);       /* nominal layout */
uint32_t ctu_btr_fd_encode(const struct ctu_bt *b);    /* data layout */
void     ctu_btr_decode(uint32_t v, struct ctu_bt *b);
void     ctu_btr_fd_decode(uint32_t v, struct ctu_bt *b);
/* Bit rate and sample point (permille) a register value gives at clk_hz; 0 if brp or bit time is 0. */
uint32_t ctu_bt_rate(uint32_t clk_hz, const struct ctu_bt *b);
unsigned ctu_bt_sample_pm(const struct ctu_bt *b);

#endif
