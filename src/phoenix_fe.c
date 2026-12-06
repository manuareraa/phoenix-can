/*
 * Phoenix CAN front end: a resource manager at /dev/canN/rx0 and /dev/canN/tx0 that answers
 * the standard <sys/can_dcmd.h> devctls, so stock canctl works. It never touches hardware:
 * frames go through the shared-memory rings to the back end, which may die and come back
 * without clients noticing. Its own state (receive queue, mailbox IDs) is in shared memory
 * too, so a restarted front end loses no queued frame; its clients see one error and reopen.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <signal.h>
#include <stdint.h>

struct ocb;
#define IOFUNC_OCB_T struct ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/can_dcmd.h>
#include "phoenix_shm.h"
#include "phoenix_fe.h"
#include "phoenix_devctl.h"

#define MAX_WAITERS 64

struct ocb {
    iofunc_ocb_t hdr;                /* must be first */
    int          is_rx;
};

struct waiter { int rcvid; struct ocb *ocb; };

static struct {
    struct ph_shm     *s;
    unsigned           unit;
    pthread_mutex_t    lock;
    iofunc_attr_t      rx_attr, tx_attr;
    struct waiter      w[MAX_WAITERS];
    int                nw;
    uint64_t           rx_irq_wakes;
} fe = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* ---- CAN_MSG <-> ctu_frame ----
 * In a CAN_MSG the ID type comes from ext.is_extended_mid, so a standard ID is the plain
 * 11-bit value (canctl -w 0x123,0 prints mid = 0x123). The bits-18..28 form in the QNX docs
 * is for the mailbox MID (GET/SET_MID) only. */

static void msg_to_frame(const CAN_MSG *m, struct ctu_frame *f)
{
    memset(f, 0, sizeof(*f));
    f->ide = m->ext.is_extended_mid != 0;
    f->id  = f->ide ? (m->mid & 0x1FFFFFFFu) : (m->mid & 0x7FFu);
    f->len = m->len > 64 ? 64 : m->len;
    f->fdf = f->len > 8;
    f->brs = f->fdf;
    f->rtr = !f->fdf && m->ext.is_remote_frame;
    memcpy(f->data, m->dat, f->len);
}

/* The frame comes from shared memory that the back end writes. Treat it as untrusted: a back
 * end that is corrupting memory must not be able to overflow the front end (freedom from
 * interference, docs/SAFETY.md). So clamp the length before copying. */
static void frame_to_msg(const struct ctu_frame *f, CAN_MSG *m)
{
    uint8_t n = f->len > sizeof(f->data) ? (uint8_t)sizeof(f->data) : f->len;
    memset(m, 0, sizeof(*m));
    m->mid = f->id;
    m->len = n;
    memcpy(m->dat, f->data, n);
    m->ext.is_extended_mid = f->ide;
    m->ext.is_remote_frame = f->rtr;
    /* ext.timestamp is in microseconds, wrapping at 2^32 (71.6 min). If the controller stamped the frame
     * (f->ts, ticks of its time base, ts_hz per second from the back end) it is the controller's time:
     * microseconds since that time base started. If the stamp is 0 (the controller gave none, the time
     * base is not wired, QEMU: see docs/DESIGN.md "Controller gaps") or the rate is unknown, it is this
     * front end's CLOCK_MONOTONIC when the frame is handed to the client. The two clocks do not share
     * an epoch, so a client that mixes frames from both sees them step. */
    uint32_t hz = atomic_load_explicit(&fe.s->hw_ts_hz, memory_order_relaxed);
    if (f->ts != 0 && hz != 0) m->ext.timestamp = (uint32_t)(((unsigned __int128)f->ts * 1000000u) / hz);
    else m->ext.timestamp = (uint32_t)(ph_now_ns() / 1000u);
}

