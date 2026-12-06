/*
 * Phoenix CAN: the shared-memory object between the front end (stable, owns clients) and
 * the back end (crash-prone, owns the CTU core). See docs/DESIGN.md.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef PHOENIX_SHM_H
#define PHOENIX_SHM_H

#include <sys/neutrino.h>
#include <sys/trace.h>
#include <stdint.h>
#include <stdatomic.h>
#include <semaphore.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <stddef.h>
#include "ctucan_hw.h"

#define PH_MAGIC     0x50484E58u     /* "PHNX" */
#ifndef PH_VERSION
#define PH_VERSION   10u             /* layout version: bump on any change to struct ph_shm */
#endif
#define PH_RING      1024u           /* entries per ring, power of two */
#define PH_FEQ       4096u           /* front-end client receive queue (frames), power of two */
#define PH_STAGE_MAX 20u             /* words in the largest frame: 4 header + 16 data */

enum { PH_BE_NONE = 0, PH_BE_RECOVERING = 1, PH_BE_SERVING = 2 };
enum { PH_FLUSH_NONE = 0, PH_FLUSH_RRB = 1, PH_FLUSH_RESET = 2 };   /* st_flush */

struct ph_slot {
    uint64_t         seq;
    struct ctu_frame f;
};

/* The state is in three shared-memory objects, mapped next to each other so that the code sees one
 * struct with flat field names (ph_shm_map in src/phoenix_shm.c):
 *   /phoenix-canN       front-end part: header, everything the front end writes (TX ring, client queue)
 *   /phoenix-canN.sync  the two semaphores (both sides must write them: sem_wait changes the count)
 *   /phoenix-canN.be    back-end part: everything the back end writes (RX ring, journal, staging, guard)
 * Each side opens the other's part O_RDONLY and maps it PROT_READ, so a stray or wild write by a buggy
 * back end faults (the back end dies and is restarted) instead of corrupting the front end's queue, and
 * the front end cannot corrupt the back end's recovery state either. What the other side wrote is read
 * as untrusted (docs/SAFETY.md). Each part starts on a page boundary (PH_PAGE). */
#define PH_PAGE      4096u

struct ph_shm {
    /* ======== front-end part (/phoenix-canN, offset 0) ======== */
    uint32_t magic, version;
    uint32_t layout_size;            /* sizeof(struct ph_shm) of the build that made it */
    uint32_t fields_sig;             /* PH_FIELDS_SIG of the build that made it: where the fields end,
                                        before page padding (layout_size alone misses a small change
                                        that the page rounding absorbs) */

    /* Front-end state, kept here so a restarted front end has it. q is the one receive queue
     * of the RX mailbox (dev-can style); each entry keeps its rx-ring seq, so a front end that
     * died between "queued" and "rx_tail advanced" does not queue the frame twice. */
    _Atomic uint32_t fe_generation;  /* +1 at every front-end start */
    _Atomic int32_t  fe_pid;
    _Atomic uint64_t q_head, q_tail, q_overflows;
    uint32_t         mbox_mid[2];    /* SET/GET_MID per mailbox [tx, rx] */
    uint32_t         mbox_mfilter[2];/* SET/GET_MFILTER per mailbox: 1 bits are compared with mbox_mid, 0 = filtering off */
    _Atomic uint64_t c_fe_filtered;  /* RX frames the mailbox filter consumed without queueing them */
    _Atomic uint32_t alarm_clear_req;   /* +1 when an operator clears the alarm; the back end acts on it */
    _Atomic uint64_t c_fe_ring_errors;  /* front-end RX passes (about one per 20 ms) that found the RX
                                           ring indices or a slot impossible (a back end corrupting
                                           memory) and refused them: it grows for as long as the bad
                                           value stands, so it counts passes, not events */
    _Atomic uint64_t rx_tail;        /* RX ring: the front end consumes up to here */
    _Atomic uint64_t tx_head;        /* TX ring: the front end produces up to here */
    struct ph_slot   tx[PH_RING];    /* TX ring slots (front end writes, back end reads) */
    struct ph_slot   q[PH_FEQ];

