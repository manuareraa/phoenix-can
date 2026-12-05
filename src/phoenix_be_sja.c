/*
 * Phoenix CAN back end for an NXP SJA1000 (classic CAN, PeliCAN mode): the second controller.
 * Same shared memory, same front end, same clients and tests as the CTU CAN FD back end; only the
 * hardware half differs. See docs/SJA1000.md.
 *
 * Exactly-once here does not come from "ask the device" after the fact, as on the CTU core. It
 * comes from two facts about the SJA1000:
 *  - RX: reading the receive buffer does not consume the frame; only the RRB command does. So a
 *    frame is copied into the next ring slot first (a kill there leaves it in the FIFO, and the next
 *    back end copies it again), and then RRB and the ring commit happen together.
 *  - TX: a frame is written into the TX buffer first (a kill there sends nothing), and then TR and
 *    a journal entry ("TR given for frame seq") happen together. The frame counts as done only when
 *    the controller says the transmission completed (SR.TCS). A later back end that finds the journal
 *    entry waits for the TX buffer, then reads TCS: completed means done, not completed (aborted, or
 *    lost to a reset) means send it again. So a frame the bus never took is never marked done.
 * "Together" means inside one InterruptDisable()/InterruptEnable() section of two instructions (an
 * OUT and a store). A kill -9 of a thread running on another CPU reaches it through an
 * inter-processor interrupt, and a thread with interrupts disabled takes no interrupt, so the kill
 * lands before the section or after it, never inside [I: the reasoning; scripts/sja1000.sh tests it
 * directly by widening the section to 2 ms and killing at random, with and without the
 * InterruptDisable]. Unlike the CTU back end's MOVS trick, nothing here depends on x86 instruction
 * semantics, but it does rest on how the QNX kernel delivers a kill to a thread on another CPU,
 * which QNX does not document [I: tested on x86_64, one 4-vCPU KVM guest].
 *
 * Kept deliberately smaller than phoenix_be.c: no crash-loop guard or escalation ladder. It does take
 * the serving lock (acquire()), so a second copy waits instead of driving the chip too, but nothing
 * here tests it as a hot standby.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <unistd.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <hw/inout.h>
#include <fsp/plms.h>
#include "sja1000.h"
#include "phoenix_shm.h"
#include "phoenix_be.h"

/* Test builds (scripts/sja1000.sh), never used by the default build:
 *  -DPH_SJA_WINDOW_US=n  spin n microseconds inside each section, so random kills often arrive
 *                        while a section is running (a wide target for the kill).
 *  -DPH_SJA_NO_IRQOFF    leave out InterruptDisable/Enable: the negative control for the above.
 *  -DPH_SJA_SPLIT        put a crash point (in_section) between the two halves, without
 *                        InterruptDisable: shows what the section protects (RX loss, TX duplicate). */
#if defined(PH_SJA_NO_IRQOFF) || defined(PH_SJA_SPLIT)
#define SEC_BEGIN() do { } while (0)
#define SEC_END()   do { } while (0)
#else
#define SEC_BEGIN() InterruptDisable()
#define SEC_END()   InterruptEnable()
#endif

struct sbe {
    struct ph_shm        *s;
    struct sja_dev        dev;
    const struct be_opts *o;
    _Atomic uint64_t      tx_alive;
    sem_t                 tx_go;
};

static void logf_(const struct sbe *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void logf_(const struct sbe *b, const char *fmt, ...)
{
    if (b->o->quiet) return;
    char line[256];
    int n = snprintf(line, sizeof line, "phoenix-be-sja[%d] gen %u: ", getpid(), atomic_load(&b->s->generation));
    va_list ap;
    va_start(ap, fmt);
    if (n > 0 && n < (int)sizeof line) vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);
    size_t l = strnlen(line, sizeof line - 2);
    line[l] = '\n'; line[l + 1] = 0;
    fputs(line, stderr);
}

/* ---- Test-only crash points (same PHOENIX_CRASH=<point>:<n> contract as phoenix_be.c) ---- */
enum { CP_NONE, CP_RX_BEFORE_COMMIT, CP_RX_AFTER_COMMIT, CP_TX_AFTER_FILL, CP_TX_AFTER_SEND, CP_IN_SECTION,
       CP_BE_START, CP_TX_AFTER_DONE, CP_COUNT };
