/*
 * phoenix-step: kill the back end at every instruction boundary of one path, one kill per run.
 *
 * For each N in a range it: lets a fresh back end serve, stops it, puts exactly one test frame in
 * front of it, runs it to a breakpoint at the path's entry (rx_drain, tx_one, rx_recover or
 * tx_recover), single-steps N machine instructions of that thread with procfs (DCMD_PROC_RUN with
 * _DEBUG_RUN_STEP: only that thread moves, the others stay stopped), sends SIGKILL, starts a new
 * back end and checks that the frame came out exactly once and that no loss counter moved.
 * The kill lands on the instruction boundary the step stopped at: the process never runs again.
 * It is its own supervisor (spawns and restarts the back end), bus peer (CTU core 1) and client
 * (/dev/canN/rx0, tx0), so every frame is accounted for exactly.
 *
 *   phoenix-step -s rx|tx|rxrec|txrec -b entry_off [-B rec_off] [-M m] [-n from] [-m to] [-S stride]
 *                [-e be_path] [-u unit] [-c core] [-L be_log] [-t] [-q]
 *   entry_off: offset of the path's entry function in the back-end executable (from nm)
 *   rxrec/txrec: -b is rx_drain/tx_one (first kill, after -M m steps), -B rx_recover/tx_recover
 *   -n/-m: sweep N from..to (to = -1: up to K, the path's length, measured on the first run)
 *   -t: trace one run: print every step (ip, staging and FIFO state), no kill sweep
 * Lines: STEP <scen> n=<N> ip=<exe|lib>+0x<off> ... verdict=OK|FAIL, then SUMMARY.
 * Needs root (procfs control of the back end, PCI). Test tool only: never part of a deployment.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <pthread.h>
#include <unistd.h>
#include <sched.h>
#include <devctl.h>
#include <sys/wait.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/debug.h>
#include <sys/fault.h>
#include <sys/can_dcmd.h>
#include "ctucan_hw.h"
#include "ctucan_regs.h"
#include "phoenix_shm.h"

#define RPP(v) (((v) >> 16) & 0xFFFu)
#define MAXSEQ 65536

static struct {
    unsigned unit, core;
    const char *be_path, *be_log;
    struct ph_shm *shm;
    volatile uint8_t *c0, *peer;
    uint32_t id_rx, id_tx, nonce;
    volatile uint32_t rx_count[MAXSEQ], tx_count[MAXSEQ];
    volatile unsigned rx_other, tx_other, rx_bad, tx_bad;
    int txfd;
    pid_t pid;          /* current back end */
    int as;             /* its /proc/<pid>/as, -1 when not attached */
    uint64_t base;      /* its load address */
    int quiet;
} G = { .as = -1, .txfd = -1 };

/* ---------- test frames ---------- */

static void fill_payload(uint8_t *d, uint8_t len, uint32_t seq)
{
    uint32_t x = seq ^ G.nonce;
    memcpy(d, &seq, 4); memcpy(d + 4, &x, 4);
    for (unsigned i = 8; i < len; i++) d[i] = (uint8_t)(seq * 7u + i);
}

static int check_payload(const uint8_t *d, uint8_t len, uint32_t *seq)
{
    uint32_t x;
    if (len != 64) return 0;
    memcpy(seq, d, 4); memcpy(&x, d + 4, 4);
    if (x != (*seq ^ G.nonce) || *seq >= MAXSEQ) return 0;
    for (unsigned i = 8; i < len; i++) if (d[i] != (uint8_t)(*seq * 7u + i)) return 0;
    return 1;
}

static void *client_rx(void *arg)
{
    (void)arg;
    char path[64];
    snprintf(path, sizeof(path), "/dev/can%u/rx0", G.unit);
    for (;;) {
        int fd = open(path, O_RDWR);
        if (fd == -1) { usleep(1000); continue; }
        for (;;) {
            CAN_MSG m;
            if (devctl(fd, CAN_DEVCTL_READ_CANMSG_EXT, &m, sizeof(m), NULL) != EOK) break;
            uint32_t seq;
            if ((m.mid & 0x7FF) != G.id_rx) { G.rx_other++; continue; }
            if (!check_payload(m.dat, m.len, &seq)) { G.rx_bad++; continue; }
            G.rx_count[seq]++;
        }
        close(fd);
    }
    return NULL;
}