    /* ======== sync part (/phoenix-canN.sync) ======== */
    _Alignas(PH_PAGE) sem_t rx_sem;  /* back end -> front end: new RX frames */
    sem_t tx_sem;                    /* front end -> back end: new TX frames */

    /* ======== back-end part (/phoenix-canN.be) ======== */
    _Alignas(PH_PAGE) _Atomic uint32_t be_sw_version;  /* software version of the running back end (live-update proof) */

    /* back-end identity */
    _Atomic uint32_t generation;     /* +1 at every back-end start */
    _Atomic int32_t  be_pid;
    _Atomic uint32_t be_state;
    _Atomic uint64_t be_start_ns, be_ready_ns;   /* CLOCK_MONOTONIC */

    /* RX ring: back end produces (rx_head, slots), front end consumes (rx_tail, in its part) */
    _Atomic uint64_t rx_head;
    struct ph_slot   rx[PH_RING];

    /* TX ring: the front end produces (tx_head, slots, in its part), the back end consumes */
    _Atomic uint64_t tx_done;

    /* TX journal: (seq << 4) | (buf + 1), written before TX_COMMAND; buf+1 == 0 means none */
    _Atomic uint64_t tx_journal;

    /* RX staging for the frame being read word by word from the FIFO */
    _Atomic uint32_t st_active;      /* 1 while a frame is being read */
    _Atomic uint64_t st_seq;         /* rx_head when the read started */
    _Atomic uint32_t st_start_ptr;   /* RX read pointer when the read started */
    _Atomic uint32_t st_nwords;      /* words read and stored so far */
    uint32_t         st_words[PH_STAGE_MAX];
    _Atomic uint32_t ptr_unit;       /* read-pointer step per word: 4 on QEMU (bytes); 0 = not yet seen */

    /* counters */
    _Atomic uint64_t c_tx, c_rx, c_overrun, c_rx_lost, c_rx_resumed, c_tx_recovered_tok,
                     c_tx_resent, c_tx_errors, c_irqs, c_core_resets,
                     c_hb_fail;      /* QPLMS heartbeat calls that failed */

    /* Crash-loop guard (docs/DESIGN.md "Poison frames"): RX and TX state when the last back end
     * started. A new back end that finds a direction unchanged while it had work knows the last
     * one died without moving anything in that direction. */
    uint32_t         snap_valid, snap_rpp, snap_st_active, snap_st_nwords;
    uint64_t         snap_rx_head, snap_tx_done;
    _Atomic uint32_t rx_touch_gen, tx_touch_gen;   /* last back-end generation that began handling an RX / TX frame */
    uint32_t         rx_streak, tx_streak;   /* starts in a row with that direction stuck */
    uint32_t         last_drop;              /* 1 RX, 2 TX: when both are stuck, alternate */
    uint32_t         snap_gen;               /* generation of the back end that took the snapshot */
    _Atomic uint32_t st_drop;                /* 1: the staged RX frame is being dropped, not published */
    _Atomic uint32_t core_init;              /* 1 once a back end has reset the core for this shared memory */
    _Atomic uint64_t c_poison_rx, c_poison_tx, c_poison_flush;   /* frames dropped / FIFO flushes by the guard */

