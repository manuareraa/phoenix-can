/*
 * CODELAB EXERCISE COPY of template/rs_be.c. The codelab (docs/CODELAB.md) has you fill in the two
 * TODO blocks below: the journal around the side effect (step 4) and recover() (step 5). The finished
 * version is template/rs_be.c itself: `diff template/exercise/rs_be.c template/rs_be.c` shows the answer.
 * Build: make build/x86_64/rs-be-ex     Check a step: scripts/codelab.sh <step>
 *
 * Restartable-driver template: the back end. It owns the device, keeps all of its state in shared
 * memory (rs_state.h) and may die at any instruction; QPLMS restarts it (rs.plms) and the new one
 * carries on with nothing lost and nothing done twice. Walk-through: docs/CODELAB.md.
 * Phoenix's real back end: src/phoenix_be.c (be_run). Every step below names its Phoenix counterpart.
 *
 *   rs-be          serve /rs-state0 against the device /rs-dev0 (both made by rs-client -i)
 * Test knobs (environment; QPLMS passes its own environment on to the processes it starts):
 *   RS_CRASH=<point>:<n>  SIGKILL this process the n-th time it passes <point>
 *   RS_HANG=<point>:<n>   spin forever there instead (the QPLMS heartbeat must catch it)
 *                         points: after_journal, after_issue, after_done
 *   RS_SLOW_US=<us>       test aid: wait this long inside the after_journal and after_issue windows,
 *                         so that kills from outside (template.sh case 4) land in them, not only in
 *                         the idle wait
 *   RS_NAIVE=1            negative control: recovery resends the journaled request without asking
 *                         the device. That is what a driver without this pattern does, and the test
 *                         must then see duplicates.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <secpol/secpol.h>
#include <fsp/plms.h>
#include "rs_state.h"
#include "rs_fakedev.h"

/* ---- test points (Phoenix: cp() in src/phoenix_be.c, used by scripts/crashpoints.sh) ---- */
enum { CP_NONE, CP_AFTER_JOURNAL, CP_AFTER_ISSUE, CP_AFTER_DONE, CP_COUNT };
static const char *const cp_names[CP_COUNT] = { "", "after_journal", "after_issue", "after_done" };
static int cp_point, cp_hang;
static unsigned long cp_left;
static uint64_t slow_ns;

static void cp_init(void)
{
    const char *e = getenv("RS_CRASH"), *c;
    if (!e || !*e) { e = getenv("RS_HANG"); cp_hang = 1; }
    if (!e || !(c = strchr(e, ':'))) return;
    for (int i = 1; i < CP_COUNT; i++)
        if (strlen(cp_names[i]) == (size_t)(c - e) && strncmp(e, cp_names[i], (size_t)(c - e)) == 0) {
            cp_left = strtoul(c + 1, NULL, 0);
            if (cp_left) cp_point = i;
            return;
        }
    fprintf(stderr, "rs-be: unknown test point '%s' (ignored)\n", e);
}

static inline void slow(void)          /* busy wait: usleep would round up to the clock tick */
{
    if (!slow_ns) return;
    for (uint64_t t = rs_now_ns(); rs_now_ns() - t < slow_ns; ) { }
}

static inline void cp(int point)
{
    if (point != cp_point || --cp_left) return;
    if (cp_hang) for (;;) { }              /* alive but stuck: only the watchdog can tell */
    kill(getpid(), SIGKILL);               /* as abrupt as a crash gets: no handler, no cleanup */
}

/* ---- QPLMS heartbeat (Phoenix: hb_init / hb_beat) ----
 * Beat only while the back end makes progress or has nothing to do. A beat from a timer thread would
 * prove only that the timer thread is alive. Not run by plms: Connect fails, no heartbeat, nothing
 * else changes. */
static fsp_plms_HandleType *hb;
static uint64_t hb_last_ns;

static void hb_init(void)
{
    hb = fsp_plms_Connect(NULL, FSP_PLMS_SETUP_PROCESS_HB);
    if (!hb) fprintf(stderr, "rs-be[%d]: QPLMS heartbeat off (%s): normal when not run by plms\n", getpid(), strerror(errno));
    hb_last_ns = rs_now_ns();
}

static void hb_beat(void)
{
    uint64_t now = rs_now_ns();
    if (!hb || now - hb_last_ns < 20000000ull) return;       /* at most every 20 ms */
    hb_last_ns = now;
    fsp_plms_WatchdogHeartbeat(hb);
}

/* ---- privilege drop (Phoenix: be_drop_priv) ----
 * Set-up may need hardware abilities (I/O privity, interrupts, physical memory). Serving needs none.
 * Under a security policy a typed process cannot remove abilities its type grants, so it switches to
 * its derived type "run" (rs-secpol.txt: rs_be_t -> rs_be_run_t). With no policy, deny and lock the io
 * ability instead. Then check: I/O privity must now be refused.
 * The check runs in a short-lived probe thread both times. I/O privity is per thread, so asking for it
 * in the main thread before the drop would leave the main thread holding it afterwards. */
static void *io_probe_thread(void *arg) { (void)arg; return (void *)(intptr_t)(ThreadCtl(_NTO_TCTL_IO, 0) != -1); }
static int io_probe(void)
{
    pthread_t t; void *r = 0;
    if (pthread_create(&t, NULL, io_probe_thread, NULL) != 0) return -1;
    pthread_join(t, &r);
    return (int)(intptr_t)r;
}