__attribute__((unused)) static const char *const cp_names[CP_COUNT] = { "", "rx_before_commit", "rx_after_commit", "tx_after_fill",
    "tx_after_send", "in_section", "be_start", "tx_after_done" };
static int cp_point;
static _Atomic unsigned long cp_left;

static void cp_init(void)
{
#ifdef PH_FAULT_HOOKS
    const char *e = getenv("PHOENIX_CRASH"), *c;
    if (!e || !(c = strchr(e, ':'))) return;
    for (int i = 1; i < CP_COUNT; i++)
        if (strlen(cp_names[i]) == (size_t)(c - e) && strncmp(e, cp_names[i], (size_t)(c - e)) == 0) {
            unsigned long n = strtoul(c + 1, NULL, 0);
            if (n == 0) return;
            cp_left = n; cp_point = i;
            fprintf(stderr, "phoenix-be-sja[%d]: TEST crash point %s every %lu pass(es)\n", getpid(), cp_names[i], n);
            return;
        }
    fprintf(stderr, "phoenix-be-sja: unknown crash point '%s' (ignored)\n", e);
#else
    if (getenv("PHOENIX_CRASH")) fprintf(stderr, "phoenix-be-sja: PHOENIX_CRASH ignored (FAULT=0 build)\n");
#endif
}

static inline void cp(int point)
{
    if (__builtin_expect(cp_point == point, 0) && atomic_fetch_sub(&cp_left, 1) == 1) {
        kill(getpid(), SIGKILL);
        for (;;) pause();
    }
}

#ifdef PH_SJA_WINDOW_US
static uint64_t win_cycles;
static inline void window(void)
{
    uint64_t t0 = ClockCycles();
    while (ClockCycles() - t0 < win_cycles) __asm__ volatile("" ::: "memory");
}
#else
static inline void window(void) { }
#endif

/* ---- QPLMS heartbeat: beats only while the TX thread is also moving (as in phoenix_be.c) ---- */
static fsp_plms_HandleType *hb_hdl;
static uint64_t hb_last_ns, hb_last_tx;
static void hb_beat(struct sbe *b)
{
    if (!hb_hdl) return;
    uint64_t now = ph_now_ns();
    if (now - hb_last_ns < 20000000ull) return;
    uint64_t tx = atomic_load_explicit(&b->tx_alive, memory_order_relaxed);
    if (tx == hb_last_tx) return;
    hb_last_tx = tx; hb_last_ns = now;
    if (fsp_plms_WatchdogHeartbeat(hb_hdl) != FSP_PLMS_STATUS_EOK) atomic_fetch_add(&b->s->c_hb_fail, 1);
}

/* ---- RX ---- */
static void rx_drain(struct sbe *b)
{
    struct ph_shm *s = b->s;
    uint8_t sr = sja_rd(&b->dev, SJA_SR);
    if (sr & SJA_SR_DOS) {                  /* the 64-byte FIFO filled up: frames lost in hardware */
        atomic_fetch_add(&s->c_overrun, 1);
        sja_wr(&b->dev, SJA_CMR, SJA_CMR_CDO);
    }
    while (sja_rd(&b->dev, SJA_SR) & SJA_SR_RBS) {
        uint64_t head = atomic_load_explicit(&s->rx_head, memory_order_relaxed);
        while (head - atomic_load_explicit(&s->rx_tail, memory_order_acquire) >= PH_RING) {
            sem_post(&s->rx_sem);           /* front end behind: back-pressure, keep beating */
            hb_beat(b);
            usleep(200);
        }
        uint8_t raw[SJA_FRAME_BYTES];
        sja_peek_raw(&b->dev, raw);         /* not consumed: still at the head of the FIFO */
        struct ph_slot *slot = &s->rx[head % PH_RING];
        slot->seq = head;
        sja_decode(raw, &slot->f);
        atomic_thread_fence(memory_order_release);
        cp(CP_RX_BEFORE_COMMIT);            /* a kill here: the next back end copies it again */
        SEC_BEGIN();
        out8(b->dev.io + SJA_CMR, SJA_CMR_RRB);                               /* consume */
        window();
#ifdef PH_SJA_SPLIT
        cp(CP_IN_SECTION);                  /* control: released but not committed = lost */
#endif
        atomic_store_explicit(&s->rx_head, head + 1, memory_order_release);   /* commit */
        SEC_END();
        cp(CP_RX_AFTER_COMMIT);
        atomic_fetch_add(&s->c_rx, 1);
        sem_post(&s->rx_sem);
        hb_beat(b);
    }
}

