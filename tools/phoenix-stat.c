/*
 * phoenix-stat: Phoenix CAN health over the front end's private devctl (include/phoenix_devctl.h).
 *   phoenix-stat [-u unit]        one HEALTH line (key=value) on stdout
 *   phoenix-stat [-u unit] -e     the same line on stderr (QPLMS on_fault task: goes to its stderr file)
 *   phoenix-stat [-u unit] -w     watch: poll every 50 ms; when the escalation alarm is latched, print
 *                                 the HEALTH line and exit 1. Run by QPLMS as component "health" with
 *                                 repair = "FAULT" (config/phoenix.plms): the exit puts the component in
 *                                 QPLMS's FAULT state, which notifies subscribers and runs on_fault.
 *   phoenix-stat [-u unit] -c     clear a latched alarm (root): the back end restarts and that start
 *                                 resets the controller. Then re-arms "health" as -s does.
 *   phoenix-stat -s               ask QPLMS to start component "health" again (fsp_plms_Action START;
 *                                 QPLMS checks the custom ability plms/control for this). Under
 *                                 config/phoenix-secpol.txt only type phx_ops_t has it:
 *                                   sudo on -T phx_ops_t phoenix-stat -c
 * Exit: 0 ok, 1 alarm seen (-w) or error, 2 usage.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <devctl.h>
#include <fsp/plms.h>
#include "phoenix_devctl.h"

static int get(int fd, struct phoenix_health *h)
{
    memset(h, 0, sizeof(*h));
    int rc = devctl(fd, PHOENIX_DEVCTL_GET_HEALTH, h, sizeof(*h), NULL);
    if (rc == EOK && h->version != PHOENIX_HEALTH_VERSION) rc = EPROTO;
    return rc;
}

static void line(FILE *out, unsigned unit, const struct phoenix_health *h)
{
    static const char *const st[] = { "none", "recovering", "serving" };
    fprintf(out, "HEALTH unit=%u state=%s alarm=%u alarm_age_ms=%llu be_gen=%u fe_gen=%u tx_backlog=%u "
            "hw_stalls=%llu stall_starts=%u esc_resets=%llu esc_win=%u esc_rx_lost=%llu alarms=%llu "
            "core_resets=%llu rx=%llu tx=%llu rx_lost=%llu rx_resumed=%llu tx_recovered_tok=%llu tx_resent=%llu "
            "tx_errors=%llu poison_rx=%llu poison_tx=%llu poison_flush=%llu overruns=%llu hb_fail=%llu fe_ring_errors=%llu\n",
            unit, h->be_state < 3 ? st[h->be_state] : "?", h->alarm, (unsigned long long)h->alarm_age_ms,
            h->be_generation, h->fe_generation, h->tx_backlog, (unsigned long long)h->hw_stalls, h->stall_starts,
            (unsigned long long)h->esc_resets, h->esc_win_count, (unsigned long long)h->esc_rx_lost,
            (unsigned long long)h->alarms, (unsigned long long)h->core_resets, (unsigned long long)h->rx,
            (unsigned long long)h->tx, (unsigned long long)h->rx_lost, (unsigned long long)h->rx_resumed,
            (unsigned long long)h->tx_recovered_tok, (unsigned long long)h->tx_resent,
            (unsigned long long)h->tx_errors, (unsigned long long)h->poison_rx, (unsigned long long)h->poison_tx,
            (unsigned long long)h->poison_flush, (unsigned long long)h->overruns, (unsigned long long)h->hb_fail,
            (unsigned long long)h->fe_ring_errors);
    fflush(out);
}

/* Ask QPLMS to start component "health" again (it stays in FAULT after an alarm). QPLMS checks the
 * custom ability plms/control for this; under a security policy the caller's type must have it. */
static int rearm(void)
{
    fsp_plms_HandleType *p = fsp_plms_Connect(NULL, FSP_PLMS_HB_NONE);
    if (!p) { fprintf(stderr, "phoenix-stat: QPLMS connect: %s (not run under plms?)\n", strerror(errno)); return 1; }
    int rc = fsp_plms_Action(p, FSP_PLMS_CTRL_ACTION_START, "health");
    int e = errno;
    fsp_plms_Disconnect(p, 0);
    if (rc != FSP_PLMS_STATUS_EOK) {
        fprintf(stderr, "phoenix-stat: QPLMS start \"health\": status %d (%s); needs ability plms/control\n", (int)rc, strerror(e));
        return 1;
    }
    printf("phoenix-stat: asked QPLMS to start component \"health\" again\n");
    return 0;
}