static void *peer_rx(void *arg)
{
    (void)arg;
    for (;;) {
        struct ctu_frame g;
        while (ctu_recv(G.peer, &g)) {
            uint32_t seq;
            if (g.id != G.id_tx) { G.tx_other++; continue; }
            if (!check_payload(g.data, g.len, &seq)) { G.tx_bad++; continue; }
            G.tx_count[seq]++;
        }
        usleep(200);
    }
    return NULL;
}

static int peer_send(uint32_t seq)
{
    struct ctu_frame f;
    memset(&f, 0, sizeof(f));
    f.id = G.id_rx; f.fdf = true; f.brs = true; f.len = 64;
    fill_payload(f.data, f.len, seq);
    return ctu_send(G.peer, &f);
}

static int client_send(uint32_t seq)
{
    char path[64];
    snprintf(path, sizeof(path), "/dev/can%u/tx0", G.unit);
    if (G.txfd == -1 && (G.txfd = open(path, O_RDWR)) == -1) return -1;
    CAN_MSG m;
    memset(&m, 0, sizeof(m));
    m.mid = G.id_tx; m.len = 64;
    fill_payload(m.dat, m.len, seq);
    for (int i = 0; i < 1000; i++) {
        int r = devctl(G.txfd, CAN_DEVCTL_WRITE_CANMSG_EXT, &m, sizeof(m), NULL);
        if (r == EOK) return 0;
        if (r != EAGAIN) { close(G.txfd); G.txfd = open(path, O_RDWR); }
        usleep(1000);
    }
    return -1;
}

/* ---------- procfs control ---------- */

static int dctl(int cmd, void *p, size_t n, unsigned timeout_ms)
{
    if (timeout_ms) {
        uint64_t ns = (uint64_t)timeout_ms * 1000000ull;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
    }
    return devctl(G.as, cmd, p, n, NULL);
}

static int run(unsigned flags, pthread_t tid)
{
    procfs_run r;
    memset(&r, 0, sizeof(r));
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, FLTBPT);
    sigaddset(&s, FLTTRACE);
    memcpy(&r.fault, &s, sizeof(r.fault));
    sigemptyset(&r.trace);
    r.flags = flags | _DEBUG_RUN_FAULT | _DEBUG_RUN_TRACE | _DEBUG_RUN_CLRFLT | _DEBUG_RUN_CLRSIG;
    r.tid = tid;
    return dctl(DCMD_PROC_RUN, &r, sizeof(r), 0);
}

static int brk(uint64_t addr, int add)
{
    procfs_break b;
    memset(&b, 0, sizeof(b));
    b.type = _DEBUG_BREAK_EXEC; b.size = add ? 0 : -1; b.addr = addr;
    return dctl(DCMD_PROC_BREAK, &b, sizeof(b), 0);
}

/* 0 stopped (st filled), ETIMEDOUT, or another errno. DCMD_PROC_WAITSTOP answers ENOTTY on this
 * target, so poll the status until the process reports a stop. */
static int waitstop(procfs_status *st, unsigned ms)
{
    static int wait_ok = 1;
    if (wait_ok) {
        memset(st, 0, sizeof(*st));
        int r = dctl(DCMD_PROC_WAITSTOP, st, sizeof(*st), ms);
        if (r != ENOTTY) return r;
        wait_ok = 0;
    }
    uint64_t end = ph_now_ns() + (uint64_t)ms * 1000000ull;
    for (unsigned i = 0; ; i++) {
        memset(st, 0, sizeof(*st));
        int r = dctl(DCMD_PROC_STATUS, st, sizeof(*st), 0);
        if (r != EOK) return r;
        if (st->flags & _DEBUG_FLAG_STOPPED) return 0;
        if (ph_now_ns() > end) return ETIMEDOUT;
        if (i > 200) usleep(100); else sched_yield();
    }
}

static int rd64(uint64_t addr, uint64_t *v)
{
    return pread(G.as, v, 8, (off_t)addr) == 8 ? 0 : -1;
}

/* "exe+0x..." for an address in the back end's own image, else "lib@0x<raw>" */
static void where(uint64_t ip, char *buf, size_t n)
{
    if (ip >= G.base && ip < G.base + 0x200000) snprintf(buf, n, "exe+0x%llx", (unsigned long long)(ip - G.base));
    else snprintf(buf, n, "lib@0x%llx", (unsigned long long)ip);
}

