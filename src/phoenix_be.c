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
#include <stdint.h>
#include <sys/procmgr.h>
#include <secpol/secpol.h>
#include <fsp/plms.h>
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
    _Atomic uint64_t   tx_alive;     /* +1 when the TX thread makes progress (see tx_alive_hw) */
    sem_t              tx_go;        /* posted once this back end is serving (the TX thread is made early) */
    uint32_t           rx_mem_words; /* RX buffer size in words (CTU_RX_MEM_INFO), read at start */
    struct ctu_timing  tm;           /* bit timing the options ask for (checked at start) */
    uint64_t           fc_next_ns;   /* next fault-confinement sample */
    int                fc_first;     /* the first sample of this process */
    int                ewl_last;     /* STATUS.EWL at the last sample */
};

/* ---- bit-timing options (shared by phoenix-be and ctucan-mono) ---- */
int be_opt_timing(struct be_opts *o, int opt, const char *arg)
{
    char *end = NULL;
    unsigned long v = strtoul(arg, &end, 0);
    if (!arg[0] || *end || v > 0xFFFFFFFFul) return -1;
    switch (opt) {
    case 'b': o->nom_bps = (uint32_t)v; return 1;
    case 'd': o->data_bps = (uint32_t)v; return 1;
    case 'k': o->clk_hz = (uint32_t)v; return 1;
    case 'T': o->ts_hz = (uint32_t)v; return 1;
    }
    return 0;
}

static int be_timing(const struct be_opts *o, struct ctu_timing *t)
{
    return ctu_timing_calc(o->clk_hz ? o->clk_hz : CTU_DEFAULT_CLK_HZ,
                           o->nom_bps ? o->nom_bps : CTU_DEFAULT_NOM_BPS,
                           o->data_bps ? o->data_bps : CTU_DEFAULT_DATA_BPS, 0, 0, t);
}

int be_opts_check_timing(const struct be_opts *o)
{
    struct ctu_timing t;
    int r = be_timing(o, &t);
    if (r) fprintf(stderr, "phoenix: bit timing refused: clock %u Hz, %u / %u bit/s: %s\n",
                   o->clk_hz ? o->clk_hz : CTU_DEFAULT_CLK_HZ, o->nom_bps ? o->nom_bps : CTU_DEFAULT_NOM_BPS,
                   o->data_bps ? o->data_bps : CTU_DEFAULT_DATA_BPS,
                   r == -ERANGE ? "rate above the limit (nominal 1 Mbit/s, data 8 Mbit/s)" :
                   r == -ENOTSUP ? "no exact prescaler / bit-time split (rates are never rounded)" :
                   "invalid (zero, or data rate below nominal, or sample point out of range)");
    return r;
}

static void logf_(const struct be *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void logf_(const struct be *b, const char *fmt, ...)
{
    if (b->o->quiet) return;
    char line[256];                  /* one fputs per line: RX and TX threads both log */
    int n = snprintf(line, sizeof line, "phoenix-be[%d] gen %u: ", getpid(), atomic_load(&b->s->generation));
    va_list ap;
    va_start(ap, fmt);
    if (n > 0 && n < (int)sizeof line) vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);
    size_t l = strnlen(line, sizeof line - 2);
    line[l] = '\n'; line[l + 1] = 0;
    fputs(line, stderr);
}

/* ---- Test-only crash points ----
 * PHOENIX_CRASH=<point>:<n> makes this process SIGKILL itself the n-th time it passes <point>,
 * so every crash window can be hit on purpose instead of waiting for a lucky kill -9. Each
 * restarted back end inherits the variable and dies again n passes later. Unset = no effect
 * (one predictable branch per point). See docs/DESIGN.md "Crash-point tests".
 * PHOENIX_HANG=<point>:<n> is the same, but the thread spins forever at that point instead of
 * dying (a livelock model): nothing kills it, so only a watchdog (QPLMS) can recover it. */
enum { CP_NONE, CP_RX_AFTER_POP, CP_RX_AFTER_COUNT, CP_RX_BEFORE_COMMIT, CP_RX_AFTER_COMMIT,
       CP_TX_AFTER_FILL, CP_TX_AFTER_JOURNAL, CP_TX_AFTER_SEND, CP_RX_DROP_MID, CP_BE_START, CP_COUNT };
static const char *const cp_names[CP_COUNT] = { "", "rx_after_pop", "rx_after_count", "rx_before_commit",
    "rx_after_commit", "tx_after_fill", "tx_after_journal", "tx_after_send", "rx_drop_mid", "be_start" };
static int cp_point;                 /* CP_NONE unless PHOENIX_CRASH or PHOENIX_HANG names a point */
static int cp_hang;                  /* 1: spin at the point instead of dying */
static _Atomic unsigned long cp_left;

/* The fault hooks (crash, hang, poison) are compiled in only when PH_FAULT_HOOKS is defined. The
 * Makefile defines it by default because every test needs them; `make FAULT=0` builds a back end
 * with no hooks at all, and that build says so if someone sets one of the variables. */
static int fault_hooks_off(void)
{
#ifdef PH_FAULT_HOOKS
    return 0;
#else
    static const char *const v[] = { "PHOENIX_CRASH", "PHOENIX_HANG", "PHOENIX_POISON_ID" };
    for (unsigned i = 0; i < sizeof v / sizeof v[0]; i++)
        if (getenv(v[i])) fprintf(stderr, "phoenix-be: %s ignored: fault hooks are not in this build (FAULT=0)\n", v[i]);
    return 1;
#endif
}

static void cp_init(void)
{
    if (fault_hooks_off()) return;
    const char *e = getenv("PHOENIX_CRASH"), *c;
    if (!e || !*e) { e = getenv("PHOENIX_HANG"); cp_hang = 1; }
    if (!e || !(c = strchr(e, ':'))) return;
    for (int i = 1; i < CP_COUNT; i++)
        if (strlen(cp_names[i]) == (size_t)(c - e) && strncmp(e, cp_names[i], (size_t)(c - e)) == 0) {
            unsigned long n = strtoul(c + 1, NULL, 0);
            if (n == 0) return;
            cp_left = n; cp_point = i;
            fprintf(stderr, "phoenix-be[%d]: TEST %s point %s every %lu pass(es)\n", getpid(),
                    cp_hang ? "hang" : "crash", cp_names[i], n);
            return;
        }
    fprintf(stderr, "phoenix-be: unknown crash/hang point '%s' (ignored)\n", e);
}

#if defined(__aarch64__)
#define PH_CPU_RELAX() __asm__ volatile("yield")
#else
#define PH_CPU_RELAX() __asm__ volatile("pause")
#endif

static inline void cp(int point)
{
    if (__builtin_expect(cp_point == point, 0) && atomic_fetch_sub(&cp_left, 1) == 1) {
        if (cp_hang) {
            trace_logf(PH_TRACE_BE_HANG, "phx be hang pid %d at %s", getpid(), cp_names[point]);
            fprintf(stderr, "phoenix-be[%d]: TEST hanging at %s (t=%.3f ms)\n", getpid(), cp_names[point],
                    (double)ph_now_ns() / 1e6);
            for (;;) PH_CPU_RELAX();              /* busy forever, like a livelocked driver */
        }
        kill(getpid(), SIGKILL);     /* same as an outside kill -9, at an exact place */
        for (;;) pause();            /* kill() can return before the process is torn down: stop this
                                        thread here so it never runs past the crash point */
    }
}

/* ---- Test-only poison frame ----
 * PHOENIX_POISON_ID=<id> makes the back end crash with a real fault (a NULL write, SIGSEGV)
 * whenever it is about to publish an RX frame or send a TX frame with that CAN ID: the model
 * of a driver bug that one particular frame triggers every time. With PHOENIX_POISON_WHERE=read
 * an RX frame crashes it earlier, while it is still being read from the FIFO (as soon as its ID
 * word is in staging, and again on every resume of that read), so words are still left in the
 * FIFO when the guard drops it. Unset = no effect. */