/* ---- TX ---- */
/* Wait for SR.TBS (TX buffer free). limit_ns 0 waits for ever (the TX thread: only TX waits, RX
 * goes on). Returns 1 free, 0 timed out, -1 the controller is in reset mode: a bus-off put it there
 * by itself, and TBS/TCS say nothing about the frame then. MOD is read before SR, and the caller
 * reads MOD again after SR, so a bus-off between the two reads is still seen. */
static int tx_wait_free(struct sbe *b, uint64_t limit_ns)
{
    uint64_t t0 = ph_now_ns();
    for (int i = 0; ; i++) {
        if (sja_rd(&b->dev, SJA_MOD) & SJA_MOD_RM) return -1;
        if (sja_rd(&b->dev, SJA_SR) & SJA_SR_TBS) return 1;
        atomic_fetch_add_explicit(&b->tx_alive, 1, memory_order_relaxed);
        if (limit_ns && ph_now_ns() - t0 > limit_ns) return 0;
        if (i > 100) usleep(100);
    }
}

/* Bus-off: the SJA1000 went to reset mode by itself. Leave reset mode; the chip then waits for
 * 128 x 11 recessive bits before it takes part in the bus again. The TX buffer is not written while
 * in reset mode (its addresses are the acceptance filter then). Sleeps 1 ms, so a bus that stays
 * bad costs a little CPU, not a spinning thread. [I: not tested; QEMU's bus never goes bus-off] */
static void tx_bus_off(struct sbe *b)
{
    static uint64_t last_log_ns;
    uint64_t now = ph_now_ns();
    if (now - last_log_ns > 1000000000ull) {
        logf_(b, "controller in reset mode (bus-off?): leaving reset mode; the frame in flight, if any, is sent again");
        last_log_ns = now;
    }
    sja_wr(&b->dev, SJA_MOD, sja_rd(&b->dev, SJA_MOD) & ~SJA_MOD_RM);
    nanosleep(&(struct timespec){ 0, 1000000 }, NULL);
}

/* The journal says TR was given for frame seq: tx_journal = seq + 1 (0: nothing in flight). Wait
 * for the TX buffer (at most limit_ns, 0 = no limit), then decide from TCS. Returns 1 if the frame
 * was sent and is now done, 0 if it must be sent again, -1 if the wait timed out (still in flight;
 * the journal is left as it is). */
static int tx_confirm(struct sbe *b, uint64_t seq, uint64_t limit_ns)
{
    struct ph_shm *s = b->s;
    int w = tx_wait_free(b, limit_ns);
    if (w == 0) return -1;
    uint8_t sr = sja_rd(&b->dev, SJA_SR);
    if (w < 0 || (sja_rd(&b->dev, SJA_MOD) & SJA_MOD_RM)) {   /* bus-off: not completed */
        atomic_store_explicit(&s->tx_journal, 0, memory_order_release);
        tx_bus_off(b);
        return 0;
    }
    if (!(sr & SJA_SR_TCS)) {               /* aborted or lost: not on the bus */
        atomic_store_explicit(&s->tx_journal, 0, memory_order_release);
        return 0;
    }
    atomic_store_explicit(&s->tx_done, seq + 1, memory_order_release);        /* commit */
    cp(CP_TX_AFTER_DONE);                   /* a kill here: the stale journal names a done frame */
    atomic_store_explicit(&s->tx_journal, 0, memory_order_release);
    return 1;
}

/* At start, before any reset, in the main thread: settle a frame a dead back end gave TR for. The
 * wait is bounded: on a bus where nobody ACKs, the chip retries the frame for ever and TBS never
 * comes back, and the main thread must go on to serve RX and beat the heartbeat. After 20 ms ask
 * the chip to abort (CMR.AT cancels the frame unless it is on the wire right now; TCS then says
 * which), and wait 20 ms more. */