static int drop_priv(char *how, size_t n)
{
    int before = io_probe();               /* 1: set-up really had I/O privity (the policy grants io) */
    if (secpol_transition_type(NULL, NULL, 0) == 0) {
        snprintf(how, n, "security type switched to derived type \"run\", id %u", (unsigned)secpol_type_id());
    } else {
        int st = errno;
        int rc = procmgr_ability(0, PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK
                                    | PROCMGR_AID_IO, PROCMGR_AID_EOL);
        if (rc != EOK) { errno = rc; return -1; }
        snprintf(how, n, "no type change (%s): io ability denied and locked", strerror(st));
    }
    if (io_probe() != 0) { errno = EPERM; return -2; }
    size_t l = strlen(how);
    snprintf(how + l, n - l, before == 1 ? "; I/O privity held before, refused after" : "; I/O privity refused after (not held before)");
    return 0;
}

/* ---- recovery (Phoenix: the TX half of be_run's recovery, tx_journal + TX buffer status) ----
 * The only request whose fate is unknown is the journaled one: the last back end wrote the journal,
 * then died somewhere among "handed it to the device", "advanced done", "cleared the journal".
 *  - seq < done: done already moved, only the clear was missed. Nothing to do.
 *  - the device says it took effect: count it done, do NOT resend (that would be a duplicate).
 *  - the device says it did not: resend it.
 * Everything before done is finished; everything from done on is still in the ring and is served by
 * the normal loop. So recovery is one decision about one request, and it asks the device. */
static void recover(struct rs_state *s, struct rs_dev *d, int naive, char *what, size_t n)
{
    uint64_t j = atomic_load(&s->journal), done = atomic_load(&s->done);
    if (j == 0) { snprintf(what, n, "journal empty"); return; }
    uint64_t seq = j - 1;
    /* TODO (codelab step 5): decide the fate of request `seq`, then clear the journal.
     *  - seq < done:  only the clear was missed. Count it in s->c_rec_stale; nothing else.
     *  - otherwise ask the device: if (!naive && rs_dev_done(d, seq)) it took effect: set done to
     *    seq + 1 and count it in s->c_rec_done. Do NOT send it again.
     *  - otherwise it did not take effect: rs_dev_issue(d, &s->ring[seq % RS_RING]), set done to
     *    seq + 1, count it in s->c_rec_reissued.
     *  Write a short note into `what` for the log, then: atomic_store(&s->journal, 0);  */
    (void)d; (void)naive; (void)seq; (void)done;
    snprintf(what, n, "journal set, recovery not written yet (codelab step 5)");
}

int main(void)
{
    cp_init();
    if (getenv("RS_SLOW_US")) slow_ns = 1000ull * strtoul(getenv("RS_SLOW_US"), NULL, 0);
    hb_init();                         /* first: a hang anywhere in start-up must already miss beats */

    /* 1. attach to the state; never create it here (a restart must not wipe what it recovers).
     *    Phoenix: ph_shm_open, made by the front end. Wait a little for a producer that starts later. */
    struct rs_state *s = NULL;
    for (int i = 0; !(s = rs_state_open()); i++) {
        if (errno != ENOENT && errno != EAGAIN) {      /* incompatible: refuse, never re-create */
            sleep(1);                                  /* QPLMS restarts at once: don't spin */
            return 1;
        }
        if (i == 50) {
            fprintf(stderr, "rs-be: %s %s after 5 s\n", RS_STATE_NAME, errno == ENOENT ? "not there" : "still not initialised");
            sleep(1);
            return 1;
        }
        usleep(100000);
    }
    /* 2. open the device WITHOUT resetting it: its state is part of what we recover
     *    (Phoenix: ctu_open_flags, no core reset when the core is already enabled). */
    struct rs_dev *d = rs_dev_map(0);
    if (!d) return 1;

    uint32_t gen = atomic_fetch_add(&s->generation, 1) + 1;
    atomic_store(&s->be_state, RS_BE_RECOVERING);
    atomic_store(&s->be_pid, getpid());
    uint64_t t0 = rs_now_ns();

    /* 3. recover the one uncertain request */
    char what[160], how[160];
    int naive = getenv("RS_NAIVE") && atoi(getenv("RS_NAIVE"));
    recover(s, d, naive, what, sizeof(what));

    /* 4. give up set-up privilege before serving */
    if (drop_priv(how, sizeof(how)) != 0) { fprintf(stderr, "rs-be: privilege drop failed: %s\n", strerror(errno)); return 1; }
    atomic_store(&s->be_state, RS_BE_SERVING);
    fprintf(stderr, "rs-be[%d] gen %u: serving after %.3f ms; %s; %s\n", getpid(), gen,
            (rs_now_ns() - t0) / 1e6, what, how);

    /* 5. serve, in order. The journal brackets the side effect:
     *      journal = seq+1  ->  device  ->  done = seq+1  ->  journal = 0
     *    so at any instant at most one request is uncertain, and recover() can decide it. */
    for (;;) {
        uint64_t done;
        while ((done = atomic_load(&s->done)) < atomic_load(&s->head)) {
            /* TODO (codelab step 4): before the side effect, record what you are about to do:
             *     atomic_store(&s->journal, done + 1);                                        */
            cp(CP_AFTER_JOURNAL);
            slow();
            rs_dev_issue(d, &s->ring[done % RS_RING]);   /* the side effect: not idempotent */
            cp(CP_AFTER_ISSUE);
            slow();
            atomic_store(&s->done, done + 1);
            cp(CP_AFTER_DONE);
            /* TODO (codelab step 4): the request is counted, so clear the journal:
             *     atomic_store(&s->journal, 0);                                               */
            atomic_fetch_add(&s->c_ops, 1);
            hb_beat();                 /* progress: beat */
        }
        hb_beat();                     /* idle: nothing to do is not a hang */
        struct timespec ts;            /* wake every 20 ms to keep beating while idle */
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_nsec += 20000000;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        sem_timedwait_monotonic(&s->work, &ts);
    }
}
