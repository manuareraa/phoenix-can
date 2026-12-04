/*
 * Phoenix CAN front end: a resource manager at /dev/canN/rx0 and /dev/canN/tx0 that answers
 * the standard <sys/can_dcmd.h> devctls, so stock canctl works. It never touches hardware:
 * frames go through the shared-memory rings to the back end, which may die and come back
 * without clients noticing.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

struct ocb;
#define IOFUNC_OCB_T struct ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/can_dcmd.h>
#include "phoenix_shm.h"
#include "phoenix_fe.h"

#define HIST 4096u                   /* received frames kept for readers, power of two */
#define MAX_WAITERS 64

struct ocb {
    iofunc_ocb_t hdr;                /* must be first */
    int          is_rx;
    uint64_t     cursor;             /* next history entry this reader gets */
    uint32_t     mid;
};

struct waiter { int rcvid; struct ocb *ocb; };

static struct {
    struct ph_shm     *s;
    unsigned           unit;
    pthread_mutex_t    lock;
    iofunc_attr_t      rx_attr, tx_attr;
    struct ctu_frame   hist[HIST];
    uint64_t           hist_head;
    struct waiter      w[MAX_WAITERS];
    int                nw;
    uint64_t           sw_overflows, rx_irq_wakes;
} fe = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* ---- CAN_MSG <-> ctu_frame (canctl: standard IDs live in bits 18..28 of mid) ---- */

static void msg_to_frame(const CAN_MSG *m, struct ctu_frame *f)
{
    memset(f, 0, sizeof(*f));
    f->ide = m->ext.is_extended_mid != 0;
    f->id  = f->ide ? (m->mid & 0x1FFFFFFFu) : ((m->mid >> 18) & 0x7FFu);
    f->len = m->len > 64 ? 64 : m->len;
    f->fdf = f->len > 8;
    f->brs = f->fdf;
    f->rtr = !f->fdf && m->ext.is_remote_frame;
    memcpy(f->data, m->dat, f->len);
}

static void frame_to_msg(const struct ctu_frame *f, CAN_MSG *m)
{
    memset(m, 0, sizeof(*m));
    m->mid = f->ide ? f->id : (f->id << 18);
    m->len = f->len;
    memcpy(m->dat, f->data, f->len);
    m->ext.is_extended_mid = f->ide;
    m->ext.is_remote_frame = f->rtr;
    m->ext.timestamp = (uint32_t)(ph_now_ns() / 1000u);   /* front-end receive time, us */
}

/* ---- OCBs ---- */