/* ---------- back-end life cycle ---------- */

static void detach(void) { if (G.as != -1) close(G.as); G.as = -1; }

/* Spawn a back end held at its first instruction and attach. */
static int be_spawn_held(void)
{
    posix_spawnattr_t a;
    posix_spawn_file_actions_t fa;
    posix_spawnattr_init(&a);
    posix_spawnattr_setxflags(&a, POSIX_SPAWN_HOLD);
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, G.be_log, O_WRONLY | O_CREAT | O_APPEND, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    char ub[16], cb[16];
    snprintf(ub, sizeof(ub), "%u", G.unit); snprintf(cb, sizeof(cb), "%u", G.core);
    char *argv[] = { (char *)G.be_path, "-u", ub, "-c", cb, NULL };
    extern char **environ;
    int r = posix_spawn(&G.pid, G.be_path, &fa, &a, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&a);
    if (r != 0) { printf("FAIL: spawn %s: %s\n", G.be_path, strerror(r)); return -1; }
    char p[48];
    snprintf(p, sizeof(p), "/proc/%d/as", G.pid);
    if ((G.as = open(p, O_RDWR)) == -1) { printf("FAIL: open %s: %s\n", p, strerror(errno)); return -1; }
    procfs_info pi;
    memset(&pi, 0, sizeof(pi));
    if (dctl(DCMD_PROC_INFO, &pi, sizeof(pi), 0) != EOK) { printf("FAIL: PROC_INFO\n"); return -1; }
    G.base = pi.base_address;
    procfs_status st;   /* a held child is not yet stopped for the debugger: make it so */
    if (dctl(DCMD_PROC_STOP, &st, sizeof(st), 1000) != EOK) { printf("FAIL: PROC_STOP held child: %s\n", strerror(errno)); return -1; }
    return 0;
}

static int wait_serving(uint32_t gen0, unsigned ms)
{
    uint64_t end = ph_now_ns() + (uint64_t)ms * 1000000ull;
    while (ph_now_ns() < end) {
        if (atomic_load(&G.shm->be_pid) == G.pid && atomic_load(&G.shm->be_state) == PH_BE_SERVING &&
            atomic_load(&G.shm->generation) != gen0) return 0;
        usleep(500);
    }
    return -1;
}

/* Let a held child go: debugger run, then SIGCONT (POSIX_SPAWN_HOLD is a job-control stop too). */
static int release(void)
{
    if (run(0, 0) != EOK) { printf("FAIL: run held child: %s\n", strerror(errno)); return -1; }
    kill(G.pid, SIGCONT);
    return 0;
}

/* Start a back end and let it run freely to SERVING. */
static int be_start_free(void)
{
    uint32_t gen0 = atomic_load(&G.shm->generation);
    if (be_spawn_held() != 0) return -1;
    if (release() != 0) return -1;
    if (wait_serving(gen0, 3000) != 0) { printf("FAIL: back end %d not serving\n", G.pid); return -1; }
    return 0;
}

/* SIGKILL the stopped back end and reap it. Returns how it was reaped (1 killed while still under
 * our control, 2 only after we let go, -1 not reaped). */
struct snap { uint32_t rpp, act, nw; uint64_t head, jr, done, crx, ctx; };
static void snap_read(struct snap *x)
{
    memset(x, 0, sizeof(*x));
    x->rpp = RPP(ctu_rd(G.c0, CTU_RX_POINTERS)); x->act = atomic_load(&G.shm->st_active);
    x->nw = atomic_load(&G.shm->st_nwords); x->head = atomic_load(&G.shm->rx_head);
    x->jr = atomic_load(&G.shm->tx_journal); x->done = atomic_load(&G.shm->tx_done);
    x->crx = atomic_load(&G.shm->c_rx); x->ctx = atomic_load(&G.shm->c_tx);
}
static unsigned g_drift;
/* SIGKILL goes to the stepped thread itself (SignalKill with its tid). A process-wide kill() is acted
 * on by whichever thread the kernel picks; with the back end's real-time threads on one core, the
 * stepped thread could then run on (a whole TX frame was seen) before the process died. */