/* Mailbox filter (CAN_DEVCTL_SET_MID + SET_MFILTER), software, in the front end. A frame is queued if
 *     ((frame_id_word ^ MID) & MFILTER) == 0
 * where frame_id_word is the CTU identifier word (a standard ID in bits 18..28, as GET/SET_MID use it; an
 * extended ID as its 29 bits). Bits set in MFILTER are compared, clear bits are ignored; MFILTER 0 (the
 * default) turns filtering off, so SET_MID alone changes nothing. A refused frame is consumed from the ring
 * like a queued one, so rx_tail still advances once per frame and a front-end restart repeats the same
 * decision for the frames after the last queued one. */
static inline int rx_accept(const struct ph_shm *s, const struct ctu_frame *f)
{
    uint32_t mf = s->mbox_mfilter[1] & 0x1FFFFFFFu;
    if (mf == 0) return 1;
    uint32_t w = f->ide ? (f->id & 0x1FFFFFFFu) : ((f->id & 0x7FFu) << 18);
    return ((w ^ s->mbox_mid[1]) & mf) == 0;
}

/* ---- OCBs ---- */

static struct ocb *ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr)
{
    (void)ctp;
    struct ocb *o = calloc(1, sizeof(*o));
    if (o) {
        o->is_rx = attr == &fe.rx_attr;
    }
    return o;
}

static void ocb_free(struct ocb *o)
{
    for (int i = 0; i < fe.nw; i++)
        if (fe.w[i].ocb == o) { MsgError(fe.w[i].rcvid, EBADF); fe.w[i--] = fe.w[--fe.nw]; }
    free(o);
}

static iofunc_funcs_t ocb_funcs = { .nfuncs = _IOFUNC_NFUNCS, .ocb_calloc = ocb_calloc, .ocb_free = ocb_free };
static iofunc_mount_t mountpoint = { .funcs = &ocb_funcs };

/* ---- Test-only crash points (front end) ----
 * PHOENIX_FE_CRASH=<point>:<n> makes the front end SIGKILL itself the n-th time it passes <point>
 * (each restarted front end inherits it and dies again n passes later), so its two RX crash windows
 * are hit on purpose, as the back end's are (PHOENIX_CRASH, scripts/crashpoints.sh). Added after
 * AI-written mutants that reorder these stores survived every random-kill test (ai/README.md).
 *   fe_rx_after_queue  frame copied into the client queue, ring slot not yet released
 *   fe_rx_after_reply  frame replied to a client, queue not yet advanced
 * Compiled in only with PH_FAULT_HOOKS, like the back end's hooks. */
enum { FCP_NONE, FCP_RX_AFTER_QUEUE, FCP_RX_AFTER_REPLY, FCP_COUNT };
#ifdef PH_FAULT_HOOKS
static const char *const fcp_names[FCP_COUNT] = { "", "fe_rx_after_queue", "fe_rx_after_reply" };
static int fcp_point;
static _Atomic unsigned long fcp_left;
static void fcp_init(void)
{
    const char *e = getenv("PHOENIX_FE_CRASH"), *c;
    if (!e || !(c = strchr(e, ':'))) return;
    for (int i = 1; i < FCP_COUNT; i++)
        if (strlen(fcp_names[i]) == (size_t)(c - e) && strncmp(e, fcp_names[i], (size_t)(c - e)) == 0) {
            unsigned long n = strtoul(c + 1, NULL, 0);
            if (n == 0) return;
            fcp_left = n; fcp_point = i;
            fprintf(stderr, "phoenix-fe[%d]: TEST crash point %s every %lu pass(es)\n", getpid(), fcp_names[i], n);
            return;
        }
    fprintf(stderr, "phoenix-fe: unknown crash point '%s' (ignored)\n", e);
}
static inline void fcp(int point)
{
    if (__builtin_expect(fcp_point == point, 0) && atomic_fetch_sub(&fcp_left, 1) == 1) {
        kill(getpid(), SIGKILL);     /* same as an outside kill -9, at an exact place */
        for (;;) pause();
    }
}
#else
static void fcp_init(void)
{
    if (getenv("PHOENIX_FE_CRASH")) fprintf(stderr, "phoenix-fe: PHOENIX_FE_CRASH ignored: fault hooks are not in this build (FAULT=0)\n");
}
#define fcp(point) ((void)0)
#endif

