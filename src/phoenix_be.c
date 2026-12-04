/*
 * Phoenix CAN back end: owns one CTU CAN FD core, moves frames between the core and the
 * shared-memory rings, and recovers from its own death without resetting the core.
 * See docs/DESIGN.md for the guarantee and the crash windows.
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
#include <sys/neutrino.h>
#include "ctucan_regs.h"
#include "phoenix_shm.h"
#include "phoenix_be.h"

/* RX read pointer: [27:16] of RX_POINTERS. On QEMU 8.2.2 it counts bytes (+4 per word read)
 * and the field is 12 bits wide (seen on the VM with tools/ctucan-rxptr). [I] On silicon it
 * may count words; ptr_unit is learned at run time, so either works. */
#define RPP(v)     (((v) >> 16) & 0xFFFu)
#define RPP_MASK   0xFFFu
#define TXBUF      0                 /* one frame in flight, always in TX buffer 0 */

struct be {
    struct ph_shm     *s;
    struct ctu_dev     dev;
    volatile uint8_t  *core;
    int                iid;
    const struct be_opts *o;
};

static void logf_(const struct be *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void logf_(const struct be *b, const char *fmt, ...)
{
    if (b->o->quiet) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "phoenix-be[%d] gen %u: ", getpid(), atomic_load(&b->s->generation));
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ---- Test-only crash points ----
 * PHOENIX_CRASH=<point>:<n> makes this process SIGKILL itself the n-th time it passes <point>,
 * so every crash window can be hit on purpose instead of waiting for a lucky kill -9. Each
 * restarted back end inherits the variable and dies again n passes later. Unset = no effect
 * (one predictable branch per point). See docs/DESIGN.md "Crash-point tests". */
enum { CP_NONE, CP_RX_AFTER_POP, CP_RX_AFTER_COUNT, CP_RX_BEFORE_COMMIT, CP_RX_AFTER_COMMIT,
       CP_TX_AFTER_FILL, CP_TX_AFTER_JOURNAL, CP_TX_AFTER_SEND, CP_COUNT };
static const char *const cp_names[CP_COUNT] = { "", "rx_after_pop", "rx_after_count", "rx_before_commit",
    "rx_after_commit", "tx_after_fill", "tx_after_journal", "tx_after_send" };
static int cp_point;                 /* CP_NONE unless PHOENIX_CRASH names a point */
static _Atomic unsigned long cp_left;

static void cp_init(void)
{
    const char *e = getenv("PHOENIX_CRASH"), *c;
    if (!e || !(c = strchr(e, ':'))) return;
    for (int i = 1; i < CP_COUNT; i++)
        if (strlen(cp_names[i]) == (size_t)(c - e) && strncmp(e, cp_names[i], (size_t)(c - e)) == 0) {
            unsigned long n = strtoul(c + 1, NULL, 0);
            if (n == 0) return;
            cp_left = n; cp_point = i;
            fprintf(stderr, "phoenix-be[%d]: TEST crash point %s every %lu pass(es)\n", getpid(), cp_names[i], n);
            return;
        }
    fprintf(stderr, "phoenix-be: unknown PHOENIX_CRASH '%s' (ignored)\n", e);
}

static inline void cp(int point)
{
    if (__builtin_expect(cp_point == point, 0) && atomic_fetch_sub(&cp_left, 1) == 1) {
        kill(getpid(), SIGKILL);     /* same as an outside kill -9, at an exact place */
        for (;;) pause();            /* kill() can return before the process is torn down: stop this
                                        thread here so it never runs past the crash point */
    }
}

static uint32_t rpp_now(struct be *b) { return RPP(ctu_rd(b->core, CTU_RX_POINTERS)); }

/* Decode a complete frame from its words: format, id, ts_l, ts_h, data... */
static void decode(const uint32_t *w, unsigned nwords, struct ctu_frame *f)
{
    uint32_t ff = w[0], id = nwords > 1 ? w[1] : 0;
    memset(f, 0, sizeof(*f));
    f->ide = (ff & CTU_FF_IDE) != 0;
    f->fdf = (ff & CTU_FF_FDF) != 0;
    f->brs = (ff & CTU_FF_BRS) != 0;
    f->rtr = (ff & CTU_FF_RTR) != 0;
    f->id  = f->ide ? (id & CTU_ID_EXT_MASK) : ((id >> CTU_ID_BASE_SHIFT) & 0x7FFu);
    f->len = ctu_dlc_to_len(CTU_FF_DLC(ff));
    if (!f->fdf && f->len > 8) f->len = 8;
    for (unsigned i = 4; i < nwords; i++)
        for (unsigned b = 0; b < 4; b++)
            if ((i - 4) * 4 + b < sizeof(f->data)) f->data[(i - 4) * 4 + b] = (uint8_t)(w[i] >> (8 * b));
}

/* Put a finished frame in the RX ring. Waits if the front end is behind. */
static void publish(struct be *b, const struct ctu_frame *f)
{
    struct ph_shm *s = b->s;
    uint64_t head = atomic_load_explicit(&s->rx_head, memory_order_relaxed);
    while (head - atomic_load_explicit(&s->rx_tail, memory_order_acquire) >= PH_RING) {
        sem_post(&s->rx_sem);
        usleep(200);
    }
    struct ph_slot *slot = &s->rx[head % PH_RING];
    slot->seq = head;
    slot->f = *f;
    cp(CP_RX_BEFORE_COMMIT);
    atomic_store_explicit(&s->rx_head, head + 1, memory_order_release);   /* commit point */
    cp(CP_RX_AFTER_COMMIT);
    atomic_store_explicit(&s->st_active, 0, memory_order_release);
    atomic_fetch_add(&s->c_rx, 1);
    sem_post(&s->rx_sem);
}

/* Pop one RX_DATA word straight into staging memory.
 * On x86 this is a single MOVS instruction: the MMIO read and the memory write belong to one
 * instruction, so a kill -9 cannot land between them (an interrupt or signal is taken only on an
 * instruction boundary; under KVM the MMIO-emulated MOVS also completes as a whole). A word that
 * left the FIFO is therefore always in shared memory. Elsewhere it is a load then a store, and a
 * kill between the two is detected and counted (see rx_recover). */
#if defined(__x86_64__) || defined(__i386__)
#define PH_READ_STORE_ATOMIC 1
static inline void pop_word(volatile uint8_t *core, uint32_t *dst)
{
    void *d = dst;
    const volatile void *src = core + CTU_RX_DATA;
    __asm__ volatile("movsl" : "+D"(d), "+S"(src) : : "memory");
}
#else
#define PH_READ_STORE_ATOMIC 0
static inline void pop_word(volatile uint8_t *core, uint32_t *dst) { *dst = ctu_rd(core, CTU_RX_DATA); }
#endif

/* Read the rest of a frame into staging, starting at word `from`. total = 0 if unknown yet. */
static void read_words(struct be *b, unsigned from)
{
    struct ph_shm *s = b->s;
    unsigned total = from > 0 ? CTU_FF_RWCNT(s->st_words[0]) + 1u : 0;
    for (unsigned i = from; total == 0 || i < total; i++) {
        uint32_t w;
        if (i < PH_STAGE_MAX) { pop_word(b->core, &s->st_words[i]); w = s->st_words[i]; }
        else w = ctu_rd(b->core, CTU_RX_DATA);             /* cannot happen for a valid frame */
        cp(CP_RX_AFTER_POP);
        atomic_store_explicit(&s->st_nwords, i + 1, memory_order_release);
        cp(CP_RX_AFTER_COUNT);
        if (i == 0) {
            total = CTU_FF_RWCNT(w) + 1u;
            if (atomic_load(&s->ptr_unit) == 0) {
                uint32_t step = (rpp_now(b) - atomic_load(&s->st_start_ptr)) & RPP_MASK;
                if (step == 1 || step == 4) atomic_store(&s->ptr_unit, step);
            }
        }
    }
    if (total > PH_STAGE_MAX) total = PH_STAGE_MAX;
    struct ctu_frame f;
    decode(s->st_words, total, &f);
    publish(b, &f);
}

static void rx_drain(struct be *b)
{
    struct ph_shm *s = b->s;
    uint32_t st = ctu_rd(b->core, CTU_STATUS);
    if (st & CTU_ST_DOR) {
        atomic_fetch_add(&s->c_overrun, 1);
        ctu_wr(b->core, CTU_COMMAND, CTU_CMD_CDO);
    }
    while (ctu_rx_pending(b->core) > 0) {
        atomic_store_explicit(&s->st_seq, atomic_load(&s->rx_head), memory_order_relaxed);
        atomic_store_explicit(&s->st_start_ptr, rpp_now(b), memory_order_relaxed);
        atomic_store_explicit(&s->st_nwords, 0, memory_order_relaxed);
        atomic_store_explicit(&s->st_active, 1, memory_order_release);
        read_words(b, 0);
    }
}

/* At start: finish or account for a frame whose read was cut short by our death. */
static void rx_recover(struct be *b)
{
    struct ph_shm *s = b->s;
    if (!atomic_load_explicit(&s->st_active, memory_order_acquire)) return;
    if (atomic_load(&s->rx_head) != atomic_load(&s->st_seq)) {   /* published, then died */
        atomic_store(&s->st_active, 0);
        return;
    }
    unsigned n = atomic_load(&s->st_nwords), unit = atomic_load(&s->ptr_unit);
    uint32_t moved = (rpp_now(b) - atomic_load(&s->st_start_ptr)) & RPP_MASK;
    if (unit == 0) unit = 4;   /* first frame never got as far as learning it: QEMU value */
    unsigned consumed = moved / unit;

    if (consumed == n) {                                   /* staging is the whole truth */
        if (n == 0) { atomic_store(&s->st_active, 0); return; }
        logf_(b, "resuming a frame cut after %u word(s)", n);
        atomic_fetch_add(&s->c_rx_resumed, 1);
        read_words(b, n);
        return;
    }
    if (consumed == n + 1 && PH_READ_STORE_ATOMIC) {       /* word popped and stored, count not yet bumped */
        atomic_store(&s->st_nwords, consumed);
        logf_(b, "resuming a frame cut after %u word(s) (last word already in staging)", consumed);
        atomic_fetch_add(&s->c_rx_resumed, 1);
        read_words(b, consumed);
        return;
    }
    if (consumed == n + 1 && n >= 1) {                     /* one word read but not stored */
        unsigned total = CTU_FF_RWCNT(s->st_words[0]) + 1u;
        for (unsigned i = consumed; i < total; i++) (void)ctu_rd(b->core, CTU_RX_DATA);
        logf_(b, "frame lost: killed between a FIFO read and its store (word %u of %u)", n + 1, total);
        atomic_fetch_add(&s->c_rx_lost, 1);
        atomic_store(&s->st_active, 0);
        return;
    }
    /* Header word lost, or state we can't explain: flush the FIFO and count it all. */
    unsigned pending = ctu_rx_pending(b->core);
    ctu_wr(b->core, CTU_COMMAND, CTU_CMD_RRB);
    logf_(b, "RX state unclear (staged %u, consumed %u): flushed FIFO, %u frame(s) lost", n, consumed, pending + 1);
    atomic_fetch_add(&s->c_rx_lost, pending + 1);
    atomic_store(&s->st_active, 0);
}

/* ---- TX ---- */

static unsigned tx_state(struct be *b) { return CTU_TXS_STATE(ctu_rd(b->core, CTU_TX_STATUS), TXBUF); }

/* Wait until the buffer leaves READY/TRANSMITTING. QEMU finishes inside the TX_COMMAND write. */
static unsigned tx_wait(struct be *b)
{
    unsigned st;
    for (int i = 0; ; i++) {
        st = tx_state(b);
        if (st != CTU_TXS_RDY && st != CTU_TXS_TRAN && st != CTU_TXS_ABTP) return st;
        if (i > 100) usleep(100);
    }
}

static void tx_one(struct be *b, uint64_t seq, const struct ctu_frame *f)
{
    struct ph_shm *s = b->s;
    for (;;) {
        unsigned st = tx_state(b);
        if (st != CTU_TXS_ETY) ctu_wr(b->core, CTU_TX_COMMAND, CTU_TXC_TXCE | CTU_TXC_TXB(TXBUF));
        if (ctu_fill(b->core, TXBUF, f) != 0) { usleep(1000); continue; }
        cp(CP_TX_AFTER_FILL);
        atomic_store_explicit(&s->tx_journal, (seq << 4) | (TXBUF + 1), memory_order_release);
        cp(CP_TX_AFTER_JOURNAL);
        ctu_wr(b->core, CTU_TX_COMMAND, CTU_TXC_TXCR | CTU_TXC_TXB(TXBUF));
        st = tx_wait(b);
        if (st == CTU_TXS_TOK) { cp(CP_TX_AFTER_SEND); break; }
        atomic_fetch_add(&s->c_tx_errors, 1);              /* ERR/ABT: try again */
        usleep(1000);
    }
    atomic_store_explicit(&s->tx_done, seq + 1, memory_order_release);
    atomic_fetch_add(&s->c_tx, 1);
}

/* At start: was the frame in flight sent? */
static void tx_recover(struct be *b)
{
    struct ph_shm *s = b->s;
    uint64_t j = atomic_load_explicit(&s->tx_journal, memory_order_acquire);
    uint64_t done = atomic_load(&s->tx_done);
    if ((j & 0xF) == 0 || (j >> 4) != done) return;        /* nothing in flight */
    unsigned st = tx_wait(b);
    if (st == CTU_TXS_TOK) {
        atomic_store_explicit(&s->tx_done, done + 1, memory_order_release);
        atomic_fetch_add(&s->c_tx, 1);
        atomic_fetch_add(&s->c_tx_recovered_tok, 1);
        logf_(b, "TX seq %llu was sent before the crash: marked done, not resent", (unsigned long long)done);
    } else {
        atomic_fetch_add(&s->c_tx_resent, 1);
        logf_(b, "TX seq %llu never left (buffer state %u): sending it again", (unsigned long long)done, st);
    }
}

static void *tx_thread(void *arg)
{
    struct be *b = arg;
    struct ph_shm *s = b->s;
    for (;;) {
        uint64_t done = atomic_load_explicit(&s->tx_done, memory_order_relaxed);
        if (done == atomic_load_explicit(&s->tx_head, memory_order_acquire)) {
            struct timespec to;
            clock_gettime(CLOCK_REALTIME, &to);
            to.tv_nsec += 10000000; if (to.tv_nsec >= 1000000000) { to.tv_sec++; to.tv_nsec -= 1000000000; }
            sem_timedwait(&s->tx_sem, &to);
            continue;
        }
        struct ctu_frame f = s->tx[done % PH_RING].f;
        tx_one(b, done, &f);
    }
    return NULL;
}

int be_run(struct ph_shm *s, const struct be_opts *o)
{
    struct be b = { .s = s, .iid = -1, .o = o };
    cp_init();
    uint32_t gen = atomic_fetch_add(&s->generation, 1) + 1;
    atomic_store(&s->be_state, PH_BE_RECOVERING);
    atomic_store(&s->be_pid, getpid());
    atomic_store(&s->be_start_ns, ph_now_ns());

    if (ctu_open_flags(&b.dev, pci_attachFlags_e_OWNER | pci_attachFlags_e_MULTI) != 0 || o->core >= b.dev.ncores) {
        fprintf(stderr, "phoenix-be: no CTU core %d\n", o->core);
        return 1;
    }
    b.core = b.dev.core[o->core];
    /* Make sure the staging words are mapped writable before any MOVS targets them (adding 0
     * changes nothing): a page fault after the MMIO read would re-run the instruction. */
    for (unsigned i = 0; i < PH_STAGE_MAX; i++) __atomic_fetch_add(&s->st_words[i], 0, __ATOMIC_RELAXED);

    uint32_t mode = ctu_rd(b.core, CTU_MODE);
    if (o->reset_always || !(mode & CTU_SET_ENA)) {
        /* A conventional driver start (or the first start): reset and enable. Anything in the
         * FIFO or the TX buffers is gone. */
        if (ctu_reset(b.core) != 0) { fprintf(stderr, "phoenix-be: core reset failed\n"); return 1; }
        ctu_enable(b.core, true);
        atomic_store(&s->st_active, 0);
        atomic_store(&s->tx_journal, 0);
        atomic_fetch_add(&s->c_core_resets, 1);
        logf_(&b, "core reset and enabled");
    } else {
        logf_(&b, "core already enabled: recovering without reset (FIFO holds %u frame(s))", ctu_rx_pending(b.core));
#ifndef PH_MUTANT_NO_RECOVERY   /* test-only mutant: proves the crash-point tests catch a missing recovery */
        tx_recover(&b);
        rx_recover(&b);
#else
        atomic_store(&s->st_active, 0);
#endif
    }
    (void)gen;

    ctu_wr(b.core, CTU_INT_ENA_CLR, CTU_INT_ALL);
    ctu_wr(b.core, CTU_INT_STAT, CTU_INT_RXI | CTU_INT_DOI | CTU_INT_RXFI);
    ctu_wr(b.core, CTU_INT_ENA_SET, CTU_INT_RXI | CTU_INT_DOI);
    if (b.dev.irq >= 0) {
        struct sigevent ev;
        SIGEV_INTR_INIT(&ev);
        b.iid = InterruptAttachEvent(b.dev.irq, &ev, _NTO_INTR_FLAGS_TRK_MSK);
        if (b.iid == -1) logf_(&b, "InterruptAttachEvent(%d): %s; polling instead", b.dev.irq, strerror(errno));
    }

    pthread_t tt;
    if (pthread_create(&tt, NULL, tx_thread, &b) != 0) { fprintf(stderr, "phoenix-be: tx thread failed\n"); return 1; }

    /* Serving from here: the backlog drain below is ordinary service, not recovery. */
    atomic_store(&s->be_ready_ns, ph_now_ns());
    atomic_store(&s->be_state, PH_BE_SERVING);
    logf_(&b, "serving (recovery took %.3f ms)",
          (double)(atomic_load(&s->be_ready_ns) - atomic_load(&s->be_start_ns)) / 1e6);
    rx_drain(&b);

    for (;;) {
        if (b.iid != -1) {
            uint64_t t = 2000000;                           /* 2 ms safety net for lost edges */
            TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_INTR, NULL, &t, NULL);
            if (InterruptWait(0, NULL) == 0) atomic_fetch_add(&s->c_irqs, 1);
            ctu_wr(b.core, CTU_INT_STAT, CTU_INT_RXI | CTU_INT_DOI | CTU_INT_RXFI);
            rx_drain(&b);
            InterruptUnmask(b.dev.irq, b.iid);
        } else {
            rx_drain(&b);
            usleep(200);
        }
    }
    return 0;
}