static int be_kill(pthread_t tid)
{
    struct snap a, b;
    snap_read(&a);
    if (tid <= 0 || SignalKill(0, G.pid, tid, SIGKILL, SI_USER, 0) == -1) kill(G.pid, SIGKILL);
    int how = -1, status;
    for (int i = 0; i < 400; i++) {
        if (waitpid(G.pid, &status, WNOHANG) == G.pid) { how = 1; break; }
        usleep(500);
    }
    detach();
    if (how == -1 && waitpid(G.pid, &status, 0) == G.pid) how = 2;
    snap_read(&b);   /* the reaped back end must not have run one more instruction */
    if (memcmp(&a, &b, sizeof(a)) != 0) {
        g_drift++; how = -2;
        printf("DRIFT rpp %u>%u act %u>%u nw %u>%u head %llu>%llu jr 0x%llx>0x%llx done %llu>%llu c_rx %llu>%llu c_tx %llu>%llu\n",
               a.rpp, b.rpp, a.act, b.act, a.nw, b.nw, (unsigned long long)a.head, (unsigned long long)b.head,
               (unsigned long long)a.jr, (unsigned long long)b.jr, (unsigned long long)a.done, (unsigned long long)b.done,
               (unsigned long long)a.crx, (unsigned long long)b.crx, (unsigned long long)a.ctx, (unsigned long long)b.ctx);
    }
    return how;
}

/* ---------- one trial ---------- */

struct counters { uint64_t rx, tx, lost, resumed, tok, resent, prx, ptx, pfl, ovr, gen; };
static void ctr_read(struct counters *c)
{
    struct ph_shm *s = G.shm;
    c->rx = atomic_load(&s->c_rx); c->tx = atomic_load(&s->c_tx); c->lost = atomic_load(&s->c_rx_lost);
    c->resumed = atomic_load(&s->c_rx_resumed); c->tok = atomic_load(&s->c_tx_recovered_tok);
    c->resent = atomic_load(&s->c_tx_resent); c->prx = atomic_load(&s->c_poison_rx);
    c->ptx = atomic_load(&s->c_poison_tx); c->pfl = atomic_load(&s->c_poison_flush);
    c->ovr = atomic_load(&s->c_overrun); c->gen = atomic_load(&s->generation);
}

static uint64_t bp_entry, bp_rec;   /* offsets */
static int trace_pre;      /* tracing the steps before the first kill of a recovery scenario */
static uint32_t cur_seq;   /* the frame in flight (trace: has the peer seen it yet?) */

static int scen_tx, scen_rec, trace;

/* Bring the frame `seq` to the path entry in a stopped back end. 0 ok (stopped at the entry, *tid,
 * *ret = return address), 1 missed (the frame was taken without the breakpoint: retry), -1 error. */
static int arm_entry(uint32_t seq, pthread_t *tid, uint64_t *ret)
{
    procfs_status st;
    if (dctl(DCMD_PROC_STOP, &st, sizeof(st), 1000) != EOK) { printf("FAIL: PROC_STOP: %s\n", strerror(errno)); return -1; }
    uint64_t h0 = atomic_load(&G.shm->rx_head), d0 = atomic_load(&G.shm->tx_done);
    if (scen_tx) {
        if (client_send(seq) != 0) { printf("FAIL: client write\n"); return -1; }
    } else {
        if (peer_send(seq) != 0) { printf("FAIL: peer send\n"); return -1; }
        uint64_t end = ph_now_ns() + 200000000ull;
        while (ctu_rx_pending(G.c0) == 0 && ph_now_ns() < end) usleep(100);
        if (ctu_rx_pending(G.c0) == 0) { printf("FAIL: frame never reached core %u FIFO\n", G.core); return -1; }
    }
    uint64_t a = G.base + bp_entry;
    if (brk(a, 1) != EOK) { printf("FAIL: break at 0x%llx: %s\n", (unsigned long long)a, strerror(errno)); return -1; }
    if (run(0, 0) != EOK) { printf("FAIL: run: %s\n", strerror(errno)); return -1; }
    int r = waitstop(&st, 2000);
    brk(a, 0);
    if (r != EOK) { printf("FAIL: entry breakpoint not reached: %s\n", strerror(r)); return -1; }
    if (st.ip != a) { printf("FAIL: stopped at 0x%llx, not the entry 0x%llx (why %u)\n", (unsigned long long)st.ip, (unsigned long long)a, st.why); return -1; }
    int fresh = scen_tx ? atomic_load(&G.shm->tx_done) == d0 : (atomic_load(&G.shm->rx_head) == h0 && ctu_rx_pending(G.c0) > 0);
    if (!fresh) return 1;
    *tid = st.tid;
    if (rd64(st.sp, ret) != 0) { printf("FAIL: read return address\n"); return -1; }
    return 0;
}