int main(int argc, char **argv)
{
    unsigned unit = 0; int opt, mode = 0;
    while ((opt = getopt(argc, argv, "u:ewcsf")) != -1) {
        if (opt == 'u') unit = (unsigned)strtoul(optarg, NULL, 0);
        else if (opt == 'e' || opt == 'w' || opt == 'c' || opt == 's' || opt == 'f') mode = opt;
        else { fprintf(stderr, "usage: %s [-u unit] [-e | -w | -c | -s | -f]\n", argv[0]); return 2; }
    }
    if (mode == 's') return rearm();
    char path[64];
    snprintf(path, sizeof(path), "/dev/can%u/rx0", unit);
    struct phoenix_health h;

    if (mode == 'w') {
        fprintf(stderr, "phoenix-stat[%d]: watching %s for the escalation alarm\n", getpid(), path);
        int fd = -1;
        for (;;) {
            if (fd < 0) fd = open(path, O_RDONLY);           /* the front end may be (re)starting */
            if (fd >= 0) {
                int rc = get(fd, &h);
                if (rc == EOK && h.alarm) {
                    fprintf(stderr, "phoenix-stat: ALARM latched on %s: exiting so QPLMS marks component FAULT\n", path);
                    line(stderr, unit, &h);
                    return 1;
                }
                if (rc != EOK) { close(fd); fd = -1; }       /* front end restarted: reopen */
            }
            usleep(50000);
        }
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) { fprintf(stderr, "phoenix-stat: open %s: %s\n", path, strerror(errno)); return 1; }
    if (mode == 'f') {    /* fault confinement and bit timing: one FAULT line, key=value like HEALTH */
        struct phoenix_fault g;
        memset(&g, 0, sizeof(g));
        int r = devctl(fd, PHOENIX_DEVCTL_GET_FAULT, &g, sizeof(g), NULL);
        if (r != EOK || g.version != PHOENIX_FAULT_VERSION) { fprintf(stderr, "phoenix-stat: GET_FAULT: %s\n", strerror(r ? r : EPROTO)); return 1; }
        static const char *const fs[] = { "error-active", "error-passive", "bus-off", "integrating" };
        printf("FAULT unit=%u state=%s rec=%u tec=%u err_norm=%u err_fd=%u event_seq=%u event_age_ms=%llu err_warning=%llu "
               "err_passive=%llu bus_off=%llu bus_off_recovered=%llu clk_hz=%u nom_bps=%u data_bps=%u btr=0x%08x btr_fd=0x%08x "
               "ts_hz=%u timing_ok=%u btr_set=0x%08x btr_fd_set=0x%08x\n", unit, g.state < 4 ? fs[g.state] : "?", g.rec, g.tec, g.err_norm, g.err_fd, g.event_seq,
               (unsigned long long)g.event_age_ms, (unsigned long long)g.err_warning, (unsigned long long)g.err_passive,
               (unsigned long long)g.bus_off, (unsigned long long)g.bus_off_recovered, g.clk_hz, g.nom_bps, g.data_bps,
               g.btr, g.btr_fd, g.ts_hz, g.timing_ok, g.btr_set, g.btr_fd_set);
        return 0;
    }
    if (mode == 'c') {
        int rc = devctl(fd, PHOENIX_DEVCTL_CLEAR_ALARM, NULL, 0, NULL);
        if (rc == EALREADY) { printf("phoenix-stat: no alarm latched\n"); return 0; }
        if (rc != EOK) { fprintf(stderr, "phoenix-stat: clear: %s\n", strerror(rc)); return 1; }
        printf("phoenix-stat: alarm cleared; the back end restarts and resets the controller\n");
        /* The clear is a request the back end acts on (alarm_clear_req -> alarm_clear_done), so the
         * alarm reads 1 for a moment more. Wait for it to drop before starting "health" again, or the
         * watcher (-w) sees the old alarm and puts the component straight back in FAULT. */
        int waited = 0;
        for (; waited < 3000; waited += 10) {
            if (get(fd, &h) == EOK && !h.alarm) break;
            usleep(10000);
        }
        if (waited >= 3000) { fprintf(stderr, "phoenix-stat: the alarm still reads latched 3 s after the clear; \"health\" not started\n"); return 1; }
        printf("phoenix-stat: the back end dropped the alarm after %d ms\n", waited);
        return rearm();
    }
    int rc = get(fd, &h);
    if (rc != EOK) { fprintf(stderr, "phoenix-stat: %s: %s (not a Phoenix front end?)\n", path, strerror(rc)); return 1; }
    line(mode == 'e' ? stderr : stdout, unit, &h);
    return 0;
}