static struct ocb *ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr)
{
    (void)ctp;
    struct ocb *o = calloc(1, sizeof(*o));
    if (o) {
        o->is_rx = attr == &fe.rx_attr;
        o->cursor = fe.hist_head;                 /* a new reader sees frames from now on */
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

/* ---- receive path ---- */

static int take(struct ocb *o, CAN_MSG *m)
{
    if (fe.hist_head - o->cursor > HIST) { fe.sw_overflows += fe.hist_head - o->cursor - HIST; o->cursor = fe.hist_head - HIST; }
    if (o->cursor == fe.hist_head) return 0;
    frame_to_msg(&fe.hist[o->cursor % HIST], m);
    o->cursor++;
    return 1;
}

static void reply_msg(int rcvid, const CAN_MSG *m)
{
    struct { struct _io_devctl_reply o; CAN_MSG m; } r;
    memset(&r.o, 0, sizeof(r.o));
    r.o.nbytes = sizeof(CAN_MSG);
    r.m = *m;
    MsgReply(rcvid, EOK, &r, sizeof(r));
}

static void pump_once(void)
{
    struct ph_shm *s = fe.s;
    uint64_t tail = atomic_load_explicit(&s->rx_tail, memory_order_relaxed);
    uint64_t head = atomic_load_explicit(&s->rx_head, memory_order_acquire);
    for (; tail != head; tail++) fe.hist[fe.hist_head++ % HIST] = s->rx[tail % PH_RING].f;
    atomic_store_explicit(&s->rx_tail, tail, memory_order_release);

    for (int i = 0; i < fe.nw; i++) {
        CAN_MSG m;
        if (take(fe.w[i].ocb, &m)) { reply_msg(fe.w[i].rcvid, &m); fe.w[i--] = fe.w[--fe.nw]; }
    }
}

static void *pump_thread(void *arg)
{
    (void)arg;
    for (;;) {
        struct timespec to;
        clock_gettime(CLOCK_REALTIME, &to);
        to.tv_nsec += 20000000; if (to.tv_nsec >= 1000000000) { to.tv_sec++; to.tv_nsec -= 1000000000; }
        if (sem_timedwait(&fe.s->rx_sem, &to) == 0) fe.rx_irq_wakes++;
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
        CAN_MSG m;
        pump_once();
        if (take(o, &m)) { *(CAN_MSG *)data = m; nbytes = sizeof(m); break; }
        if (msg->i.dcmd == CAN_DEVCTL_RX_FRAME_RAW_NOBLOCK || (o->hdr.ioflag & O_NONBLOCK)) return EAGAIN;
        if (fe.nw == MAX_WAITERS) return EAGAIN;
        fe.w[fe.nw++] = (struct waiter){ ctp->rcvid, o };
        return _RESMGR_NOREPLY;
    }

    case CAN_DEVCTL_GET_MID: *(uint32_t *)data = o->mid; nbytes = sizeof(uint32_t); break;
    case CAN_DEVCTL_SET_MID: if (in < sizeof(uint32_t)) return EINVAL; o->mid = *(uint32_t *)data; break;

    case CAN_DEVCTL_GET_INFO: {
        CAN_DEVCTL_INFO *i = data;
        memset(i, 0, sizeof(*i));
        snprintf(i->description, sizeof(i->description), "Phoenix CAN on CTU CAN FD (backend gen %u, %s)",
                 atomic_load(&s->generation), atomic_load(&s->be_state) == PH_BE_SERVING ? "serving" : "down");
        i->msgq_size = HIST;
        i->waitq_size = MAX_WAITERS;
        i->num_tx_mboxes = 1;
        i->num_rx_mboxes = 1;
        nbytes = sizeof(*i);
        break;
    }
    case CAN_DEVCTL_GET_STATS: {
        CAN_DEVCTL_STATS *t = data;
        memset(t, 0, sizeof(*t));
        t->transmitted_frames   = (uint32_t)atomic_load(&s->c_tx);
        t->received_frames      = (uint32_t)atomic_load(&s->c_rx);
        t->hw_receive_overflows = (uint32_t)atomic_load(&s->c_overrun);
        t->sw_receive_q_full    = (uint32_t)fe.sw_overflows;
        t->rx_interrupts        = (uint32_t)atomic_load(&s->c_irqs);
        t->total_interrupts     = t->rx_interrupts;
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

int fe_run(struct ph_shm *s, unsigned unit, int quiet)
{
    fe.s = s;
    fe.unit = unit;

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

    iofunc_attr_init(&fe.rx_attr, S_IFCHR | 0666, NULL, NULL);
    iofunc_attr_init(&fe.tx_attr, S_IFCHR | 0666, NULL, NULL);
    fe.rx_attr.mount = &mountpoint;
    fe.tx_attr.mount = &mountpoint;

    char path[64];
    snprintf(path, sizeof(path), "/dev/can%u/rx0", unit);
    if (resmgr_attach(dpp, &ra, path, _FTYPE_ANY, 0, &cf, &iof, &fe.rx_attr) == -1) { perror("phoenix-fe: attach rx0"); return 1; }
    snprintf(path, sizeof(path), "/dev/can%u/tx0", unit);
    if (resmgr_attach(dpp, &ra, path, _FTYPE_ANY, 0, &cf, &iof, &fe.tx_attr) == -1) { perror("phoenix-fe: attach tx0"); return 1; }

    pthread_t pt;
    if (pthread_create(&pt, NULL, pump_thread, NULL) != 0) { fprintf(stderr, "phoenix-fe: pump thread failed\n"); return 1; }
    if (!quiet) fprintf(stderr, "phoenix-fe[%d]: serving /dev/can%u/rx0 and /dev/can%u/tx0\n", getpid(), unit, unit);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) { perror("phoenix-fe: dispatch_block"); return 1; }
        pthread_mutex_lock(&fe.lock);
        dispatch_handler(ctp);
        pthread_mutex_unlock(&fe.lock);
    }
}