/* Step thread tid up to n instructions, or until it returns to ret. Returns steps done; *ip the
 * final ip; *blocked = 1 if a step did not complete (the thread blocked in the kernel). */
/* Named states for the first kill of a recovery scenario (-M name): step until the state is reached,
 * so the kill lands at the same state whatever a timing-dependent poll loop did before it. */
static const char *m_name;        /* NULL: -M is a step count */
static struct snap m_start;
static int m_reached(void)
{
    struct snap x;
    snap_read(&x);
    if (!strcmp(m_name, "pop"))     return x.rpp != m_start.rpp;           /* first word popped, not yet counted */
    if (!strcmp(m_name, "mid"))     return x.nw >= 8 && x.act;             /* half way through the copy */
    if (!strcmp(m_name, "commit"))  return x.head != m_start.head;         /* published, flag not yet cleared */
    if (!strcmp(m_name, "journal")) return x.jr != m_start.jr;             /* TX journalled, not yet sent */
    if (!strcmp(m_name, "wire"))    { usleep(200); return G.tx_count[cur_seq] > 0; }   /* on the bus, not yet marked done */
    if (!strcmp(m_name, "done"))    return x.done != m_start.done;         /* marked done */
    return 1;
}

#define IN_EXE(a) ((a) >= G.base && (a) < G.base + 0x200000)

/* Freeze (1) or thaw (0) every thread but keep. */
static void freeze_others(pthread_t keep, int freeze)
{
    procfs_status st;
    for (pthread_t t = 1; ; t = st.tid + 1) {
        memset(&st, 0, sizeof(st));
        st.tid = t;
        if (dctl(DCMD_PROC_TIDSTATUS, &st, sizeof(st), 0) != EOK || st.tid < t) break;
        if (st.tid != keep) {
            pthread_t x = st.tid;
            dctl(freeze ? DCMD_PROC_FREEZETHREAD : DCMD_PROC_THAWTHREAD, &x, sizeof(x), 0);
        }
    }
}

/* The step entered a shared library (a call through the PLT): run the call to its return in Phoenix's
 * own code as one unit, with the other threads frozen. 0 ok (*st at the return), else an errno. */
static unsigned g_libcalls;
static int step_over_lib(pthread_t tid, procfs_status *st)
{
    uint64_t back;
    if (rd64(st->sp, &back) != 0 || !IN_EXE(back)) return EINVAL;
    if (brk(back, 1) != EOK) return errno;
    freeze_others(tid, 1);
    int r = run(0, 0) == EOK ? waitstop(st, 3000) : errno;
    if (r == ETIMEDOUT) dctl(DCMD_PROC_STOP, st, sizeof(*st), 1000);
    brk(back, 0);
    freeze_others(tid, 0);
    if (r == EOK && st->ip != back) r = EFAULT;
    if (r == EOK) g_libcalls++;
    return r;
}

/* Path fingerprint of the last step_n call: FNV-1a over the exe offsets of every step. g_ph is the
 * hash after the first k-1 steps, g_h after all k. The script checks that trial n+1's g_ph equals
 * trial n's g_h: then every trial ran the same path and the kills sit on consecutive boundaries of it. */