static int      poison_set, poison_read;
static uint32_t poison_id;
static int *volatile poison_null;    /* NULL, but the compiler cannot prove it: a constant NULL write
                                        is undefined behaviour and GCC deleted the whole hook */
static void poison_init(void)
{
#ifndef PH_FAULT_HOOKS
    return;              /* fault_hooks_off() (called from cp_init) already reported it */
#endif
    const char *e = getenv("PHOENIX_POISON_ID");
    if (!e || !*e) return;
    poison_id = (uint32_t)strtoul(e, NULL, 0); poison_set = 1;
    const char *w = getenv("PHOENIX_POISON_WHERE");
    poison_read = w && strcmp(w, "read") == 0;
    fprintf(stderr, "phoenix-be[%d]: TEST poison frame id 0x%x (crashes on it)\n", getpid(), poison_id);
}
static inline void poison_check(const struct ctu_frame *f)
{
    if (__builtin_expect(poison_set, 0) && f->id == poison_id) *poison_null = 0;
}

static uint32_t rpp_now(struct be *b) { return RPP(ctu_rd(b->core, CTU_RX_POINTERS)); }
/* How far the read pointer moved from start to now. The pointer wraps at the end of the RX buffer
 * [I: our reading of the docs; QEMU wraps its byte position at the buffer size]. If the buffer
 * (in pointer units) fits in the 12-bit field, wrap there; if not, the field itself truncates, so
 * wrap at 4096 (QEMU: 2048 words of 4 bytes, so this case). */
static uint32_t rpp_diff(const struct be *b, uint32_t now, uint32_t start, unsigned unit)
{
    uint32_t mod = b->rx_mem_words * unit;
    if (mod == 0 || mod > RPP_MASK + 1u || now >= mod || start >= mod) return (now - start) & RPP_MASK;
    return (now + mod - start) % mod;
}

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
    if (nwords > 3) f->ts = ((uint64_t)w[3] << 32) | w[2];     /* TIMESTAMP_U_W : TIMESTAMP_L_W */
    for (unsigned i = 4; i < nwords; i++)
        for (unsigned b = 0; b < 4; b++)
            if ((i - 4) * 4 + b < sizeof(f->data)) f->data[(i - 4) * 4 + b] = (uint8_t)(w[i] >> (8 * b));
}

static void hb_beat(struct be *b);

