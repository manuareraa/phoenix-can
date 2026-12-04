/*
 * Restartable-driver template: producer and checker (stands in for Phoenix's front end and harness).
 *   rs-client -i               clean start: new /rs-state0 and a new, empty device /rs-dev0
 *   rs-client -i -V            the same, then mark the object as made by another build (layout version
 *                              + 1): a test aid for the refusal check (template.sh case 8)
 *   rs-client -n N [-r rate]   submit N requests (rate per second, default 2000), wait until the back end
 *                              has completed them all (60 s at most), then ask the device's oracle:
 *                              every request must have taken effect exactly once.
 * Prints one line:  RESULT template sent=N done=.. lost=.. duplicated=.. bad=.. unknown=.. restarts=..
 *                   (restarts: back-end starts during this run; the rec_ counters cover the whole object)
 *                   rec_done=.. rec_reissued=.. rec_stale=..
 * Exit 0 only when lost, duplicated, bad and unknown are all 0.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "rs_state.h"
#include "rs_fakedev.h"

int main(int argc, char **argv)
{
    int opt, init = 0, other = 0; unsigned long n = 0, rate = 2000;
    while ((opt = getopt(argc, argv, "iVn:r:")) != -1) {
        if (opt == 'i') init = 1;
        else if (opt == 'V') other = 1;
        else if (opt == 'n') n = strtoul(optarg, NULL, 0);
        else if (opt == 'r') rate = strtoul(optarg, NULL, 0);
        else { fprintf(stderr, "usage: %s -i [-V] | -n N [-r rate]\n", argv[0]); return 2; }
    }
    if (init) {
        struct rs_state *s = rs_state_create();
        if (!s || !rs_dev_map(1)) return 1;
        if (other) s->version = RS_VERSION + 1;
        return 0;
    }
    if (n == 0 || n > RS_DEV_MAX || rate == 0) { fprintf(stderr, "rs-client: -n 1..%u and -r > 0\n", RS_DEV_MAX); return 2; }

    struct rs_state *s = rs_state_open();
    if (!s) { fprintf(stderr, "rs-client: no usable %s; run rs-client -i first\n", RS_STATE_NAME); return 1; }
    struct rs_dev *d = rs_dev_map(0);
    if (!d) return 1;
    uint32_t gen0 = atomic_load(&s->generation);
    uint64_t base = atomic_load(&s->head);
    if (base + n > RS_DEV_MAX) { fprintf(stderr, "rs-client: device oracle full; run rs-client -i first\n"); return 1; }

    uint64_t t0 = rs_now_ns(), period = 1000000000ull / rate;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t seq = base + i;
        while (seq - atomic_load(&s->done) >= RS_RING) usleep(1000);         /* ring full: wait */
        struct rs_req *r = &s->ring[seq % RS_RING];
        r->seq = seq;
        r->len = RS_DATA;
        for (uint32_t k = 0; k < RS_DATA; k++) r->data[k] = (uint8_t)(seq * 31u + k);
        r->sum = rs_sum(r->data, r->len);
        atomic_store(&s->head, seq + 1);                                       /* publish after the slot is written */
        sem_post(&s->work);
        uint64_t due = t0 + (i + 1) * period, now = rs_now_ns();
        if (due > now) usleep((useconds_t)((due - now) / 1000));
    }
    uint64_t end = base + n, dl = rs_now_ns() + 60000000000ull;
    while (atomic_load(&s->done) < end && rs_now_ns() < dl) usleep(10000);

    unsigned long long lost = 0, dup = 0, unknown = 0;
    for (uint64_t q = base; q < end; q++) {
        unsigned c = atomic_load(&d->exec[q]);
        if (c == 0) lost++; else if (c > 1) dup += c - 1;
    }
    for (uint64_t q = end; q < RS_DEV_MAX && q < end + RS_RING; q++)        /* nothing past what we sent */
        if (atomic_load(&d->exec[q])) unknown++;
    unsigned long long bad = atomic_load(&d->bad);
    printf("RESULT template sent=%lu done=%llu lost=%llu duplicated=%llu bad=%llu unknown=%llu restarts=%u "
           "rec_done=%llu rec_reissued=%llu rec_stale=%llu\n", n,
           (unsigned long long)(atomic_load(&s->done) - base), lost, dup, bad, unknown,
           atomic_load(&s->generation) - gen0,
           (unsigned long long)atomic_load(&s->c_rec_done), (unsigned long long)atomic_load(&s->c_rec_reissued),
           (unsigned long long)atomic_load(&s->c_rec_stale));
    return (lost || dup || bad || unknown) ? 1 : 0;
}