static uint32_t g_h, g_ph;
static void path_add(uint64_t ip)
{
    uint64_t v = ip - G.base;
    g_ph = g_h;
    for (int i = 0; i < 8; i++) { g_h ^= (uint8_t)(v >> (8 * i)); g_h *= 16777619u; }
}
static unsigned step_n(pthread_t tid, unsigned n, uint64_t ret, uint64_t *ip, int *blocked)
{
    procfs_status st;
    unsigned k = 0;
    *blocked = 0;
    g_h = g_ph = 2166136261u;
    if (dctl(DCMD_PROC_STATUS, &st, sizeof(st), 0) == EOK) *ip = st.ip;
    while (k < n && *ip != ret) {
        if (run(_DEBUG_RUN_STEP | _DEBUG_RUN_CURTID, tid) != EOK) { *blocked = 2; break; }
        if (waitstop(&st, 1000) != EOK) {
            *blocked = 1;
            dctl(DCMD_PROC_STOP, &st, sizeof(st), 1000);   /* stop it where it is */
            break;
        }
        if (!IN_EXE(st.ip)) {
            int e = step_over_lib(tid, &st);
            if (e != EOK) {
                printf("NOTE step-over of a library call from %s failed: %s\n", "path", strerror(e));
                *blocked = 3;
                *ip = st.ip;
                break;
            }
        }
        k++;
        *ip = st.ip;
        path_add(st.ip);
        if (m_name && n == ~0u && m_reached()) break;
        if (trace) {
            char w[300];
            where(st.ip, w, sizeof(w));
            uint32_t rp = ctu_rd(G.c0, CTU_RX_POINTERS);
            if (trace > 1) usleep(200);   /* -T: let the peer see a frame the step may have sent (slows TX: other path) */
            printf("%s k=%u ip=%s tid=%d flags=0x%x why=%u st_active=%u st_nwords=%u rpp=%u pending=%u rx_head=%llu tx_journal=0x%llx tx_done=%llu wire=%u\n",
                   trace_pre ? "TRACEPRE" : "TRACE", k, w, (int)st.tid, st.flags, st.why, atomic_load(&G.shm->st_active), atomic_load(&G.shm->st_nwords),
                   RPP(rp), ctu_rx_pending(G.c0), (unsigned long long)atomic_load(&G.shm->rx_head),
                   (unsigned long long)atomic_load(&G.shm->tx_journal), (unsigned long long)atomic_load(&G.shm->tx_done),
                   scen_tx ? G.tx_count[cur_seq] : 0u);
        }
    }
    return k;
}

static unsigned g_ok, g_fail, g_missed, g_blocked;

/* One kill at boundary n. Returns K seen (steps to return) when n is past the end, else n. */
static int trial(uint32_t seq, unsigned n, unsigned m, unsigned *k_out)
{
    struct counters c0, c1;
    pthread_t tid;
    uint64_t ret, ip = 0;
    int blocked = 0, r, how1 = 1;
    for (int tries = 0; ; tries++) {
        r = arm_entry(seq, &tid, &ret);
        if (r == 0) break;
        if (r < 0 || tries > 20) return -1;
        g_missed++;            /* frame went another way: let it finish, try with the next seq */
        run(0, 0);
        usleep(20000);
        seq++;
        if (seq >= MAXSEQ) return -1;
    }
    cur_seq = seq;
    ctr_read(&c0);
    char w[300] = "", wrec[300] = "";
    unsigned done, done1 = 0;
    const char *phase = "path";
    if (scen_rec) {
        /* first kill at m steps into the path, then a held back end: break at the recovery entry */
        if (m_name) snap_read(&m_start);
        trace_pre = 1;
        done1 = step_n(tid, m_name ? ~0u : m, ret, &ip, &blocked);
        trace_pre = 0;
        if (m_name && ip == ret) { printf("FAIL: state %s never reached on the path\n", m_name); return -1; }
        char wi[200];
        where(ip, wi, sizeof(wi));
        snprintf(wrec, sizeof(wrec), "%s@%u:%s", m_name ? m_name : "steps", done1, wi);
        how1 = be_kill(tid);   /* the first kill must be clean too */
        if (be_spawn_held() != 0) return -1;
        uint64_t a = G.base + bp_rec;
        if (brk(a, 1) != EOK) { printf("FAIL: break rec\n"); return -1; }
        procfs_status st;
        if (release() != 0) return -1;
        int wr = waitstop(&st, 3000);
        brk(a, 0);
        if (wr != EOK || st.ip != a) { printf("FAIL: recovery entry not reached (%s)\n", strerror(wr)); return -1; }
        tid = st.tid;
        if (rd64(st.sp, &ret) != 0) return -1;
        phase = "recovery";
    }
    done = step_n(tid, n, ret, &ip, &blocked);
    uint32_t ph = g_h, pph = g_ph;
    if (blocked) g_blocked++;
    where(ip, w, sizeof(w));
    int how = be_kill(tid);
    *k_out = done;
    if (be_start_free() != 0) return -1;
    /* exactly once: wait for the frame, then a little longer for a duplicate */
    volatile uint32_t *cnt = scen_tx ? G.tx_count : G.rx_count;
    uint64_t end = ph_now_ns() + 2000000000ull;
    while (cnt[seq] == 0 && ph_now_ns() < end) usleep(200);
    usleep(30000);
    ctr_read(&c1);
    unsigned got = cnt[seq];
    int lossctr = (c1.lost != c0.lost) || (c1.prx != c0.prx) || (c1.ptx != c0.ptx) || (c1.pfl != c0.pfl) || (c1.ovr != c0.ovr);
    const char *rec = "none";
    if (c1.resumed != c0.resumed) rec = "resumed";
    else if (c1.tok != c0.tok) rec = "tx_marked_done";
    else if (c1.resent != c0.resent) rec = "tx_resent";
    int ok = got == 1 && !lossctr && how > 0 && how1 > 0;
    ok ? g_ok++ : g_fail++;
    if (!G.quiet || !ok)
        printf("STEP %s%s n=%u%s%s%s%s ip=%s path=%08x prev=%08x killed=%s delivered=%u lost_ctr=%llu poison=%llu/%llu/%llu overrun=%llu recovery=%s blocked=%d verdict=%s\n",
               scen_tx ? "tx" : "rx", scen_rec ? "rec" : "", n, scen_rec ? " m=" : "", "", scen_rec ? wrec : "", how1 > 0 ? "" : " first_kill=DRIFT",
               w, ph, pph, how == 1 ? "while_stopped" : how == 2 ? "on_detach" : how == -2 ? "DRIFT" : "NO", got,
               (unsigned long long)(c1.lost - c0.lost), (unsigned long long)(c1.prx - c0.prx), (unsigned long long)(c1.ptx - c0.ptx),
               (unsigned long long)(c1.pfl - c0.pfl), (unsigned long long)(c1.ovr - c0.ovr), rec, blocked, ok ? "OK" : "FAIL");
    (void)phase; (void)done1;
    fflush(stdout);
    return (int)seq;
}