    /* Escalation ladder (docs/DESIGN.md "Escalation ladder"): a wedged controller survives a
     * no-reset restart, so restarts that keep ending in a TX hardware stall escalate to a
     * controller reset, and resets that keep failing escalate to an alarm. */
    _Atomic uint32_t hw_stall_gen;           /* last back-end generation whose TX hardware wait ran over budget */
    _Atomic uint64_t hw_stall_ns;            /* when (CLOCK_MONOTONIC) */
    uint32_t         stall_starts;           /* back-end starts in a row that followed a stalled back end */
    uint32_t         esc_win_count;          /* escalation resets in the current window */
    uint64_t         esc_win_start_ns;       /* start of that window */
    _Atomic uint32_t alarm;                  /* 1: latched; TX parked, RX still served; cleared by an operator */
    _Atomic uint64_t alarm_ns;
    _Atomic uint32_t esc_request;            /* 1: the next back-end start resets the controller (alarm cleared) */
    _Atomic uint32_t alarm_clear_done;       /* alarm_clear_req value the back end has acted on */
    _Atomic uint64_t c_hw_stalls, c_esc_resets, c_esc_rx_lost, c_alarms;
    /* Hot standby. The serving back end holds be_lock (robust, process-shared) for its whole life. A
     * second back end blocks on it; when the holder dies the kernel hands the lock over (EOWNERDEAD)
     * and the standby recovers and serves without waiting for a new process to be spawned and loaded. */
    pthread_mutex_t  be_lock;
    _Atomic uint64_t c_takeovers;            /* starts that came from a waiting standby */
    /* RX flush record (docs/FORMAL.md "Findings 1 and 2, fixed"): written before the RX FIFO is flushed
     * (RRB) or the controller is reset by esc_reset, so a back end killed before it counted the loss
     * leaves the next start enough to count it (rx_flush_finish). The count can come out high, never low. */
    _Atomic uint64_t st_flush_base;          /* c_rx_lost before this flush: the count is stored as base + lost,
                                                so finishing it twice does not count it twice */
    _Atomic uint32_t st_flush;               /* PH_FLUSH_NONE, PH_FLUSH_RRB or PH_FLUSH_RESET */
    _Atomic uint32_t st_flush_c1;            /* RX_FR_CTR, read before the pending count */
    _Atomic uint32_t st_flush_n;             /* frames known lost then: pending, plus the cut frame for RRB */
    /* Controller facts the back end publishes for the front end's GET_INFO / GET_STATS / GET_FAULT. The
     * front end reads them as untrusted. */
    _Atomic uint32_t hw_clk_hz, hw_ts_hz;           /* core clock assumed; controller time-base rate (0 = none known) */
    _Atomic uint32_t hw_btr, hw_btr_fd;             /* BTR and BTR_FD as read back from the core */
    _Atomic uint32_t hw_nom_bps, hw_data_bps;       /* the rates those registers give at hw_clk_hz */
    _Atomic uint32_t hw_brp, hw_sjw, hw_tseg1, hw_tseg2;   /* nominal: prescaler, SJW, PROP+PH1, PH2 (time quanta) */
    _Atomic uint32_t hw_timing_ok;                  /* 1: read back equals what was written; 2: the core reads back 0 (not implemented, QEMU): unverifiable; 0: mismatch */
    _Atomic uint32_t hw_btr_set, hw_btr_fd_set;     /* the words the last core reset wrote (kept across a back-end restart; 0 before the first reset) */
    /* Fault confinement (sampled about every 5 ms; docs/DESIGN.md "Controller gaps"). fc_state: 0 error-active,
     * 1 error-passive, 2 bus-off, 3 integrating (just enabled or just told to reintegrate, not yet error-active). */
    _Atomic uint32_t fc_state, fc_rec, fc_tec, fc_err_norm, fc_err_fd, fc_event_seq;
    _Atomic uint64_t fc_event_ns;                   /* CLOCK_MONOTONIC of the last state change */
    _Atomic uint64_t c_err_warning, c_err_passive, c_bus_off, c_bus_off_recovered;
#ifdef PH_TEST_PAD
    uint8_t          test_pad[PH_TEST_PAD];  /* test builds only: same layout version, different size (live-update.sh) */
#endif
    uint8_t          be_fields_end_[];       /* marker: where the back-end fields end (PH_FIELDS_SIG) */
};
/* Where the front-end and back-end fields end, before the page padding, in one word. A build that
 * adds or grows a field changes it even when sizeof(struct ph_shm) stays the same. */
#define PH_FIELDS_SIG ((uint32_t)(offsetof(struct ph_shm, q) + sizeof(((struct ph_shm *)0)->q)) * 31u + \
                       (uint32_t)offsetof(struct ph_shm, be_fields_end_))

