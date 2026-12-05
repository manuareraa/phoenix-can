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
#include "ctucan_hw.h"

#define PH_MAGIC     0x50484E58u     /* "PHNX" */
#ifndef PH_VERSION
#define PH_VERSION   8u              /* layout version: bump on any change to struct ph_shm */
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

struct ph_shm {
    uint32_t magic, version;
    uint32_t layout_size;            /* sizeof(struct ph_shm) of the build that made it */
    _Atomic uint32_t be_sw_version;  /* software version of the running back end (live-update proof) */

    /* back-end identity */
    _Atomic uint32_t generation;     /* +1 at every back-end start */
    _Atomic int32_t  be_pid;
    _Atomic uint32_t be_state;
    _Atomic uint64_t be_start_ns, be_ready_ns;   /* CLOCK_MONOTONIC */

    sem_t rx_sem;                    /* back end -> front end: new RX frames */
    sem_t tx_sem;                    /* front end -> back end: new TX frames */

    /* RX ring: back end produces, front end consumes */
    _Atomic uint64_t rx_head, rx_tail;
    struct ph_slot   rx[PH_RING];

    /* TX ring: front end produces, back end consumes */
    _Atomic uint64_t tx_head, tx_done;
    struct ph_slot   tx[PH_RING];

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

    /* Front-end state, kept here so a restarted front end has it. q is the one receive queue
     * of the RX mailbox (dev-can style); each entry keeps its rx-ring seq, so a front end that
     * died between "queued" and "rx_tail advanced" does not queue the frame twice. */
    _Atomic uint32_t fe_generation;  /* +1 at every front-end start */
    _Atomic int32_t  fe_pid;
    _Atomic uint64_t q_head, q_tail, q_overflows;
    uint32_t         mbox_mid[2];    /* SET/GET_MID per mailbox [tx, rx] */
    struct ph_slot   q[PH_FEQ];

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
#ifdef PH_TEST_PAD
    uint8_t          test_pad[PH_TEST_PAD];  /* test builds only: same layout version, different size (live-update.sh) */
#endif
};

static inline uint64_t ph_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline void ph_shm_init(struct ph_shm *s)
{
    memset(s, 0, sizeof(*s));
    s->magic = PH_MAGIC;
    s->version = PH_VERSION;
    s->layout_size = (uint32_t)sizeof(*s);
    sem_init(&s->rx_sem, 1, 0);
    sem_init(&s->tx_sem, 1, 0);
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&ma, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&s->be_lock, &ma);
    pthread_mutexattr_destroy(&ma);
}

/* ph_shm_create: new, empty /phoenix-canN (clean start). ph_shm_attach: reuse a compatible one
 * (front-end restart), create it if absent, refuse (NULL) if it exists but is incompatible; *reused
 * says which. ph_shm_open: back end. NULL on error. */
struct ph_shm *ph_shm_create(unsigned unit);
struct ph_shm *ph_shm_attach(unsigned unit, int *reused);
struct ph_shm *ph_shm_open(unsigned unit);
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