static void cleanup(void) { if (G.pid > 0) { kill(G.pid, SIGKILL); detach(); waitpid(G.pid, NULL, 0); } }

int main(int argc, char **argv)
{
    atexit(cleanup);
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *scen = NULL;
    long from = 0, to = -1, stride = 1;
    unsigned m = 0;
    G.be_path = "/tmp/phoenix-be"; G.be_log = "/tmp/phoenix-step-be.log";
    int opt;
    while ((opt = getopt(argc, argv, "s:b:B:M:n:m:S:e:u:c:L:tTq")) != -1) {
        switch (opt) {
        case 's': scen = optarg; break;
        case 'b': bp_entry = strtoull(optarg, NULL, 0); break;
        case 'B': bp_rec = strtoull(optarg, NULL, 0); break;
        case 'M': if (optarg[0] >= '0' && optarg[0] <= '9') m = (unsigned)strtoul(optarg, NULL, 0); else m_name = optarg; break;
        case 'n': from = strtol(optarg, NULL, 0); break;
        case 'm': to = strtol(optarg, NULL, 0); break;
        case 'S': stride = strtol(optarg, NULL, 0); break;
        case 'e': G.be_path = optarg; break;
        case 'u': G.unit = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'c': G.core = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'L': G.be_log = optarg; break;
        case 't': trace = 1; break;
        case 'T': trace = 2; break;
        case 'q': G.quiet = 1; break;
        default: scen = NULL; optind = argc; break;
        }
    }
    if (!scen || !bp_entry || stride < 1) goto usage;
    if (!strcmp(scen, "rx")) {} else if (!strcmp(scen, "tx")) scen_tx = 1;
    else if (!strcmp(scen, "rxrec")) scen_rec = 1; else if (!strcmp(scen, "txrec")) scen_tx = scen_rec = 1;
    else goto usage;
    if (scen_rec && !bp_rec) goto usage;

    struct ctu_dev d;
    if (ctu_open_flags(&d, pci_attachFlags_e_OWNER | pci_attachFlags_e_MULTI) != 0 || d.ncores < 2) { printf("FAIL: need two cores\n"); return 1; }
    G.c0 = d.core[G.core]; G.peer = d.core[G.core ^ 1];
    ctu_reset(G.peer);
    ctu_wr(G.peer, CTU_INT_ENA_CLR, CTU_INT_ALL);
    ctu_enable(G.peer, true);
    ctu_wr(G.peer, CTU_COMMAND, CTU_CMD_CDO);
    G.nonce = (uint32_t)ph_now_ns() | 1u;
    G.id_rx = 0x1A0u + (G.nonce & 0xF); G.id_tx = 0x2A0u + (G.nonce & 0xF);

    pthread_t t1, t2;
    pthread_create(&t1, NULL, client_rx, NULL);
    pthread_create(&t2, NULL, peer_rx, NULL);
    /* the back-end part of the shared memory exists once a back end has started: start one, then look */
    if (be_spawn_held() != 0) return 1;
    if (release() != 0) return 1;
    for (int i = 0; i < 300 && !(G.shm = ph_shm_view(G.unit)); i++) usleep(10000);
    if (!G.shm) { printf("FAIL: no /phoenix-can%u (is phoenix-fe running?)\n", G.unit); return 1; }
    if (wait_serving(0, 3000) != 0) {
        procfs_status st;
        memset(&st, 0, sizeof(st));
        int e = dctl(DCMD_PROC_STATUS, &st, sizeof(st), 0);
        printf("FAIL: first back end not serving (status %d: tid %d flags 0x%x why %u what %u ip 0x%llx state %u; shm pid %d state %u gen %u)\n",
               e, (int)st.tid, st.flags, st.why, st.what, (unsigned long long)st.ip, st.state,
               atomic_load(&G.shm->be_pid), atomic_load(&G.shm->be_state), atomic_load(&G.shm->generation));
        return 1;
    }
    printf("phoenix-step: scenario %s, entry +0x%llx%s, back end %s, load base 0x%llx\n", scen,
           (unsigned long long)bp_entry, scen_rec ? " then recovery" : "", G.be_path, (unsigned long long)G.base);

    uint32_t seq = 0;
    unsigned K = 0, k;
    uint64_t t0 = ph_now_ns();
    if (trace) {   /* one run: kill after the whole path (or from steps) */
        int r = trial(seq, from > 0 ? (unsigned)from : 1000000u, m, &k);
        printf("SUMMARY trace steps=%u ok=%u fail=%u drift=%u libcalls_stepped_over=%u secs=%.2f\n", k, g_ok, g_fail, g_drift, g_libcalls, (double)(ph_now_ns() - t0) / 1e9);
        return r < 0;
    }
    /* measure K: a run that steps to the end */
    int r = trial(seq++, 1000000u, m, &K);
    if (r < 0) return 1;
    seq = (uint32_t)r + 1;
    printf("K %u (measuring run verdict %s)\n", K, g_fail ? "FAIL" : "OK");
    unsigned meas_fail = g_fail;
    g_ok = g_fail = 0;
    long last = to < 0 || to > (long)K ? (long)K : to;
    for (long n = from; n <= last; n += stride) {
        r = trial(seq, (unsigned)n, m, &k);
        if (r < 0) { printf("FAIL: trial n=%ld aborted\n", n); break; }
        seq = (uint32_t)r + 1;
        if (seq >= MAXSEQ - 32) { printf("FAIL: out of sequence numbers\n"); break; }
    }
    usleep(200000);
    /* a late duplicate of any earlier frame is a failure too */
    unsigned dups = 0, other = G.rx_other + G.tx_other, bad = G.rx_bad + G.tx_bad;
    for (unsigned i = 0; i < seq; i++) if ((scen_tx ? G.tx_count[i] : G.rx_count[i]) > 1) dups++;
    printf("SUMMARY scen=%s K=%u range=%ld..%ld stride=%ld kills=%u ok=%u fail=%u measuring_fail=%u drift=%u libcalls_stepped_over=%u missed_arms=%u blocked_steps=%u late_dups=%u corrupt=%u other_ids=%u secs=%.1f\n",
           scen, K, from, last, stride, g_ok + g_fail, g_ok, g_fail, meas_fail, g_drift, g_libcalls, g_missed, g_blocked, dups, bad, other,
           (double)(ph_now_ns() - t0) / 1e9);
    return g_fail || meas_fail || dups || bad;
usage:
    fprintf(stderr, "usage: %s -s rx|tx|rxrec|txrec -b entry_off [-B rec_off] [-M m] [-n from] [-m to] [-S stride] [-e be] [-u unit] [-c core] [-L log] [-t|-T] [-q]\n", argv[0]);
    return 2;
}