/* ---- receive path ---- */

/* One receive queue per mailbox, shared by its readers, as the dev-can-* drivers do
 * (CAN_DEVCTL_READ_CANMSG_EXT: "EAGAIN: there are no messages in the queue"). Frames that
 * arrive while no client has the device open wait in the queue, so a one-shot reader such
 * as `canctl -r` gets them. If nobody reads, the oldest frames are dropped and counted. */
static int reply_msg(int rcvid, const CAN_MSG *m)
{
    struct { struct _io_devctl_reply o; CAN_MSG m; } r;
    memset(&r.o, 0, sizeof(r.o));
    r.o.nbytes = sizeof(CAN_MSG);
    r.m = *m;
    return MsgReply(rcvid, EOK, &r, sizeof(r));
}

/* Hand the oldest queued frame to a waiting client. Reply first, then commit: a front end that
 * dies between the two can hand that one frame out twice, never lose it. If the reply fails
 * (the client went away), the frame stays for the next reader. 0 = queue empty. */
static int deliver(int rcvid)
{
    struct ph_shm *s = fe.s;
    uint64_t t = atomic_load_explicit(&s->q_tail, memory_order_relaxed);
    if (t == atomic_load_explicit(&s->q_head, memory_order_relaxed)) return 0;
    CAN_MSG m;
    frame_to_msg(&s->q[t % PH_FEQ].f, &m);
    if (reply_msg(rcvid, &m) == -1) return -1;
    fcp(FCP_RX_AFTER_REPLY);
    atomic_store_explicit(&s->q_tail, t + 1, memory_order_release);
    return 1;
}

/* rx_head and the ring slots are written by the back end, the process this design expects to fail.
 * Read them as untrusted: a corrupted rx_head must not make the front end loop 2^64 times or copy
 * from a slot that was never published. An impossible value is counted, logged once per back-end
 * generation, and refused (nothing is consumed) until the indices make sense again; the front end
 * keeps serving TX and its queued frames meanwhile. */
static uint32_t ring_err_gen = UINT32_MAX;
static void ring_error(struct ph_shm *s, const char *what, uint64_t a, uint64_t b)
{
    atomic_fetch_add(&s->c_fe_ring_errors, 1);
    uint32_t g = atomic_load(&s->generation);
    if (g == ring_err_gen) return;
    ring_err_gen = g;
    fprintf(stderr, "phoenix-fe: back end gen %u: %s (%llu, %llu): refused, RX paused until it makes sense\n",
            g, what, (unsigned long long)a, (unsigned long long)b);
}

static void pump_once(void)
{
    struct ph_shm *s = fe.s;
    uint64_t tail = atomic_load_explicit(&s->rx_tail, memory_order_relaxed);
    uint64_t head = atomic_load_explicit(&s->rx_head, memory_order_acquire);
    if (head - tail > PH_RING) { ring_error(s, "rx_head is not within one ring of rx_tail", head, tail); head = tail; }
    for (; tail != head; tail++) {
        const struct ph_slot *r = &s->rx[tail % PH_RING];
        if (r->seq != tail) { ring_error(s, "RX slot holds the wrong sequence number", r->seq, tail); break; }
        if (!rx_accept(s, &r->f)) {
            atomic_fetch_add(&s->c_fe_filtered, 1);
            atomic_store_explicit(&s->rx_tail, tail + 1, memory_order_release);
            continue;
        }
        uint64_t qh = atomic_load_explicit(&s->q_head, memory_order_relaxed);
        if (qh - atomic_load_explicit(&s->q_tail, memory_order_relaxed) >= PH_FEQ) {   /* nobody reads: drop oldest */
            atomic_fetch_add(&s->q_tail, 1);
            atomic_fetch_add(&s->q_overflows, 1);
        }
        struct ph_slot *q = &s->q[qh % PH_FEQ];
        q->seq = tail;
        q->f = r->f;
        atomic_store_explicit(&s->q_head, qh + 1, memory_order_release);   /* queued */
        fcp(FCP_RX_AFTER_QUEUE);
        atomic_store_explicit(&s->rx_tail, tail + 1, memory_order_release);
    }

    for (int i = 0; i < fe.nw; i++) {
        int r = deliver(fe.w[i].rcvid);
        if (r == 0) break;
        fe.w[i--] = fe.w[--fe.nw];                  /* delivered, or that client is gone */
    }
}