static inline uint64_t ph_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Where each part starts and how big it is (each a multiple of PH_PAGE). */
#define PH_OFF_SYNC  offsetof(struct ph_shm, rx_sem)
#define PH_OFF_BE    offsetof(struct ph_shm, be_sw_version)
_Static_assert(offsetof(struct ph_shm, rx_sem) % PH_PAGE == 0, "sync part must start on a page");
_Static_assert(offsetof(struct ph_shm, be_sw_version) % PH_PAGE == 0, "back-end part must start on a page");
_Static_assert(sizeof(struct ph_shm) % PH_PAGE == 0, "back-end part must end on a page");

/* Absolute CLOCK_MONOTONIC deadline ns from now, for sem_timedwait_monotonic and
 * pthread_mutex_timedlock_monotonic: a wall-clock step (NTP, date) cannot stretch or cut a wait. */
static inline struct timespec ph_deadline(uint64_t ns)
{
    struct timespec to;
    clock_gettime(CLOCK_MONOTONIC, &to);
    to.tv_sec += (time_t)(ns / 1000000000ull);
    to.tv_nsec += (long)(ns % 1000000000ull);
    if (to.tv_nsec >= 1000000000) { to.tv_sec++; to.tv_nsec -= 1000000000; }
    return to;
}

/* I/O privilege for this thread only (in/out, InterruptDisable): _NTO_TCTL_IO_LEVEL is QNX's
 * preferred form; the older _NTO_TCTL_IO also passed the privilege on to threads made later. */
#define PH_IO_PRIV() ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)(uintptr_t)_NTO_IO_LEVEL_1)

static inline void ph_shm_init(struct ph_shm *s)
{
    memset(s, 0, sizeof(*s));
    sem_init(&s->rx_sem, 1, 0);
    sem_init(&s->tx_sem, 1, 0);
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&ma, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&s->be_lock, &ma);
    pthread_mutexattr_destroy(&ma);
    /* The header last, magic after the rest: a back end that attaches while this runs is refused
     * (wrong magic) instead of using a semaphore or mutex that is not initialised yet. */
    s->version = PH_VERSION;
    s->layout_size = (uint32_t)sizeof(*s);
    s->fields_sig = PH_FIELDS_SIG;
    __atomic_store_n(&s->magic, PH_MAGIC, __ATOMIC_RELEASE);
}

/* Front end: its part read-write, the back end's part read-only. Back end: the reverse.
 * ph_shm_create: new, empty /phoenix-canN* (clean start). ph_shm_attach: reuse a compatible one
 * (front-end restart), create it if absent, refuse (NULL) if it exists but is incompatible; *reused
 * says which. ph_shm_open: back end. NULL on error. */
struct ph_shm *ph_shm_create(unsigned unit);
struct ph_shm *ph_shm_attach(unsigned unit, int *reused);
struct ph_shm *ph_shm_open(unsigned unit);
/* ph_shm_view: all three parts read-only (test tools that only look: harness, fuzz). */
struct ph_shm *ph_shm_view(unsigned unit);
/* ph_shm_check: is /phoenix-canN usable by this build? 0 yes; -1 missing; -2 incompatible
 * (a message saying why is printed). Touches nothing. Used before a live update. */
int ph_shm_check(unsigned unit, int verbose);


/* Kernel-trace user events (trace_logf, class _NTO_TRACE_USER), seen by tracelogger/traceprinter
 * next to the kernel's own process and scheduling events (scripts/trace.sh). Without a running
 * tracelogger, or without the trace ability, the call does nothing useful and costs ~nothing. */
#define PH_TRACE_BE_START   (_NTO_TRACE_USERFIRST + 1)   /* phoenix-be entered be_run */
#define PH_TRACE_BE_SERVING (_NTO_TRACE_USERFIRST + 2)   /* phoenix-be serving again */
#define PH_TRACE_BE_HANG    (_NTO_TRACE_USERFIRST + 3)   /* PHOENIX_HANG test point reached */
#define PH_TRACE_KILL       (_NTO_TRACE_USERFIRST + 4)   /* phoenix-harness sends SIGKILL */

#endif