/* Put a finished frame in the RX ring. Waits if the front end is behind. */
static void publish(struct be *b, const struct ctu_frame *f)
{
    struct ph_shm *s = b->s;
    poison_check(f);
    uint64_t head = atomic_load_explicit(&s->rx_head, memory_order_relaxed);
    while (head - atomic_load_explicit(&s->rx_tail, memory_order_acquire) >= PH_RING) {
        sem_post(&s->rx_sem);
        /* A full ring means the front end (the consumer) is slow or stopped. That is back-pressure,
         * not a hung back end, so keep beating: without this, a front end stalled for over 200 ms
         * made QPLMS kill a healthy back end (found by review; scripts/fe-stall.sh tests it). The
         * beat still needs the TX thread to be moving, so a stuck TX path is still caught. */
        hb_beat(b);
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

/* Test hook (PHOENIX_POISON_WHERE=read): crash while handling a staged poison frame. A drop
 * does not "handle" the frame, so it never crashes there. */
static void poison_read_check(struct ph_shm *s, unsigned have)
{
    if (__builtin_expect(!poison_read, 1) || have < 2 || atomic_load(&s->st_drop)) return;
    struct ctu_frame f;
    decode(s->st_words, 2, &f);
    if (f.id == poison_id) *poison_null = 0;
}

/* Read the rest of a frame into staging, starting at word `from`. total = 0 if unknown yet. */
static void read_words(struct be *b, unsigned from)
{
    struct ph_shm *s = b->s;
    atomic_store_explicit(&s->rx_touch_gen, atomic_load_explicit(&s->generation, memory_order_relaxed), memory_order_relaxed);
    poison_read_check(s, from);      /* after the touch stamp: a crash here is "handling a frame" */
    unsigned total = from > 0 ? CTU_FF_RWCNT(s->st_words[0]) + 1u : 0;
    for (unsigned i = from; total == 0 || i < total; i++) {
        uint32_t w;
        if (i < PH_STAGE_MAX) { pop_word(b->core, &s->st_words[i]); w = s->st_words[i]; }
        else w = ctu_rd(b->core, CTU_RX_DATA);             /* cannot happen for a valid frame */
        cp(CP_RX_AFTER_POP);
        atomic_store_explicit(&s->st_nwords, i + 1, memory_order_release);
        cp(CP_RX_AFTER_COUNT);
        if (atomic_load_explicit(&s->st_drop, memory_order_relaxed)) cp(CP_RX_DROP_MID);
        if (i == 1) poison_read_check(s, 2);
        if (i == 0) {
            total = CTU_FF_RWCNT(w) + 1u;
            if (atomic_load(&s->ptr_unit) == 0) {
                uint32_t step = (rpp_now(b) - atomic_load(&s->st_start_ptr)) & RPP_MASK;
                if (step == 1 || step == 4) atomic_store(&s->ptr_unit, step);
            }
        }
    }
    if (atomic_load_explicit(&s->st_drop, memory_order_acquire)) {
        /* The crash-loop guard is dropping this frame: its words left the FIFO through staging
         * like any frame (so a kill mid-drop resumes the drop), but it is never decoded or
         * published. Counted before clearing: a kill in between makes the next start finish the
         * drop again with no words left to read, so it counts one frame twice. The counters err
         * high, never low: a lost frame is never hidden. */
        atomic_fetch_add(&s->c_rx_lost, 1);
        atomic_fetch_add(&s->c_poison_rx, 1);
        atomic_store_explicit(&s->st_active, 0, memory_order_release);
        atomic_store(&s->st_drop, 0);
        logf_(b, "crash loop: dropped one RX frame (%u words)", total);
        return;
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
        atomic_store_explicit(&s->st_drop, 0, memory_order_relaxed);
        atomic_store_explicit(&s->st_active, 1, memory_order_release);
        read_words(b, 0);
        hb_beat(b);      /* a long drain (a burst, a backlog after an outage) is progress, not a hang:
                            keep beating so the watchdog never kills a back end that is busy serving */
    }
}

/* ---- RX FIFO flush, counted exactly or high, never low (docs/FORMAL.md "Findings 1 and 2, fixed") ----
 * A flush loses the frames pending when it starts plus any that arrive before the RRB. RX_FR_CTR counts
 * every frame the controller stores in the FIFO; RRB leaves it alone (RXFCRST or a reset clears it). With
 * c1, p1 read before the RRB and p2, c2 after it, in that order:
 *     lost = p1 + (c2 - c1) - p2
 * A frame that arrives between c1 and p1, or between p2 and c2, is counted twice: one too many, never one
 * too few. The record (c1, p1 + the cut frame, c_rx_lost) is in shared memory before the RRB, so a back
 * end killed after that leaves the count to the next start (rx_flush_finish), which repeats the RRB and
 * counts again from the record. The count is stored as base + lost, not added, so a flush finished twice
 * is counted once. Only the RX/main thread writes c_rx_lost, so nothing else moves it in between. */
static unsigned rx_flush_count(struct be *b)
{
    struct ph_shm *s = b->s;
    ctu_wr(b->core, CTU_COMMAND, CTU_CMD_RRB);
    unsigned p2 = ctu_rx_pending(b->core);
    uint32_t arrived = ctu_rd(b->core, CTU_RX_FR_CTR) - atomic_load(&s->st_flush_c1);   /* mod 2^32 */
    unsigned lost = atomic_load(&s->st_flush_n) + (arrived > p2 ? arrived - p2 : 0u);
    atomic_store(&s->c_rx_lost, atomic_load(&s->st_flush_base) + lost);
    atomic_store(&s->st_active, 0);
    atomic_store(&s->st_drop, 0);
    atomic_store(&s->st_flush, PH_FLUSH_NONE);
    return lost;
}

/* Flush the RX FIFO; cut = 1 when a frame was already cut in half (its header word left the FIFO). */
static unsigned rx_flush(struct be *b, unsigned cut)
{
    struct ph_shm *s = b->s;
    uint32_t c1 = ctu_rd(b->core, CTU_RX_FR_CTR);
    unsigned p1 = ctu_rx_pending(b->core);
    atomic_store(&s->st_flush_c1, c1);
    atomic_store(&s->st_flush_n, p1 + cut);
    atomic_store(&s->st_flush_base, atomic_load(&s->c_rx_lost));
    atomic_store(&s->st_flush, PH_FLUSH_RRB);
    atomic_thread_fence(memory_order_seq_cst);       /* the record is in shared memory before the RRB */
    return rx_flush_count(b);
}

/* At start, before anything reads the RX FIFO: count a flush or an escalation reset that the last back
 * end began but died before counting. core_reset: this start has just reset the controller. */
static void rx_flush_finish(struct be *b, int core_reset)
{
    struct ph_shm *s = b->s;
    uint32_t kind = atomic_load(&s->st_flush);
    if (kind == PH_FLUSH_NONE) return;
    if (kind == PH_FLUSH_RRB && !core_reset) {
        unsigned lost = rx_flush_count(b);
        logf_(b, "finished a FIFO flush the last back end died in: %u frame(s) lost", lost);
        return;
    }
    /* The controller was reset since the record was written (FIFO and RX_FR_CTR gone), or an escalation
     * reset was cut short: count what the record knew. High if the reset never happened. */
    unsigned lost = atomic_load(&s->st_flush_n);
    atomic_store(&s->c_rx_lost, atomic_load(&s->st_flush_base) + lost);
    if (kind == PH_FLUSH_RESET) atomic_fetch_add(&s->c_esc_rx_lost, lost);   /* statistic: twice if killed here */
    atomic_store(&s->st_flush, PH_FLUSH_NONE);
    logf_(b, "counted %u RX frame(s) lost by a %s the last back end died in", lost,
          kind == PH_FLUSH_RESET ? "controller reset" : "FIFO flush");
}

/* At start: finish or account for a frame whose read was cut short by our death. */
__attribute__((noinline)) static void rx_recover(struct be *b)   /* noinline: a stable entry for tools/phoenix-step */
{
    struct ph_shm *s = b->s;
    if (!atomic_load_explicit(&s->st_active, memory_order_acquire)) return;
    if (atomic_load(&s->rx_head) != atomic_load(&s->st_seq)) {   /* published, then died */
        atomic_store(&s->st_active, 0);
        return;
    }
    unsigned n = atomic_load(&s->st_nwords), unit = atomic_load(&s->ptr_unit);
    if (unit == 0) unit = 4;   /* first frame never got as far as learning it: QEMU value */
    uint32_t moved = rpp_diff(b, rpp_now(b), atomic_load(&s->st_start_ptr), unit);
    unsigned consumed = moved / unit;

    if (consumed == n) {                                   /* staging is the whole truth */
        if (n == 0 && !atomic_load(&s->st_drop)) { atomic_store(&s->st_active, 0); return; }
        /* n == 0 during a drop: the drop began and nothing left the FIFO yet; finish it */
        logf_(b, "resuming a frame cut after %u word(s)%s", n, atomic_load(&s->st_drop) ? " (a drop in progress)" : "");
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
    unsigned lost = rx_flush(b, 1);
    logf_(b, "RX state unclear (staged %u, consumed %u): flushed FIFO, %u frame(s) lost", n, consumed, lost);
}

/* ---- TX ---- */

static unsigned tx_state(struct be *b) { return CTU_TXS_STATE(ctu_rd(b->core, CTU_TX_STATUS), TXBUF); }

/* The TX thread counts as alive for the watchdog when it makes progress (a frame done, or an idle
 * pass), and while it waits on the controller for one frame, but only for PH_TX_HW_BUDGET_NS per
 * frame. A wait longer than that (a wedged controller, a loop that never ends) stops the beats, so
 * QPLMS restarts the back end, which re-reads the controller state. While the core is bus-off or
 * integrating the clock is held at "now" (tx_one and tx_wait), so a bus-off outage is not a stall.
 * Note: on a real bus with no other node to ACK, a frame never leaves while the node stays
 * error-active/passive, so this would restart the back end about once a second (docs/DESIGN.md,
 * Not claimed). */
#define PH_TX_HW_BUDGET_NS 1000000000ull
static void tx_alive_hw(struct be *b, uint64_t t0)
{
    uint64_t now = ph_now_ns();
    if (now - t0 < PH_TX_HW_BUDGET_NS) { atomic_fetch_add_explicit(&b->tx_alive, 1, memory_order_relaxed); return; }
    /* Over budget: the controller has not moved this frame for a second. Stamp it once per back end,
     * before the beats stop, so the next back end knows its predecessor died stalled on the hardware
     * (the escalation ladder, see be_run) and not on a frame (the crash-loop guard). */
    struct ph_shm *s = b->s;
    uint32_t gen = atomic_load_explicit(&s->generation, memory_order_relaxed);
    if (atomic_load_explicit(&s->hw_stall_gen, memory_order_relaxed) != gen) {
        atomic_store(&s->hw_stall_ns, now);
        atomic_store(&s->hw_stall_gen, gen);
        atomic_fetch_add(&s->c_hw_stalls, 1);
        logf_(b, "TX hardware wait over %llu ms (buffer state %u): controller not responding; heartbeats stop",
              (unsigned long long)(PH_TX_HW_BUDGET_NS / 1000000), CTU_TXS_STATE(ctu_rd(b->core, CTU_TX_STATUS), TXBUF));
    }
}

/* Wait until the buffer leaves READY/TRANSMITTING. QEMU finishes inside the TX_COMMAND write. */
static unsigned tx_wait(struct be *b, uint64_t *t0)
{
    unsigned st;
    for (int i = 0; ; i++) {
        st = tx_state(b);
        uint32_t fcs = atomic_load_explicit(&b->s->fc_state, memory_order_relaxed);
        if (fcs == 2 || fcs == 3) *t0 = ph_now_ns();      /* off the bus: not a stall (see tx_alive_hw) */
        tx_alive_hw(b, *t0);
        if (st != CTU_TXS_RDY && st != CTU_TXS_TRAN && st != CTU_TXS_ABTP) return st;
        if (i > 100) usleep(100);
    }
}

__attribute__((noinline)) static void tx_one(struct be *b, uint64_t seq, const struct ctu_frame *f)   /* noinline: see rx_recover */
{
    struct ph_shm *s = b->s;
    atomic_store_explicit(&s->tx_touch_gen, atomic_load_explicit(&s->generation, memory_order_relaxed), memory_order_relaxed);
    poison_check(f);
    uint64_t t0 = ph_now_ns();
    for (;;) {
        /* Off the bus (bus-off or still integrating) is not a wedged controller: the stall clock only
         * runs while the core is on the bus, so a bus-off outage does not walk the escalation ladder. */
        uint32_t fcs = atomic_load_explicit(&s->fc_state, memory_order_relaxed);
        if (fcs == 2 || fcs == 3) t0 = ph_now_ns();
        tx_alive_hw(b, t0);
        unsigned st = tx_state(b);
        if (st != CTU_TXS_ETY) ctu_wr(b->core, CTU_TX_COMMAND, CTU_TXC_TXCE | CTU_TXC_TXB(TXBUF));
        if (ctu_fill(b->core, TXBUF, f) != 0) { usleep(1000); continue; }
        cp(CP_TX_AFTER_FILL);
        atomic_store_explicit(&s->tx_journal, (seq << 4) | (TXBUF + 1), memory_order_release);
        cp(CP_TX_AFTER_JOURNAL);
        ctu_wr(b->core, CTU_TX_COMMAND, CTU_TXC_TXCR | CTU_TXC_TXB(TXBUF));
        st = tx_wait(b, &t0);
        if (st == CTU_TXS_TOK) { cp(CP_TX_AFTER_SEND); break; }
        atomic_fetch_add(&s->c_tx_errors, 1);              /* ERR/ABT: try again */
        usleep(1000);
    }
    atomic_store_explicit(&s->tx_done, seq + 1, memory_order_release);
    atomic_fetch_add(&s->c_tx, 1);
}

/* At start: was the frame in flight sent? */
__attribute__((noinline)) static void tx_recover(struct be *b)   /* noinline: see rx_recover */
{
    struct ph_shm *s = b->s;
    uint64_t j = atomic_load_explicit(&s->tx_journal, memory_order_acquire);
    uint64_t done = atomic_load(&s->tx_done);
    if ((j & 0xF) == 0 || (j >> 4) != done) return;        /* nothing in flight */
    uint64_t t0 = ph_now_ns();
    unsigned st = tx_wait(b, &t0);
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

/* An operator's clear (PHOENIX_DEVCTL_CLEAR_ALARM) reaches the back end as alarm_clear_req moving
 * past alarm_clear_done: the front end cannot write back-end state. Acting on it: ask the next
 * start for a controller reset, clear the alarm, then mark it done, in that order, so a kill at any
 * point leaves either the request still pending or esc_request set; acting twice is harmless. */
static int clear_pending(struct ph_shm *s) { return atomic_load(&s->alarm_clear_req) != atomic_load(&s->alarm_clear_done); }
static void clear_act(struct ph_shm *s)
{
    uint32_t req = atomic_load(&s->alarm_clear_req);
    if (atomic_load(&s->alarm)) atomic_store(&s->esc_request, 1);   /* a clear with no alarm only acks */
    atomic_store(&s->alarm, 0);
    atomic_store(&s->alarm_clear_done, req);
}

/* Alarm rung: the controller cannot send and resets did not help. Park TX (frames stay queued in the
 * ring, none is dropped or sent twice), keep beating so the watchdog does not restart us in a loop,
 * and keep serving RX. When an operator clears the alarm, end this back end: QPLMS restarts it,
 * and that start resets the controller and resends the frame that was in flight. A restart is
 * lossless, so it is the simplest safe way to get the reset done with no thread racing the RX side. */
static void tx_parked(struct be *b)
{
    struct ph_shm *s = b->s;
    logf_(b, "TX parked by the alarm: %llu frame(s) queued; RX still served",
          (unsigned long long)(atomic_load(&s->tx_head) - atomic_load(&s->tx_done)));
    while (atomic_load(&s->alarm) && !clear_pending(s)) {
        atomic_fetch_add_explicit(&b->tx_alive, 1, memory_order_relaxed);
        usleep(10000);
    }
    if (clear_pending(s)) clear_act(s);
    logf_(b, "alarm cleared by an operator: restarting so the next start resets the controller");
    kill(getpid(), SIGKILL);
    for (;;) pause();
}

static void *tx_thread(void *arg)
{
    struct be *b = arg;
    struct ph_shm *s = b->s;
    while (sem_wait(&b->tx_go) == -1) ;         /* made before the serving lock; runs only once serving */
    if (atomic_load(&s->alarm)) tx_parked(b);   /* does not return */
#ifndef PH_MUTANT_NO_RECOVERY
    tx_recover(b);      /* here, not before serving: a frame that can't finish (no ACK on a real
                           bus) must not hold up RX service while we wait for it */
#endif
    for (;;) {
        atomic_fetch_add_explicit(&b->tx_alive, 1, memory_order_relaxed);
        uint64_t done = atomic_load_explicit(&s->tx_done, memory_order_relaxed);
        if (done == atomic_load_explicit(&s->tx_head, memory_order_acquire)) {
            struct timespec to = ph_deadline(10000000);   /* monotonic: a clock step cannot stretch it */
            sem_timedwait_monotonic(&s->tx_sem, &to);
            continue;
        }
        struct ctu_frame f = s->tx[done % PH_RING].f;
        tx_one(b, done, &f);
    }
    return NULL;
}

/* ---- Crash-loop guard ----
 * Recovery keeps the frame a back end was handling when it died. If that frame is what kills
 * it (a "poison" frame hitting a driver bug), every new back end dies on it again: a crash loop,
 * with every later frame in that direction stuck behind it. So each start compares the RX and
 * TX state with a snapshot taken at the previous start. A direction is "stuck" when the previous
 * back end began handling a frame in it (read_words / tx_one entered) and died with nothing
 * moved in that direction: no FIFO word read, no frame published or sent. Being killed from
 * outside before touching a frame never counts; being killed while a frame is legitimately stuck
 * (RX ring full, TX frame waiting for an ACK) does, so n such kills in a row drop a good frame. After loop_n stuck starts in a row the guard gives up on the frame in
 * hand in that direction: the RX frame being read (its remaining FIFO words are discarded), or
 * the head of the RX FIFO, or the TX frame in flight. If both directions are stuck it drops one,
 * RX first, and alternates if the loop goes on, so at most one innocent frame is dropped.
 * Every drop is counted and logged. For the dropped frame exactly-once becomes at-most-once;
 * the frames behind it flow again. Runs before recovery, which is where a poison frame that
 * was already staged would kill the next back end. */
static void snap_take(struct be *b)
{
    struct ph_shm *s = b->s;
    s->snap_rx_head   = atomic_load(&s->rx_head);
    s->snap_tx_done   = atomic_load(&s->tx_done);
    s->snap_rpp       = rpp_now(b);
    s->snap_st_active = atomic_load(&s->st_active);
    s->snap_st_nwords = atomic_load(&s->st_nwords);
    s->snap_gen       = atomic_load(&s->generation);
    s->snap_valid     = 1;
}

/* Drop the RX frame in hand: the rest of a frame being read, or the frame at the FIFO head.
 * The words go through staging with st_drop set, so a kill during the drop is resumed by
 * rx_recover like any cut read, and finished as a drop. */
static void drop_rx(struct be *b)
{
    struct ph_shm *s = b->s;
    logf_(b, "crash loop: %u restarts stuck on one RX frame; dropping it", s->rx_streak);
    if (atomic_load(&s->st_active) && atomic_load(&s->rx_head) != atomic_load(&s->st_seq))
        atomic_store(&s->st_active, 0);                      /* that one was published: not in hand */
    if (!atomic_load(&s->st_active)) {                       /* the frame at the FIFO head */
        if (ctu_rx_pending(b->core) == 0) return;
        atomic_store_explicit(&s->st_seq, atomic_load(&s->rx_head), memory_order_relaxed);
        atomic_store_explicit(&s->st_start_ptr, rpp_now(b), memory_order_relaxed);
        atomic_store_explicit(&s->st_nwords, 0, memory_order_relaxed);
        atomic_store_explicit(&s->st_drop, 1, memory_order_relaxed);
        atomic_store_explicit(&s->st_active, 1, memory_order_release);
        read_words(b, 0);
        return;
    }
    unsigned unit = atomic_load(&s->ptr_unit);
    if (unit == 0) unit = 4;
    unsigned n = atomic_load(&s->st_nwords);
    unsigned consumed = rpp_diff(b, rpp_now(b), atomic_load(&s->st_start_ptr), unit) / unit;
    if (consumed == n + 1 && PH_READ_STORE_ATOMIC) { atomic_store(&s->st_nwords, consumed); n = consumed; }
    if (consumed == n) {                                     /* staging is the whole truth */
        atomic_store_explicit(&s->st_drop, 1, memory_order_release);
        read_words(b, n);
        return;
    }
    /* header word lost, or a word read but not stored: cannot find the frame's end */
    atomic_fetch_add(&s->c_poison_flush, 1);
    unsigned lost = rx_flush(b, 1);
    logf_(b, "crash loop: RX frame end unknown; flushed the RX FIFO (%u frame(s) lost)", lost);
}

static void drop_tx(struct be *b)
{
    struct ph_shm *s = b->s;
    uint64_t done = atomic_load(&s->tx_done), j = atomic_load(&s->tx_journal);
    unsigned st = tx_state(b);
    if ((j & 0xF) != 0 && (j >> 4) == done && st == CTU_TXS_TOK) {   /* it did leave: no drop */
        atomic_store_explicit(&s->tx_done, done + 1, memory_order_release);
        atomic_fetch_add(&s->c_tx, 1);
        atomic_fetch_add(&s->c_tx_recovered_tok, 1);
        logf_(b, "crash loop: TX seq %llu was already sent; marked done", (unsigned long long)done);
        return;
    }
    if (st != CTU_TXS_ETY) ctu_wr(b->core, CTU_TX_COMMAND, CTU_TXC_TXCE | CTU_TXC_TXB(TXBUF));
    atomic_store(&s->tx_journal, 0);
    atomic_store_explicit(&s->tx_done, done + 1, memory_order_release);
    atomic_fetch_add(&s->c_poison_tx, 1);
    logf_(b, "crash loop: dropped TX seq %llu after %u stuck restarts", (unsigned long long)done, s->tx_streak);
}

static void loop_guard(struct be *b, int hw_stalled)
{
    struct ph_shm *s = b->s;
    uint32_t prev = s->snap_gen;    /* the last back end that got as far as the snapshot (not
                                       generation-1: a start that failed early touched nothing) */
    int rx_work = atomic_load(&s->rx_touch_gen) == prev && (atomic_load(&s->st_active) || ctu_rx_pending(b->core) > 0);
    /* A back end that died stalled on the controller (hw_stalled) was not killed by its TX frame:
     * that is the escalation ladder's case, and the frame must not be dropped as poison. */
    int tx_work = !hw_stalled && atomic_load(&s->tx_touch_gen) == prev && atomic_load(&s->tx_done) != atomic_load(&s->tx_head);
    int rx_same = s->snap_valid && s->snap_rx_head == atomic_load(&s->rx_head) && s->snap_rpp == rpp_now(b) &&
                  s->snap_st_active == atomic_load(&s->st_active) && s->snap_st_nwords == atomic_load(&s->st_nwords);
    int tx_same = s->snap_valid && s->snap_tx_done == atomic_load(&s->tx_done);
    s->rx_streak = (rx_work && rx_same) ? s->rx_streak + 1 : 0;
    s->tx_streak = (tx_work && tx_same) ? s->tx_streak + 1 : 0;
    if (!s->rx_streak || !s->tx_streak) s->last_drop = 0;     /* not both stuck: no alternation */
    uint32_t n = (uint32_t)b->o->loop_n;
    if (n > 0) {
        int rx_due = s->rx_streak >= n, tx_due = s->tx_streak >= n;
        if (rx_due && tx_due) { if (s->last_drop == 1) rx_due = 0; else tx_due = 0; }
        if (rx_due || tx_due) snap_take(b);   /* if this back end dies while dropping, the next one must
                                                 not count that death against the other direction */
        if (rx_due) { drop_rx(b); s->rx_streak = 0; s->last_drop = 1; }
        if (tx_due) { drop_tx(b); s->tx_streak = 0; s->last_drop = 2; }
    }
    snap_take(b);
}

/* QPLMS watchdog heartbeat. Under plms with a monitor task, plms kills and restarts the back end
 * when heartbeats stop (a hang), through the same recovery path as a crash. We connect first thing
 * at start, so a hang during start-up (before the first beat) is also caught. Beats come from the
 * RX side (main loop and inside rx_drain), and only while the TX thread has made progress since
 * the last beat (tx_alive: a frame done, an idle pass at least every 10 ms, or a hardware wait still
 * inside its 1 s budget, see tx_alive_hw). So the beats stop when the RX loop is stuck, or the TX
 * thread is stuck outside a hardware wait, or stuck in one for over 1 s. Not under plms (Connect
 * fails): logged, no heartbeats, nothing else changes. A false trip costs one lossless restart. */
static fsp_plms_HandleType *hb_hdl;
static uint64_t hb_last_ns, hb_last_tx;

static void hb_init(struct be *b)
{
    hb_hdl = fsp_plms_Connect(NULL, FSP_PLMS_SETUP_PROCESS_HB);
    if (hb_hdl) logf_(b, "QPLMS watchdog: connected, heartbeat on");
    else logf_(b, "QPLMS watchdog: NOT connected (%s): no hang detection (normal when not run by plms)", strerror(errno));
    hb_last_ns = ph_now_ns();
}

static void hb_beat(struct be *b)
{
    if (!hb_hdl) return;
    uint64_t now = ph_now_ns();
    if (now - hb_last_ns < 20000000ull) return;           /* at most every 20 ms */
    uint64_t tx = atomic_load_explicit(&b->tx_alive, memory_order_relaxed);
    if (tx == hb_last_tx) return;                          /* TX thread has not moved: no beat */
    hb_last_tx = tx;
    hb_last_ns = now;
    if (fsp_plms_WatchdogHeartbeat(hb_hdl) != FSP_PLMS_STATUS_EOK)
        atomic_fetch_add(&b->s->c_hb_fail, 1);
}

/* ---- Escalation ladder ----
 * Rung 1, restart: QPLMS restarts a dead or hung back end, which recovers without a reset. That fixes
 * software state, not a wedged controller (a TX buffer that never leaves READY, a corrupted
 * configuration register): the new back end inherits the wedge and stalls again.
 * Rung 2, reset: at the esc_n-th start in a row that follows a back end which died stalled on the
 * hardware (hw_stall_gen, stamped in tx_alive_hw), reset and re-initialise the controller, keeping
 * every frame that can be kept: the RX FIFO is drained into the ring first, the TX ring is kept, and
 * the TX frame in flight is marked done if the controller reports it sent, otherwise resent.
 * Rung 3, alarm: if alarm_m resets already happened within esc_win_s seconds and the controller
 * stalls again, stop resetting: latch the alarm, park TX, keep serving RX. The front end reports it
 * (PHOENIX_DEVCTL_GET_HEALTH, phoenix-stat) and the QPLMS component "health" (config/phoenix.plms)
 * turns it into a QPLMS FAULT, with FSP_PLMS_NOTIFY_FAULT to subscribers and its on_fault task.
 * Plain kills, crashes and hangs elsewhere never stamp a stall, so they never cost a reset. */
static void esc_reset(struct be *b, const char *why)
{
    struct ph_shm *s = b->s;
    rx_drain(b);                                       /* everything already in the FIFO reaches the ring */
    uint64_t done = atomic_load(&s->tx_done), j = atomic_load(&s->tx_journal);
    unsigned st = tx_state(b);
    int inflight = (j & 0xF) != 0 && (j >> 4) == done;
    unsigned lost = ctu_rx_pending(b->core);           /* arrived after the drain: the reset discards them */
    atomic_store(&s->st_flush_n, lost);                /* record first: a kill after the reset still counts them */
    atomic_store(&s->st_flush_base, atomic_load(&s->c_rx_lost));
    atomic_store(&s->st_flush, PH_FLUSH_RESET);
    atomic_thread_fence(memory_order_seq_cst);
    int rst = ctu_reset(b->core);
    atomic_store(&s->c_rx_lost, atomic_load(&s->st_flush_base) + lost);
    if (lost) atomic_fetch_add(&s->c_esc_rx_lost, lost);
    atomic_store(&s->st_flush, PH_FLUSH_NONE);
    if (rst != 0) { logf_(b, "escalation: core reset failed (%u RX frame(s) counted lost)", lost); return; }
    /* The reset put BTR/BTR_FD back to their defaults: write the bit timing again while ENA is 0, as
     * be_run does, or the node would come back at the wrong bit rate. be_run publishes hw_* after this. */
    int tr = ctu_timing_apply(b->core, &b->tm);
    if (tr != 0 && tr != -ENOTSUP) logf_(b, "escalation: bit timing not accepted after the reset: %s", strerror(-tr));
    atomic_store(&s->hw_btr_set, b->tm.btr); atomic_store(&s->hw_btr_fd_set, b->tm.btr_fd);
    ctu_enable(b->core, true);
    atomic_store(&s->fc_state, 3);                     /* FC_INTEGRATING: bus-off reads until the core has integrated */
    atomic_store(&s->st_active, 0);
    atomic_store(&s->st_drop, 0);
    if (inflight && st == CTU_TXS_TOK) {               /* it left before the wedge: not resent */
        atomic_store_explicit(&s->tx_done, done + 1, memory_order_release);
        atomic_fetch_add(&s->c_tx, 1);
        atomic_fetch_add(&s->c_tx_recovered_tok, 1);
    } else if (inflight) {
        atomic_fetch_add(&s->c_tx_resent, 1);          /* never confirmed sent: the TX thread sends it again */
    }
    atomic_store(&s->tx_journal, 0);
    atomic_fetch_add(&s->c_core_resets, 1);
    atomic_fetch_add(&s->c_esc_resets, 1);
    s->stall_starts = 0;
    s->rx_streak = s->tx_streak = s->last_drop = 0;
    snap_take(b);                                      /* the read pointer restarted at 0 */
    /* Not counted, because the controller never received them: frames sent on the bus while the core is
     * in reset (a few register accesses here). Any CAN node in reset misses those; the receiver's E2E
     * sequence check sees the gap (scripts/wedge.sh). */
    logf_(b, "escalation: controller reset and re-initialised (%s); TX seq %llu %s, %u RX frame(s) discarded "
          "from the FIFO (frames sent during the reset itself are not seen), reset %u in this window", why, (unsigned long long)done,
          !inflight ? "not in flight" : st == CTU_TXS_TOK ? "was sent: marked done" : "will be resent",
          lost, s->esc_win_count);
}

static void esc_alarm(struct be *b)
{
    struct ph_shm *s = b->s;
    atomic_store(&s->alarm_ns, ph_now_ns());
    atomic_store(&s->alarm_clear_done, atomic_load(&s->alarm_clear_req));   /* an older clear is not for this alarm */
    atomic_store(&s->alarm, 1);
    atomic_fetch_add(&s->c_alarms, 1);
    s->stall_starts = 0;
    logf_(b, "ALARM: controller still stalls after %u reset(s) in %d s; TX parked, RX still served, "
          "operator action needed (phoenix-stat -c clears it)", s->esc_win_count, b->o->esc_win_s);
}

/* Called at a no-reset start, after the guard and RX recovery, with the stall verdict. */
static void esc_ladder(struct be *b, int hw_stalled)
{
    struct ph_shm *s = b->s;
    const struct be_opts *o = b->o;
    if (clear_pending(s)) clear_act(s);                /* a clear the last back end did not get to */
    if (atomic_exchange(&s->esc_request, 0)) {         /* an operator cleared the alarm */
        s->esc_win_count = 0;
        s->esc_win_start_ns = ph_now_ns();
        esc_reset(b, "alarm cleared by an operator");
        return;
    }
    if (atomic_load(&s->alarm)) return;                /* latched: TX stays parked (tx_parked) */
    s->stall_starts = hw_stalled ? s->stall_starts + 1 : 0;
    if (!hw_stalled) return;
    logf_(b, "escalation: start %u in a row after a TX hardware stall", s->stall_starts);
    if (o->esc_n <= 0 || s->stall_starts < (uint32_t)o->esc_n) return;   /* rung 1: this restart may do */
    uint64_t now = ph_now_ns();
    if (s->esc_win_start_ns == 0 || now - s->esc_win_start_ns > (uint64_t)o->esc_win_s * 1000000000ull) {
        s->esc_win_start_ns = now;
        s->esc_win_count = 0;
    }
    if (o->alarm_m > 0 && s->esc_win_count >= (uint32_t)o->alarm_m) { esc_alarm(b); return; }   /* rung 3 */
    s->esc_win_count++;
    esc_reset(b, "restarts did not clear a TX stall");  /* rung 2 */
}

/* ---- Fault confinement (docs/DESIGN.md "Controller gaps") ----
 * Sampled from the main loop about every 5 ms (no new interrupt sources: the RX path keeps its timing).
 * States as the core reports them: error-active, error-passive, bus-off. A core that has just been enabled
 * reads bus-off until it has integrated (11 recessive bits), so that is "integrating" (3), not a fault.
 * A real bus-off (error-active or -passive before) is counted, and the core is told to reintegrate at once
 * (COMMAND.ERCRST): the datasheet's own recovery, done by the hardware after 129 x 11 recessive bits. It
 * keeps the FIFO, the TX buffers and every counter, so no frame is lost to the recovery itself. ERCRST is
 * written before the state is stored, so a back end killed in between repeats it at its next start. */
enum { FC_ACTIVE = 0, FC_PASSIVE = 1, FC_BUSOFF = 2, FC_INTEGRATING = 3 };
static const char *const fc_names[] = { "error-active", "error-passive", "bus-off", "integrating" };

static void fault_poll(struct be *b, int force)
{
    struct ph_shm *s = b->s;
    uint64_t now = ph_now_ns();
    if (!force && now < b->fc_next_ns) return;
    b->fc_next_ns = now + 5000000ull;
    struct ctu_fault f;
    ctu_fault_read(b->core, &f);
    atomic_store_explicit(&s->fc_rec, f.rec, memory_order_relaxed);
    atomic_store_explicit(&s->fc_tec, f.tec, memory_order_relaxed);
    atomic_store_explicit(&s->fc_err_norm, f.err_norm, memory_order_relaxed);
    atomic_store_explicit(&s->fc_err_fd, f.err_fd, memory_order_relaxed);
    int first = b->fc_first; b->fc_first = 0;
    if (f.ewl && !b->ewl_last && !first) atomic_fetch_add(&s->c_err_warning, 1);
    b->ewl_last = f.ewl;
    uint32_t prev = atomic_load(&s->fc_state), cur = f.state;
    int new_off = cur == FC_BUSOFF && prev != FC_INTEGRATING && (prev != FC_BUSOFF || first);
    if (cur == FC_BUSOFF && prev == FC_INTEGRATING) cur = FC_INTEGRATING;
    if (new_off) ctu_fault_ercrst(b->core);   /* before the store: see above */
    if (cur == prev) return;
    if (cur == FC_PASSIVE) atomic_fetch_add(&s->c_err_passive, 1);
    if (new_off) atomic_fetch_add(&s->c_bus_off, 1);
    if ((cur == FC_ACTIVE || cur == FC_PASSIVE) && prev == FC_BUSOFF) atomic_fetch_add(&s->c_bus_off_recovered, 1);
    atomic_store(&s->fc_state, cur);
    atomic_fetch_add(&s->fc_event_seq, 1);
    atomic_store(&s->fc_event_ns, now);
    logf_(b, "fault confinement: %s -> %s (REC %u TEC %u)%s", fc_names[prev & 3], fc_names[cur & 3], f.rec, f.tec,
          new_off ? "; reintegration requested (ERCRST), FIFO and TX buffers kept" : "");
}

/* Give up start-up privilege once the hardware is set up.
 * 1. Drop this thread's I/O privity (libpci needed it for PCI config space; MMIO does not).
 * 2. Under a security policy: switch to the derived type "run" (config/phoenix-secpol.txt:
 *    phx_be_t -> phx_be_run_t, which has no io ability). Abilities granted by a policy type are
 *    locked, so procmgr_ability() cannot remove them; secpol_transition_type() is QNX's documented
 *    way to drop privilege after initialization.
 *    With no policy (ENOTSUP), or no "run" type: deny and lock the io ability with procmgr_ability().
 * 3. Prove it: asking for I/O level 1 again must now fail. */
static int be_drop_priv(char *how, size_t n)
{
    if (ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)(uintptr_t)_NTO_IO_LEVEL_NONE) == -1) return -1;
    if (secpol_transition_type(NULL, NULL, 0) == 0) {
        snprintf(how, n, "security type switched to derived type \"run\", id %u", (unsigned)secpol_type_id());
    } else {
        int st = errno;
        int rc = procmgr_ability(0, PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK
                                    | PROCMGR_AID_IO, PROCMGR_AID_EOL);
        if (rc != EOK) { errno = rc; return -2; }
        snprintf(how, n, "no type change (%s): io ability denied and locked", strerror(st));
    }
    if (PH_IO_PRIV() != -1) { errno = EPERM; return -3; }   /* still allowed: not dropped */
    return 0;
}

/* Hot standby (see be_lock in phoenix_shm.h). Take the serving lock before touching any state. If
 * another back end is serving, wait here, beating every 20 ms so the QPLMS watchdog sees a healthy
 * standby (waiting is all a standby has to do). Returns 1 if this back end had to wait (it was
 * the standby and is now taking over), 0 if the lock was free or its holder already dead (a plain
 * start or restart), -1 on error. */
static int be_acquire(struct be *b)
{
    struct ph_shm *s = b->s;
    int waited = 0, odd = 0;
    for (;;) {
        struct timespec to = ph_deadline(20000000);
        int e = pthread_mutex_timedlock_monotonic(&s->be_lock, &to);
        if (e == 0 || e == EOWNERDEAD) {
            if (e == EOWNERDEAD) pthread_mutex_consistent(&s->be_lock);   /* the holder died */
            if (odd) logf_(b, "serving lock: taken after %d transient error(s)", odd);
            return waited;
        }
        /* Seen on QNX 8.0 under QEMU: right after the holder is killed, a waiter's timed lock now and
         * then fails with EINVAL instead of EOWNERDEAD [V: 6 of 40 kills in one standby run, which
         * then fell back to plain restarts]; the next try works [V: 2 of 2 in the next run, 40
         * takeovers in 40 kills]. Cause unknown [?]. Retry a few times before giving up. */
        if (e != ETIMEDOUT) {
            if (++odd == 1) logf_(b, "serving lock: %s (retrying)", strerror(e));
            if (odd > 50) { logf_(b, "serving lock: %s, giving up after %d tries", strerror(e), odd); return -1; }
            nanosleep(&(struct timespec){ 0, 1000000 }, NULL);
            continue;
        }
        if (!waited) { waited = 1; logf_(b, "hot standby: another back end is serving; waiting to take over"); }
        if (hb_hdl && fsp_plms_WatchdogHeartbeat(hb_hdl) != FSP_PLMS_STATUS_EOK) atomic_fetch_add(&s->c_hb_fail, 1);
    }
}

int be_run(struct ph_shm *s, const struct be_opts *o)
{
    struct be b = { .s = s, .iid = -1, .o = o, .fc_first = 1 };
    if (be_timing(o, &b.tm) != 0) { (void)be_opts_check_timing(o); return 2; }
    cp_init();
    poison_init();
    hb_init(&b);        /* first: a hang anywhere in start-up must already be visible to the watchdog */
    /* Work that does not touch shared state is done before taking the serving lock, so a hot standby
     * has it done already when it takes over: right after a back end dies, procnto and pci-server are
     * busy tearing it down, and a device attach or a thread creation then can take 1 to 19 ms
     * (measured). The TX thread is made here, before this process gains any I/O privity (libpci
     * asks for it in ctu_open), so it never holds privity; it waits on tx_go until serving. */
    sem_init(&b.tx_go, 0, 0);
    pthread_t tt;
    if (pthread_create(&tt, NULL, tx_thread, &b) != 0) { fprintf(stderr, "phoenix-be: tx thread failed\n"); return 1; }
    if (ctu_open_flags(&b.dev, pci_attachFlags_e_OWNER | pci_attachFlags_e_MULTI) != 0 || o->core >= b.dev.ncores) {
        fprintf(stderr, "phoenix-be: no CTU core %d\n", o->core);
        return 1;
    }
    int took = be_acquire(&b);
    if (took < 0) { sleep(1); return 1; }
    if (took) atomic_fetch_add(&s->c_takeovers, 1);
    atomic_fetch_add(&s->generation, 1);
    atomic_store(&s->be_state, PH_BE_RECOVERING);
    atomic_store(&s->be_pid, getpid());
    atomic_store(&s->be_sw_version, PH_BE_SW_VERSION);
    atomic_store(&s->be_start_ns, ph_now_ns());
    trace_logf(PH_TRACE_BE_START, "phx be start pid %d gen %u", getpid(), (unsigned)atomic_load(&s->generation));
    hb_last_ns = ph_now_ns();
    uint64_t ph_t[5]; ph_t[0] = ph_now_ns();   /* start-up phases, logged after a takeover */
    cp(CP_BE_START);    /* test-only: PHOENIX_HANG=be_start:1 hangs every new back end before its first beat */

    b.core = b.dev.core[o->core];
    ph_t[1] = ph_now_ns();
    if (atomic_load(&s->generation) == 1)
        logf_(&b, "CTU CAN FD: BAR1 phys 0x%llx size 0x%llx, irq %d", (unsigned long long)b.dev.bar1_phys,
              (unsigned long long)b.dev.bar1_size, b.dev.irq);
    /* Make sure the staging words are mapped writable before any MOVS targets them (adding 0
     * changes nothing): a page fault after the MMIO read would re-run the instruction. */
    for (unsigned i = 0; i < PH_STAGE_MAX; i++) __atomic_fetch_add(&s->st_words[i], 0, __ATOMIC_RELAXED);

    uint32_t mode = ctu_rd(b.core, CTU_MODE);
    b.rx_mem_words = ctu_rd(b.core, CTU_RX_MEM_INFO) & 0x1FFFu;
    if (o->reset_always || !(mode & CTU_SET_ENA) || (!atomic_load(&s->core_init) && !o->reuse_hw)) {
        /* A conventional driver start, or no back end has reset the core for this shared memory
         * yet (the core may still be enabled from an earlier run, mid-frame, with no staging to
         * match; a flag, not gen == 1, so a first start that failed early still counts): reset and
         * enable. Anything in the FIFO or the TX buffers is gone. */
        if (ctu_reset(b.core) != 0) { fprintf(stderr, "phoenix-be: core reset failed\n"); return 1; }
        int tr = ctu_timing_apply(b.core, &b.tm);        /* ENA is 0 after the reset: the only time BTR can be written */
        if (tr == -ENOTSUP) logf_(&b, "bit timing: the core reads back 0 for BTR/BTR_FD (registers not implemented, as in QEMU): cannot verify");
        else if (tr != 0) { fprintf(stderr, "phoenix-be: bit timing not accepted by the core: %s\n", strerror(-tr)); return 1; }
        atomic_store(&s->hw_btr_set, b.tm.btr); atomic_store(&s->hw_btr_fd_set, b.tm.btr_fd);   /* what this reset wrote; survives a back-end restart */
        ctu_enable(b.core, true);
        atomic_store(&s->fc_state, FC_INTEGRATING);      /* bus-off until the core has integrated (11 recessive bits) */
        rx_flush_finish(&b, 1);                          /* a flush or reset the last back end died in */
        atomic_store(&s->st_active, 0);
        atomic_store(&s->tx_journal, 0);
        atomic_fetch_add(&s->c_core_resets, 1);
        s->rx_streak = s->tx_streak = s->last_drop = 0;
        s->stall_starts = 0;
        atomic_store(&s->esc_request, 0);                /* this reset is the one an operator asked for */
        if (clear_pending(s)) { atomic_store(&s->alarm, 0); atomic_store(&s->alarm_clear_done, atomic_load(&s->alarm_clear_req)); }
        snap_take(&b);
        atomic_store(&s->core_init, 1);
        logf_(&b, "core reset and enabled (RX buffer %u words)", b.rx_mem_words);
    } else if (!atomic_load(&s->core_init)) {
        /* ctucan-mono -n: a conventional driver that simply does not reset an enabled core. Its state
         * died with the last process, so there is nothing to recover from: whatever the core holds
         * (a FIFO with a half-read frame, a TX buffer in any state) is taken as it is. */
        atomic_store(&s->core_init, 1);
        logf_(&b, "core already enabled: no reset, no saved state (FIFO holds %u frame(s))", ctu_rx_pending(b.core));
    } else {
        logf_(&b, "core already enabled: recovering without reset (FIFO holds %u frame(s))", ctu_rx_pending(b.core));
        rx_flush_finish(&b, 0);  /* first: a flush the last back end died in is finished before anything reads the FIFO */
        /* Did the last back end die stalled on the controller? (read before loop_guard moves snap_gen) */
        int hw_stalled = s->snap_valid && atomic_load(&s->hw_stall_gen) == s->snap_gen;
        loop_guard(&b, hw_stalled);
#ifndef PH_MUTANT_NO_RECOVERY   /* test-only mutant: proves the crash-point tests catch a missing recovery */
        rx_recover(&b);         /* TX recovery runs first thing in the TX thread */
#else
        atomic_store(&s->st_active, 0);
#endif
        esc_ladder(&b, hw_stalled);
    }

    {   /* publish what the core really holds (it may be older than this process: no reset, no rewrite) */
        uint32_t clk = o->clk_hz ? o->clk_hz : CTU_DEFAULT_CLK_HZ, btr, btrfd, nb, db;
        ctu_timing_read(b.core, clk, &btr, &btrfd, &nb, &db);
        struct ctu_bt nbt; ctu_btr_decode(btr, &nbt);
        atomic_store(&s->hw_clk_hz, clk);
        atomic_store(&s->hw_ts_hz, o->ts_hz ? o->ts_hz : clk);
        atomic_store(&s->hw_btr, btr); atomic_store(&s->hw_btr_fd, btrfd);
        atomic_store(&s->hw_nom_bps, nb); atomic_store(&s->hw_data_bps, db);
        atomic_store(&s->hw_brp, nbt.brp); atomic_store(&s->hw_sjw, nbt.sjw);
        atomic_store(&s->hw_tseg1, nbt.prop + nbt.ph1); atomic_store(&s->hw_tseg2, nbt.ph2);
        int ok = btr == b.tm.btr && (btrfd & ~((1u << 6) | (1u << 12) | (1u << 18))) == (b.tm.btr_fd & ~((1u << 6) | (1u << 12) | (1u << 18)));
        if (!ok && btr == 0 && btrfd == 0) ok = 2;          /* the core reads back zero: cannot be verified */
        atomic_store(&s->hw_timing_ok, ok);
        logf_(&b, "bit timing %s: BTR 0x%08x BTR_FD 0x%08x = %u / %u bit/s at %u Hz (nominal: prescaler %u, TSEG1 %u, TSEG2 %u, SJW %u)%s",
              ok == 1 ? "set" : ok == 2 ? "written but unverifiable (core reads back 0)" : "NOT as the options ask (registers cannot change while the core is enabled)", btr, btrfd, nb, db, clk,
              nbt.brp, nbt.prop + nbt.ph1, nbt.ph2, nbt.sjw, "");
    }
    fault_poll(&b, 1);
    ph_t[2] = ph_now_ns();
    ctu_wr(b.core, CTU_INT_ENA_CLR, CTU_INT_ALL);
    ctu_wr(b.core, CTU_INT_STAT, CTU_INT_RXI | CTU_INT_DOI | CTU_INT_RXFI);
    ctu_wr(b.core, CTU_INT_ENA_SET, CTU_INT_RXI | CTU_INT_DOI);
    if (b.dev.irq >= 0) {
        struct sigevent ev;
        SIGEV_INTR_INIT(&ev);
        b.iid = InterruptAttachEvent(b.dev.irq, &ev, _NTO_INTR_FLAGS_TRK_MSK);
        if (b.iid == -1) logf_(&b, "InterruptAttachEvent(%d): %s; polling instead", b.dev.irq, strerror(errno));
    }
    /* Least privilege: from here on the back end only touches registers it has already mapped and
     * waits on the interrupt it has already attached. Drop privilege now, before the TX thread
     * runs (it was made before any privity was gained; scripts/secpol.sh checks this line). */
    ph_t[3] = ph_now_ns();
    char how[96];
    uint64_t td = ph_now_ns();
    int drc = be_drop_priv(how, sizeof(how));
    td = ph_now_ns() - td;
    if (drc == 0) logf_(&b, "privilege dropped after set-up (%s; took %.3f ms): ThreadCtl(IO) now refused", how, (double)td / 1e6);
    else logf_(&b, "WARNING: could not drop privilege (step %d: %s)", -drc, strerror(errno));

    sem_post(&b.tx_go);

    ph_t[4] = ph_now_ns();
    if (took) logf_(&b, "took over: lock to device %.3f ms, recovery %.3f ms, irq %.3f ms, privilege+thread %.3f ms",
                    (ph_t[1] - ph_t[0]) / 1e6, (ph_t[2] - ph_t[1]) / 1e6, (ph_t[3] - ph_t[2]) / 1e6, (ph_t[4] - ph_t[3]) / 1e6);
    /* Serving from here: the backlog drain below is ordinary service, not recovery. */
    atomic_store(&s->be_ready_ns, ph_now_ns());
    atomic_store(&s->be_state, PH_BE_SERVING);
    trace_logf(PH_TRACE_BE_SERVING, "phx be serving pid %d gen %u", getpid(), (unsigned)atomic_load(&s->generation));
    logf_(&b, "serving, software v%u (recovery took %.3f ms; started t=%.3f ms, serving t=%.3f ms)",
          (unsigned)PH_BE_SW_VERSION,
          (double)(atomic_load(&s->be_ready_ns) - atomic_load(&s->be_start_ns)) / 1e6,
          (double)atomic_load(&s->be_start_ns) / 1e6, (double)atomic_load(&s->be_ready_ns) / 1e6);
    rx_drain(&b);

    for (;;) {
        hb_beat(&b);
        if (b.iid != -1) {
            uint64_t t = 2000000;                           /* 2 ms safety net for lost edges */
            TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_INTR, NULL, &t, NULL);
            if (InterruptWait(0, NULL) == 0) atomic_fetch_add(&s->c_irqs, 1);
            ctu_wr(b.core, CTU_INT_STAT, CTU_INT_RXI | CTU_INT_DOI | CTU_INT_RXFI);
            rx_drain(&b);
            InterruptUnmask(b.dev.irq, b.iid);
            fault_poll(&b, 0);
        } else {
            rx_drain(&b);
            fault_poll(&b, 0);
            usleep(200);
        }
    }
    return 0;
}