static void *pump_thread(void *arg)
{
    (void)arg;
    for (;;) {
        struct timespec to = ph_deadline(20000000);
        if (sem_timedwait_monotonic(&fe.s->rx_sem, &to) == 0) fe.rx_irq_wakes++;
        pthread_mutex_lock(&fe.lock);
        pump_once();
        pthread_mutex_unlock(&fe.lock);
    }
    return NULL;
}

/* ---- handlers (called with fe.lock held) ---- */

static int enqueue_tx(const CAN_MSG *m)
{
    struct ph_shm *s = fe.s;
    uint64_t head = atomic_load_explicit(&s->tx_head, memory_order_relaxed);
    if (head - atomic_load_explicit(&s->tx_done, memory_order_acquire) >= PH_RING) return EAGAIN;
    struct ph_slot *slot = &s->tx[head % PH_RING];
    slot->seq = head;
    msg_to_frame(m, &slot->f);
    atomic_store_explicit(&s->tx_head, head + 1, memory_order_release);
    sem_post(&s->tx_sem);
    return EOK;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, struct ocb *o)
{
    int st = iofunc_devctl_default(ctp, msg, &o->hdr);
    if (st != _RESMGR_DEFAULT) return st;

    void *data = _DEVCTL_DATA(msg->i);
    unsigned in = msg->i.nbytes;
    /* Trust what arrived, not what the client says it sent. */
    unsigned got = ctp->info.msglen > (_Ssize64t)sizeof(msg->i) ? (unsigned)(ctp->info.msglen - (_Ssize64t)sizeof(msg->i)) : 0;
    if (in > got) in = got;
    int nbytes = 0;
    struct ph_shm *s = fe.s;

    switch (msg->i.dcmd) {
    case CAN_DEVCTL_WRITE_CANMSG_EXT:
    case CAN_DEVCTL_TX_FRAME_RAW:
        if (in < sizeof(CAN_MSG)) return EINVAL;
        if ((st = enqueue_tx((CAN_MSG *)data)) != EOK) return st;
        break;

    case CAN_DEVCTL_READ_CANMSG_EXT:
    case CAN_DEVCTL_RX_FRAME_RAW_BLOCK:
    case CAN_DEVCTL_RX_FRAME_RAW_NOBLOCK: {
        if (!o->is_rx) return EINVAL;
        pump_once();
        if (deliver(ctp->rcvid) != 0) return _RESMGR_NOREPLY;
        if (msg->i.dcmd == CAN_DEVCTL_RX_FRAME_RAW_NOBLOCK || (o->hdr.ioflag & O_NONBLOCK)) return EAGAIN;
        if (fe.nw == MAX_WAITERS) return EAGAIN;
        fe.w[fe.nw++] = (struct waiter){ ctp->rcvid, o };
        return _RESMGR_NOREPLY;
    }

    case CAN_DEVCTL_GET_MID: *(uint32_t *)data = s->mbox_mid[o->is_rx]; nbytes = sizeof(uint32_t); break;
    case CAN_DEVCTL_SET_MID:
        if (in < sizeof(uint32_t)) return EINVAL;
        if (o->is_rx) pump_once();      /* frames already in the ring were taken under the old filter */
        s->mbox_mid[o->is_rx] = *(uint32_t *)data;
        break;
    case CAN_DEVCTL_GET_MFILTER: *(uint32_t *)data = s->mbox_mfilter[o->is_rx]; nbytes = sizeof(uint32_t); break;
    case CAN_DEVCTL_SET_MFILTER:
        if (in < sizeof(uint32_t)) return EINVAL;
        if (o->is_rx) pump_once();
        s->mbox_mfilter[o->is_rx] = *(uint32_t *)data;
        break;

    case CAN_DEVCTL_GET_INFO: {
        CAN_DEVCTL_INFO *i = data;
        memset(i, 0, sizeof(*i));
        snprintf(i->description, sizeof(i->description), "Phoenix CTU CAN FD be%u %s fe%u",
                 atomic_load(&s->generation), atomic_load(&s->be_state) == PH_BE_SERVING ? "serving" : "down",
                 atomic_load(&s->fe_generation));
        i->msgq_size = PH_FEQ;
        i->waitq_size = MAX_WAITERS;
        i->num_tx_mboxes = 1;
        i->num_rx_mboxes = 1;
        /* what the core holds, as the back end read it back (0 until a back end has served once) */
        i->bit_rate = atomic_load(&s->hw_nom_bps);
        i->bit_rate_prescaler = (uint16_t)atomic_load(&s->hw_brp);
        i->sync_jump_width = (uint8_t)atomic_load(&s->hw_sjw);
        i->time_segment_1 = (uint8_t)atomic_load(&s->hw_tseg1);
        i->time_segment_2 = (uint8_t)atomic_load(&s->hw_tseg2);
        i->autobus_on = 1;      /* bus-off recovery is automatic (ERCRST at once), not a timed one */
        nbytes = sizeof(*i);
        break;
    }
    case CAN_DEVCTL_GET_STATS: {
        CAN_DEVCTL_STATS *t = data;
        memset(t, 0, sizeof(*t));
        t->transmitted_frames   = (uint32_t)atomic_load(&s->c_tx);
        t->received_frames      = (uint32_t)atomic_load(&s->c_rx);
        t->hw_receive_overflows = (uint32_t)atomic_load(&s->c_overrun);
        t->sw_receive_q_full    = (uint32_t)atomic_load(&s->q_overflows);
        t->rx_interrupts        = (uint32_t)atomic_load(&s->c_irqs);
        t->total_interrupts     = t->rx_interrupts;
        t->error_warning_state_count = (uint32_t)atomic_load(&s->c_err_warning);
        t->error_passive_state_count = (uint32_t)atomic_load(&s->c_err_passive);
        t->bus_off_state_count  = (uint32_t)atomic_load(&s->c_bus_off);
        t->total_frame_errors   = atomic_load(&s->fc_err_norm) + atomic_load(&s->fc_err_fd);   /* the core's counters */
        nbytes = sizeof(*t);
        break;
    }
    case CAN_DEVCTL_ERROR: {
        /* Phoenix state through a standard devctl (canctl -e): generation and recovery counts */
        struct can_devctl_error *e = data;
        e->drvr1 = atomic_load(&s->generation);
        e->drvr2 = (uint32_t)atomic_load(&s->c_rx_lost);
        e->drvr3 = (uint32_t)atomic_load(&s->c_tx_recovered_tok);
        e->drvr4 = (uint32_t)atomic_load(&s->c_tx_resent);
        nbytes = sizeof(*e);
        break;
    }
    case PHOENIX_DEVCTL_GET_HEALTH: {
        struct phoenix_health *h = data;
        memset(h, 0, sizeof(*h));
        h->version = PHOENIX_HEALTH_VERSION;
        h->be_generation = atomic_load(&s->generation);
        h->fe_generation = atomic_load(&s->fe_generation);
        h->be_state = atomic_load(&s->be_state);
        h->alarm = atomic_load(&s->alarm);
        h->stall_starts = s->stall_starts;
        h->esc_win_count = s->esc_win_count;
        h->tx_backlog = (uint32_t)(atomic_load(&s->tx_head) - atomic_load(&s->tx_done));
        if (h->alarm) h->alarm_age_ms = (ph_now_ns() - atomic_load(&s->alarm_ns)) / 1000000ull;
        h->rx = atomic_load(&s->c_rx);                    h->tx = atomic_load(&s->c_tx);
        h->rx_lost = atomic_load(&s->c_rx_lost);          h->rx_resumed = atomic_load(&s->c_rx_resumed);
        h->tx_recovered_tok = atomic_load(&s->c_tx_recovered_tok);
        h->tx_resent = atomic_load(&s->c_tx_resent);      h->tx_errors = atomic_load(&s->c_tx_errors);
        h->core_resets = atomic_load(&s->c_core_resets);  h->hw_stalls = atomic_load(&s->c_hw_stalls);
        h->esc_resets = atomic_load(&s->c_esc_resets);    h->esc_rx_lost = atomic_load(&s->c_esc_rx_lost);
        h->alarms = atomic_load(&s->c_alarms);
        h->poison_rx = atomic_load(&s->c_poison_rx);      h->poison_tx = atomic_load(&s->c_poison_tx);
        h->poison_flush = atomic_load(&s->c_poison_flush);
        h->overruns = atomic_load(&s->c_overrun);         h->hb_fail = atomic_load(&s->c_hb_fail);
        h->fe_ring_errors = atomic_load(&s->c_fe_ring_errors);
        nbytes = sizeof(*h);
        break;
    }
    case PHOENIX_DEVCTL_GET_FAULT: {
        struct phoenix_fault *g = data;
        memset(g, 0, sizeof(*g));
        g->version = PHOENIX_FAULT_VERSION;
        g->state = atomic_load(&s->fc_state);
        g->rec = atomic_load(&s->fc_rec);           g->tec = atomic_load(&s->fc_tec);
        g->err_norm = atomic_load(&s->fc_err_norm); g->err_fd = atomic_load(&s->fc_err_fd);
        g->event_seq = atomic_load(&s->fc_event_seq);
        uint64_t en = atomic_load(&s->fc_event_ns);
        if (en) g->event_age_ms = (ph_now_ns() - en) / 1000000ull;
        g->err_warning = atomic_load(&s->c_err_warning);   g->err_passive = atomic_load(&s->c_err_passive);
        g->bus_off = atomic_load(&s->c_bus_off);           g->bus_off_recovered = atomic_load(&s->c_bus_off_recovered);
        g->clk_hz = atomic_load(&s->hw_clk_hz);  g->nom_bps = atomic_load(&s->hw_nom_bps);
        g->data_bps = atomic_load(&s->hw_data_bps);
        g->btr = atomic_load(&s->hw_btr);        g->btr_fd = atomic_load(&s->hw_btr_fd);
        g->ts_hz = atomic_load(&s->hw_ts_hz);    g->timing_ok = atomic_load(&s->hw_timing_ok);
        g->btr_set = atomic_load(&s->hw_btr_set); g->btr_fd_set = atomic_load(&s->hw_btr_fd_set);
        nbytes = sizeof(*g);
        break;
    }
    case PHOENIX_DEVCTL_CLEAR_ALARM: {
        /* Operator only: the caller's effective uid must be 0. */
        struct _client_info *ci = NULL;
        if (iofunc_client_info_ext(ctp, 0, &ci, 0) != EOK || !ci) return EPERM;
        int root = ci->cred.euid == 0;
        iofunc_client_info_ext_free(&ci);
        if (!root) return EPERM;
        if (!atomic_load(&s->alarm)) return EALREADY;
        /* The alarm is back-end state, read-only here: ask, and the back end clears it, restarts and
         * resets the controller (tx_parked, esc_ladder). */
        atomic_fetch_add(&s->alarm_clear_req, 1);
        fprintf(stderr, "phoenix-fe: alarm cleared by an operator; the back end restarts and resets the controller\n");
        break;
    }
    default:
        return ENOSYS;
    }
    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.nbytes = nbytes;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + nbytes);
}