static void tx_recover(struct sbe *b)
{
    struct ph_shm *s = b->s;
    uint64_t done = atomic_load(&s->tx_done), j = atomic_load(&s->tx_journal);
    if (j != done + 1) { atomic_store(&s->tx_journal, 0); return; }   /* nothing in flight, or already done */
    int r = tx_confirm(b, done, 20000000);
    if (r < 0) {
        sja_wr(&b->dev, SJA_CMR, SJA_CMR_AT);
        r = tx_confirm(b, done, 20000000);
    }
    if (r > 0) { atomic_fetch_add(&s->c_tx_recovered_tok, 1); logf_(b, "TX seq %llu was sent before the last back end died: marked done", (unsigned long long)done); }
    else if (r == 0) { atomic_fetch_add(&s->c_tx_resent, 1); logf_(b, "TX seq %llu was not completed: it will be sent again", (unsigned long long)done); }
    else {
        atomic_store(&s->tx_journal, 0);
        atomic_fetch_add(&s->c_tx_resent, 1);
        logf_(b, "TX seq %llu: TX buffer still busy 40 ms after an abort request: it will be sent again "
              "(a duplicate if the chip still completes the old one)", (unsigned long long)done);
    }
}

static void tx_one(struct sbe *b, uint64_t seq, const struct ctu_frame *f)
{
    struct ph_shm *s = b->s;
    if (!sja_frame_ok(f)) {                 /* CAN FD or > 8 bytes: this controller cannot send it */
        atomic_fetch_add(&s->c_tx_errors, 1);
        logf_(b, "TX seq %llu dropped: CAN FD or %u data bytes on a classic CAN controller",
              (unsigned long long)seq, f->len);
        atomic_store_explicit(&s->tx_done, seq + 1, memory_order_release);
        return;
    }
    while (tx_wait_free(b, 0) < 0) tx_bus_off(b);   /* normally free already: each frame is confirmed below */
    sja_fill(&b->dev, f);
    cp(CP_TX_AFTER_FILL);                   /* a kill here: nothing sent, the next back end refills */
    SEC_BEGIN();
    out8(b->dev.io + SJA_CMR, SJA_CMR_TR);                                    /* send */
    window();
#ifdef PH_SJA_SPLIT
    cp(CP_IN_SECTION);                      /* control: sent but not journaled = sent twice */
#endif
    atomic_store_explicit(&s->tx_journal, seq + 1, memory_order_release);     /* journal */
    SEC_END();
    cp(CP_TX_AFTER_SEND);                   /* a kill here: the next back end confirms from TCS */
    if (tx_confirm(b, seq, 0) > 0) atomic_fetch_add(&s->c_tx, 1);
    else { atomic_fetch_add(&s->c_tx_resent, 1); logf_(b, "TX seq %llu not completed (TCS clear or bus-off): sending it again", (unsigned long long)seq); }
}

static void *tx_thread(void *arg)
{
    struct sbe *b = arg;
    struct ph_shm *s = b->s;
    while (sem_wait(&b->tx_go) == -1) ;
    if (PH_IO_PRIV() == -1) { perror("phoenix-be-sja: TX ThreadCtl(IO)"); exit(1); }
    for (;;) {
        atomic_fetch_add_explicit(&b->tx_alive, 1, memory_order_relaxed);
        uint64_t done = atomic_load_explicit(&s->tx_done, memory_order_relaxed);
        if (done == atomic_load_explicit(&s->tx_head, memory_order_acquire)) {
            struct timespec to = ph_deadline(10000000);
            sem_timedwait_monotonic(&s->tx_sem, &to);
            continue;
        }
        struct ctu_frame f = s->tx[done % PH_RING].f;
        tx_one(b, done, &f);
    }
    return NULL;
}

static int acquire(struct sbe *b)
{
    int odd = 0;
    for (;;) {
        struct timespec to = ph_deadline(20000000);
        int e = pthread_mutex_timedlock_monotonic(&b->s->be_lock, &to);
        if (e == 0) return 0;
        if (e == EOWNERDEAD) { pthread_mutex_consistent(&b->s->be_lock); return 0; }
        if (e != ETIMEDOUT) {   /* transient EINVAL right after the holder dies: see be_acquire in phoenix_be.c */
            if (++odd == 1) logf_(b, "serving lock: %s (retrying)", strerror(e));
            if (odd > 50) { logf_(b, "serving lock: %s, giving up", strerror(e)); return -1; }
            nanosleep(&(struct timespec){ 0, 1000000 }, NULL);
            continue;
        }
        if (hb_hdl) fsp_plms_WatchdogHeartbeat(hb_hdl);
    }
}