static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, struct ocb *o)
{
    /* The unblock pulse carries the blocked client's rcvid in its value (ctp->rcvid is not it). */
    int rcvid = msg->value.sival_int;
    (void)ctp; (void)o;
    for (int i = 0; i < fe.nw; i++)
        if (fe.w[i].rcvid == rcvid) { fe.w[i] = fe.w[--fe.nw]; MsgError(rcvid, EINTR); break; }
    return _RESMGR_NOREPLY;
}

/* Permissions of /dev/canN/rx0 and tx0. 0660 (root and its group) by default, not 0666: any local
 * process could otherwise send CAN frames. phoenix-fe -m changes it. */
unsigned ph_fe_dev_mode = 0660;

int fe_run(struct ph_shm *s, unsigned unit, int quiet)
{
    fe.s = s;
    fe.unit = unit;
    fcp_init();

    /* A restarted front end: if it died after queueing a frame but before advancing rx_tail,
     * the frame is already in q; skip it in the ring so it is not queued twice. */
    uint64_t qh = atomic_load(&s->q_head);
    if (qh) {
        uint64_t next = s->q[(qh - 1) % PH_FEQ].seq + 1;
        if (next > atomic_load(&s->rx_tail)) atomic_store(&s->rx_tail, next);
    }
    unsigned fgen = atomic_fetch_add(&s->fe_generation, 1) + 1;

    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("phoenix-fe: dispatch_create"); return 1; }

    static resmgr_connect_funcs_t cf;
    static resmgr_io_funcs_t iof;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
    iof.devctl = io_devctl;
    iof.unblock = io_unblock;

    resmgr_attr_t ra;
    memset(&ra, 0, sizeof(ra));
    ra.nparts_max = 2;
    ra.msg_max_size = 2048;

    iofunc_attr_init(&fe.rx_attr, S_IFCHR | (ph_fe_dev_mode & 0777), NULL, NULL);
    iofunc_attr_init(&fe.tx_attr, S_IFCHR | (ph_fe_dev_mode & 0777), NULL, NULL);
    fe.rx_attr.mount = &mountpoint;
    fe.tx_attr.mount = &mountpoint;

    char path[64];
    snprintf(path, sizeof(path), "/dev/can%u/rx0", unit);
    if (resmgr_attach(dpp, &ra, path, _FTYPE_ANY, 0, &cf, &iof, &fe.rx_attr) == -1) { perror("phoenix-fe: attach rx0"); return 1; }
    snprintf(path, sizeof(path), "/dev/can%u/tx0", unit);
    if (resmgr_attach(dpp, &ra, path, _FTYPE_ANY, 0, &cf, &iof, &fe.tx_attr) == -1) { perror("phoenix-fe: attach tx0"); return 1; }

    pthread_t pt;
    if (pthread_create(&pt, NULL, pump_thread, NULL) != 0) { fprintf(stderr, "phoenix-fe: pump thread failed\n"); return 1; }
    atomic_store(&s->fe_pid, getpid());           /* serving: tests may now kill us */
    if (!quiet || fgen > 1)
        fprintf(stderr, "phoenix-fe[%d] gen %u: serving /dev/can%u/rx0 and /dev/can%u/tx0 (%llu frame(s) queued)\n", getpid(), fgen, unit, unit,
                (unsigned long long)(atomic_load(&s->q_head) - atomic_load(&s->q_tail)));

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) { perror("phoenix-fe: dispatch_block"); return 1; }
        pthread_mutex_lock(&fe.lock);
        dispatch_handler(ctp);
        pthread_mutex_unlock(&fe.lock);
    }
}