int be_run_sja(struct ph_shm *s, const struct be_opts *o)
{
    struct sbe b = { .s = s, .o = o };
    cp_init();
#ifdef PH_SJA_WINDOW_US
    win_cycles = SYSPAGE_ENTRY(qtime)->cycles_per_sec / 1000000u * PH_SJA_WINDOW_US;
    fprintf(stderr, "phoenix-be-sja: TEST build: %u us window inside each section%s\n", (unsigned)PH_SJA_WINDOW_US,
#ifdef PH_SJA_NO_IRQOFF
            ", WITHOUT InterruptDisable (negative control)"
#else
            ", with InterruptDisable"
#endif
            );
#endif
#ifdef PH_SJA_SPLIT
    fprintf(stderr, "phoenix-be-sja: TEST build: sections split by crash point in_section, no InterruptDisable (negative control)\n");
#endif
    hb_hdl = fsp_plms_Connect(NULL, FSP_PLMS_SETUP_PROCESS_HB);
    hb_last_ns = ph_now_ns();
    /* No page fault may happen inside a section (interrupts are off there): lock every page now. */
    if (mlockall(MCL_CURRENT | MCL_FUTURE) == -1) logf_(&b, "WARNING: mlockall: %s", strerror(errno));
    sem_init(&b.tx_go, 0, 0);
    pthread_t tt;
    if (pthread_create(&tt, NULL, tx_thread, &b) != 0) { fprintf(stderr, "phoenix-be-sja: tx thread failed\n"); return 1; }
    if (sja_open(&b.dev) != 0) return 1;
    if (acquire(&b) != 0) { sleep(1); return 1; }
    atomic_fetch_add(&s->generation, 1);
    atomic_store(&s->be_state, PH_BE_RECOVERING);
    atomic_store(&s->be_pid, getpid());
    atomic_store(&s->be_sw_version, PH_BE_SW_VERSION);
    atomic_store(&s->be_start_ns, ph_now_ns());
    trace_logf(PH_TRACE_BE_START, "phx be start pid %d gen %u", getpid(), (unsigned)atomic_load(&s->generation));
    cp(CP_BE_START);
    /* Touch the shared words the sections store to (adding 0 changes nothing), so they are mapped. */
    __atomic_fetch_add(&s->rx_head, 0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s->tx_done, 0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s->tx_journal, 0, __ATOMIC_RELAXED);

    if (o->reset_always || !sja_enabled(&b.dev) || !atomic_load(&s->core_init)) {
        /* A frame given TR by a dead back end: settle it before the reset can abort it. */
        if (sja_enabled(&b.dev) && atomic_load(&s->core_init)) tx_recover(&b);
        else atomic_store(&s->tx_journal, 0);
        int stale = sja_init(&b.dev);
        if (stale < 0) return 1;
        atomic_fetch_add(&s->c_core_resets, 1);
        atomic_store(&s->core_init, 1);
        logf_(&b, "SJA1000 at port 0x%llx reset and enabled (%d stale frame(s) released)",
              (unsigned long long)b.dev.io_phys, stale);
    } else {
        /* RX needs no repair: a frame copied but not committed is still in the FIFO. TX: a frame
         * given TR is settled from the journal and TCS. */
        tx_recover(&b);
        logf_(&b, "controller already enabled: kept as it is, RX FIFO %s, TX buffer %s",
              (sja_rd(&b.dev, SJA_SR) & SJA_SR_RBS) ? "has frames" : "empty",
              (sja_rd(&b.dev, SJA_SR) & SJA_SR_TBS) ? "free" : "busy");
    }
    sem_post(&b.tx_go);
    atomic_store(&s->be_ready_ns, ph_now_ns());
    atomic_store(&s->be_state, PH_BE_SERVING);
    trace_logf(PH_TRACE_BE_SERVING, "phx be serving pid %d gen %u", getpid(), (unsigned)atomic_load(&s->generation));
    logf_(&b, "serving (recovery took %.3f ms)",
          (double)(atomic_load(&s->be_ready_ns) - atomic_load(&s->be_start_ns)) / 1e6);
    for (;;) {
        hb_beat(&b);
        rx_drain(&b);
        usleep(200);
    }
    return 0;
}
