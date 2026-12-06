/*
 * phoenix-harness: kill -9 the driver's hardware process under load and count what clients see.
 *
 *   sudo phoenix-harness -m phoenix|mono [-u unit] [-n frames] [-r rate_hz] [-k kills]
 *                        [-K kill_every_ms] [-W warmup_ms] [-f] [-T be|fe] [-E max_delta] [-D ontime_ms] [-R reopen_us]
 *   -T fe: kill the front end (phoenix-fe) instead of the back end; needs a supervisor for it.
 *
 * The driver stack must already be running on core 0 (scripts/compare.sh starts it).
 * This program plays both sides:
 *   - the bus peer on CTU core 1 (direct register access): sends "RX test" frames (id 0x100)
 *     that the client should receive, and collects "TX test" frames (id 0x200) the client sent;
 *   - an ordinary client of /dev/canN/rx0 and tx0 using the standard CAN devctls. Like any
 *     client of a conventional driver, on an error it reopens and retries the same frame;
 *     The reopen is immediate: on any devctl error the client closes the fd and calls open() again;
 *     while the path does not exist yet it retries every -R microseconds (default 500; -R 0 = a
 *     tight loop with no pause, the fastest reopen a client can do). The write that failed is
 *     re-sent after the reopen. A TX frame the driver accepted and then lost in flight raises no
 *     error, so no client-side retry can recover it: only driver-side state helps there.
 *   - the killer: SIGKILL to the hardware process every K ms (phoenix: phoenix-be's pid from
 *     shared memory; mono: the ctucan-mono process).
 * Every frame carries its sequence number, so loss, duplication and corruption are exact.
 * Frames are released on a fixed schedule, so per-frame latency (arrival - release) is exact too.
 * Three receiver views on top of the exact counts (lines E2E, ONTIME and ACTUATOR):
 *   E2E: what an AUTOSAR-E2E-style receiver would flag, frame by frame in arrival order, using the
 *        sequence number as its counter (modelled on the E2E counter check, not an AUTOSAR
 *        implementation): a repeat, a jump bigger than max_delta (default 2: one lost frame is
 *        tolerated), or a failed integrity check (bad payload or an ID nobody sent).
 *   ONTIME: of all frames sent, how many arrived within D ms of release (-D, default 10). A lost
 *        frame counts as never on time, so this is the fair latency view: the plain latency lines
 *        only cover frames that arrived at all.
 *   ACTUATOR: a stand-in for a node that acts on the latest setpoint and goes to its safe state when
 *        no NEWER setpoint arrives within a timeout (a deadline monitor, as CANopen heartbeat
 *        consumers and AUTOSAR E2E timeouts do). Each frame is a setpoint; a frame counts only if
 *        its sequence number is above every one seen before (a late duplicate or an old frame does
 *        not refresh it). For each timeout in a fixed sweep, trips = how many gaps between fresh
 *        setpoints were longer than it. Run with -r 100 for a 10 ms setpoint period. It is a model
 *        of the receiving application, computed from the same arrival timestamps, not a real ECU.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <signal.h>
#include <pthread.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/can_dcmd.h>
#include "ctucan_regs.h"
#include "phoenix_shm.h"

/* Test IDs: 0x100+r (peer -> client) and 0x200+r (client -> peer), r = this run's number (0..127).
 * Frames left over from an earlier run (still in a FIFO or ring) carry another r and are counted
 * as stale, never as delivered; the payload is also keyed by a per-run nonce. */
#define ID_RXBASE 0x100u
#define ID_TXBASE 0x200u
#define ID_RUNMASK 0x7Fu
#define MAX_KILLS 256

static struct {
    int        mono, fd64, kill_fe;
    unsigned   unit, n, rate, kills, kill_every_ms, warmup_ms;
    uint64_t   t0;
    volatile int stop, peer_done, tx_finished;
    /* RX direction: peer -> client */
    uint32_t  *rx_count; uint64_t *rx_first_ns, *rx_sent_ns; unsigned rx_corrupt; unsigned rx_errors;
    /* TX direction: client -> peer */
    uint32_t  *tx_count; uint64_t *tx_first_ns, *tx_wr_ns; unsigned tx_corrupt; unsigned tx_errors;
    unsigned   tx_written;
    volatile unsigned rx_sent;          /* frames the peer actually put on the bus */
    unsigned   peer_overruns;
    uint64_t   kill_ns[MAX_KILLS]; int kill_pid[MAX_KILLS]; unsigned nkills;
    uint64_t   start_lat[MAX_KILLS], ready_lat[MAX_KILLS]; unsigned nlat;   /* -T be: kill to new back end started / serving */
    uint64_t   rx_last_ns, tx_last_ns;     /* last arrival on each path */
    struct ph_shm *shm;
    uint32_t   id_rx, id_tx, nonce;       /* per run, see ID_RXBASE */
    unsigned   rx_stale, tx_stale;
    unsigned   rx_unknown, tx_unknown;    /* frames with an ID nobody sent: garbage made by the driver */
    uint32_t  *rx_order, *tx_order; unsigned rx_norder, tx_norder, order_cap;   /* seqs in arrival order */
    unsigned   e2e_max_delta, ontime_ms;
    unsigned   reopen_us;                 /* -R: pause between reopen attempts after a client error (0 = spin, no pause) */
} H;

static void order_add(uint32_t *v, unsigned *n, uint32_t seq) { if (*n < H.order_cap) v[(*n)++] = seq; }

static uint64_t period_ns(void) { return 1000000000ull / H.rate; }

static void sleep_until(uint64_t t)
{
    struct timespec ts = { (time_t)(t / 1000000000ull), (long)(t % 1000000000ull) };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

static void fill_payload(uint8_t *d, uint8_t len, uint32_t seq)
{
    uint32_t x = seq ^ H.nonce;
    memcpy(d, &seq, 4); memcpy(d + 4, &x, 4);
    for (unsigned i = 8; i < len; i++) d[i] = (uint8_t)(seq + i);
}

static int check_payload(const uint8_t *d, uint8_t len, uint32_t *seq)
{
    uint32_t x;
    if (len < 8) return 0;
    memcpy(seq, d, 4); memcpy(&x, d + 4, 4);
    if (x != (*seq ^ H.nonce)) return 0;
    for (unsigned i = 8; i < len; i++) if (d[i] != (uint8_t)(*seq + i)) return 0;
    return 1;
}

static uint8_t frame_len(void) { return H.fd64 ? 64 : 8; }

/* ---- bus peer on core 1 ---- */

static void peer_drain(volatile uint8_t *core)
{
    static unsigned pass;
    struct ctu_frame g;
    if ((++pass & 63) == 0 && (ctu_rd(core, CTU_STATUS) & CTU_ST_DOR)) {
        H.peer_overruns++;                              /* the peer itself dropped frames */
        ctu_wr(core, CTU_COMMAND, CTU_CMD_CDO);
    }
    while (ctu_recv(core, &g)) {
        uint32_t seq;
        if ((g.id & ~ID_RUNMASK) == ID_TXBASE && g.id != H.id_tx) { H.tx_stale++; continue; }
        if (g.id != H.id_tx) { H.tx_unknown++; continue; }
        if (!check_payload(g.data, g.len, &seq) || seq >= H.n) { H.tx_corrupt++; continue; }
        order_add(H.tx_order, &H.tx_norder, seq);
        if (H.tx_count[seq]++ == 0) H.tx_first_ns[seq] = ph_now_ns();
        H.tx_last_ns = ph_now_ns();
    }
}

static void *peer_thread(void *arg)
{
    volatile uint8_t *core = arg;
    struct ctu_frame f;
    uint64_t p = period_ns();
    /* Drain on every pass, even when behind schedule, so the peer's own FIFO never overflows. */
    for (unsigned i = 0; i < H.n; ) {
        peer_drain(core);
        if (ph_now_ns() < H.t0 + (uint64_t)i * p) continue;
        memset(&f, 0, sizeof(f));
        f.id = H.id_rx; f.len = frame_len(); f.fdf = H.fd64; f.brs = H.fd64;
        fill_payload(f.data, f.len, i);
        uint64_t ts = ph_now_ns();
        if (ctu_send(core, &f) == 0) { H.rx_sent_ns[i] = ts; H.rx_sent = ++i; }
    }
    H.peer_done = 1;
    while (!H.stop) { peer_drain(core); usleep(100); }
    return NULL;
}

/* ---- client side: plain devctls on /dev/canN ---- */

static int open_retry(const char *path, unsigned *errors)
{
    for (;;) {
        int fd = open(path, O_RDWR);
        if (fd != -1) return fd;
        if (H.stop) return -1;
        (void)errors;
        if (H.reopen_us) usleep(H.reopen_us);   /* -R 0: no pause at all, the fastest reopen loop a client can have */
    }
}

static void *client_rx_thread(void *arg)
{
    (void)arg;
    char path[64];
    snprintf(path, sizeof(path), "/dev/can%u/rx0", H.unit);
    int fd = open_retry(path, &H.rx_errors);
    while (!H.stop && fd != -1) {
        CAN_MSG m;
        int r = devctl(fd, CAN_DEVCTL_READ_CANMSG_EXT, &m, sizeof(m), NULL);
        if (r != EOK) {
            if (H.stop) break;
            H.rx_errors++;
            close(fd);
            fd = open_retry(path, &H.rx_errors);
            continue;
        }
        uint32_t seq;
        uint32_t id = m.mid & 0x7FF;
        if ((id & ~ID_RUNMASK) == ID_RXBASE && id != H.id_rx) { H.rx_stale++; continue; }
        if (id != H.id_rx) { H.rx_unknown++; continue; }
        if (!check_payload(m.dat, m.len, &seq) || seq >= H.n) { H.rx_corrupt++; continue; }
        order_add(H.rx_order, &H.rx_norder, seq);
        uint64_t t = ph_now_ns();
        if (H.rx_count[seq]++ == 0) H.rx_first_ns[seq] = t;
        H.rx_last_ns = t;
    }
    return NULL;
}

static void *client_tx_thread(void *arg)
{
    (void)arg;
    char path[64];
    snprintf(path, sizeof(path), "/dev/can%u/tx0", H.unit);
    int fd = open_retry(path, &H.tx_errors);
    uint64_t p = period_ns();
    for (unsigned i = 0; i < H.n && !H.stop && fd != -1; ) {
        sleep_until(H.t0 + (uint64_t)i * p);
        CAN_MSG m;
        memset(&m, 0, sizeof(m));
        m.mid = H.id_tx;
        m.len = frame_len();
        fill_payload(m.dat, m.len, i);
        int r = devctl(fd, CAN_DEVCTL_WRITE_CANMSG_EXT, &m, sizeof(m), NULL);
        if (r == EOK) { H.tx_wr_ns[i] = ph_now_ns(); i++; H.tx_written = i; continue; }
        if (r == EAGAIN) { usleep(200); continue; }        /* queue full: same frame again */
        H.tx_errors++;                                      /* driver gone: reopen, retry this frame */
        close(fd);
        fd = open_retry(path, &H.tx_errors);
    }
    H.tx_finished = 1;
    return NULL;
}

/* ---- killer ---- */

static int find_pid(const char *name)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    int found = -1;
    while (d && (e = readdir(d))) {
        char p[64], exe[256];
        int pid = atoi(e->d_name);
        if (pid <= 0) continue;
        snprintf(p, sizeof(p), "/proc/%d/exefile", pid);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        size_t n = fread(exe, 1, sizeof(exe) - 1, f);
        fclose(f);
        exe[n] = 0;
        const char *b = strrchr(exe, '/');
        b = b ? b + 1 : exe;
        if (strncmp(b, name, strlen(name)) == 0 && pid != getpid()) { found = pid; break; }
    }
    if (d) closedir(d);
    return found;
}

static int victim(void)
{
    if (H.mono) return find_pid("ctucan-mono");
    if (H.kill_fe) {   /* -T fe: the front end; wait until a new one (not the one we killed) serves */
        int pid = atomic_load(&H.shm->fe_pid);
        return (pid > 0 && (H.nkills == 0 || pid != H.kill_pid[H.nkills - 1])) ? pid : -1;
    }
    if (atomic_load(&H.shm->be_state) != PH_BE_SERVING) return -1;
    return atomic_load(&H.shm->be_pid);
}

static void *killer_thread(void *arg)
{
    (void)arg;
    for (unsigned k = 0; k < H.kills && k < MAX_KILLS && !H.stop; k++) {
        sleep_until(H.t0 + (uint64_t)(H.warmup_ms + k * H.kill_every_ms) * 1000000ull);
        if (H.peer_done) break;
        int pid = -1;
        for (int w = 0; w < 200 && (pid = victim()) <= 0; w++) usleep(1000);   /* wait for it to be back */
        if (pid <= 0) { printf("  kill %u: no victim to kill\n", k); continue; }
        H.kill_ns[H.nkills] = ph_now_ns();
        H.kill_pid[H.nkills] = pid;
        trace_logf(PH_TRACE_KILL, "phx kill pid %d n %u", pid, H.nkills + 1);
        if (kill(pid, SIGKILL) == 0) {
            H.nkills++;
            if (!H.mono && !H.kill_fe) {   /* time the restart: wait (up to 1 s) for a new back end to serve */
                uint64_t kt = H.kill_ns[H.nkills - 1];
                for (int w = 0; w < 5000 && !H.stop; w++) {
                    if (atomic_load(&H.shm->be_pid) != pid && atomic_load(&H.shm->be_state) == PH_BE_SERVING
                        && atomic_load(&H.shm->be_ready_ns) > kt) {
                        H.start_lat[H.nlat] = atomic_load(&H.shm->be_start_ns) - kt;
                        H.ready_lat[H.nlat] = atomic_load(&H.shm->be_ready_ns) - kt;
                        H.nlat++;
                        break;
                    }
                    usleep(200);
                }
            }
        }
    }
    return NULL;
}

/* ---- report ---- */

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* Latency = first arrival - release time: the response time a client sees, retries and queueing
 * included. TX release = the frame's slot in the schedule (the client writes it then). RX release
 * = the moment the peer handed it to its controller (the peer can fall behind schedule on a busy
 * bus; that backlog is the peer's, not the driver's). "after_kill" = released < 50 ms after a kill. */
#define KILL_WINDOW_NS 50000000ull
static void lat_line(const char *dir, const char *cls, uint64_t *v, unsigned n)
{
    if (!n) { printf("LATENCY %s %s n=0\n", dir, cls); return; }
    qsort(v, n, sizeof(*v), cmp_u64);
    double sum = 0, sq = 0;
    for (unsigned i = 0; i < n; i++) { double x = (double)v[i] / 1e3; sum += x; sq += x * x; }
    double mean = sum / n, sd = sq / n - mean * mean; { double r = sd > 1 ? sd : 1; if (sd > 0) for (int it = 0; it < 60; it++) r = 0.5 * (r + sd / r); sd = sd > 0 ? r : 0; }
    #define PCT(q) ((double)v[(unsigned)((double)(n - 1) * (q))] / 1e3)
    printf("LATENCY %s %s n=%u min_us=%.1f p50_us=%.1f p99_us=%.1f p999_us=%.1f max_us=%.1f mean_us=%.1f sd_us=%.1f\n",
           dir, cls, n, (double)v[0] / 1e3, PCT(0.5), PCT(0.99), PCT(0.999), (double)v[n - 1] / 1e3, mean, sd);
    #undef PCT
}

static void latency(const char *dir, const uint32_t *count, const uint64_t *first, const uint64_t *released, unsigned sent)
{
    uint64_t *q = malloc(sent * sizeof(uint64_t)), *k = malloc(sent * sizeof(uint64_t));
    unsigned nq = 0, nk = 0;
    if (!q || !k) return;
    for (unsigned i = 0; i < sent; i++) {
        if (!count[i]) continue;
        uint64_t rel = released ? released[i] : H.t0 + (uint64_t)i * period_ns();
        uint64_t l = first[i] > rel ? first[i] - rel : 0;
        int near = 0;
        for (unsigned j = 0; j < H.nkills && !near; j++)
            near = rel >= H.kill_ns[j] && rel < H.kill_ns[j] + KILL_WINDOW_NS;
        if (near) k[nk++] = l; else q[nq++] = l;
    }
    lat_line(dir, "normal", q, nq);
    if (H.nkills) lat_line(dir, "after_kill", k, nk);
    free(q); free(k);
}

static void tally(const char *dir, const uint32_t *count, const uint64_t *first, unsigned sent,
                  unsigned corrupt, unsigned errors, unsigned unknown)
{
    unsigned uniq = 0, dup = 0, lost = 0;
    for (unsigned i = 0; i < sent; i++) {
        if (count[i] == 0) lost++; else { uniq++; dup += count[i] - 1; }
    }
    /* service gap per kill: last arrival before the kill -> first arrival after it */
    double gmax = 0, gsum = 0; unsigned gn = 0;
    for (unsigned k = 0; k < H.nkills; k++) {
        uint64_t before = 0, after = UINT64_MAX;
        for (unsigned i = 0; i < sent; i++) {
            if (!count[i]) continue;
            if (first[i] <= H.kill_ns[k] && first[i] > before) before = first[i];
            if (first[i] > H.kill_ns[k] && first[i] < after) after = first[i];
        }
        if (!before || after == UINT64_MAX) continue;
        double g = (double)(after - before) / 1e6;
        if (g > gmax) gmax = g;
        gsum += g; gn++;
    }
    /* unknown= (frames with an ID nobody sent) goes last so the "lost=0 duplicated=0 corrupt=0 client_errors=0"
     * pattern the scripts grep for is unchanged; scripts that must also see unknown=0 check it separately. */
    printf("RESULT %s mode=%s sent=%u delivered=%u lost=%u duplicated=%u corrupt=%u client_errors=%u "
           "gap_max_ms=%.2f gap_mean_ms=%.2f unknown=%u\n",
           dir, H.mono ? "mono" : "phoenix", sent, uniq, lost, dup, corrupt, errors, gmax, gn ? gsum / gn : 0.0, unknown);
}

/* E2E-style receiver over the arrival order (see the top of this file). AUTOSAR E2E counter check
 * states: OK (delta 1), OK_SOME_LOST (1 < delta <= max_delta), WRONG_SEQUENCE (delta > max_delta),
 * REPEATED (delta 0); a counter going backwards is also flagged (as repeated: old data again).
 * Integrity failures are frames that failed the payload check or carried an ID nobody sent. */
static void e2e(const char *dir, const uint32_t *v, unsigned n, unsigned corrupt, unsigned unknown)
{
    unsigned ok = 0, ok_lost = 0, wrong = 0, rep = 0;
    int64_t last = -1;
    for (unsigned i = 0; i < n; i++) {
        int64_t d = last < 0 ? 1 : (int64_t)v[i] - last;
        if (d == 1) ok++;
        else if (d <= 0) { rep++; continue; }              /* keep the last good counter */
        else if (d <= (int64_t)H.e2e_max_delta) ok_lost++;
        else wrong++;
        last = v[i];
    }
    unsigned faults = wrong + rep + corrupt + unknown;
    printf("E2E %s max_delta=%u checked=%u ok=%u ok_some_lost=%u wrong_sequence=%u repeated=%u integrity_fail=%u "
           "faults=%u faults_per_kill=%.2f%s\n", dir, H.e2e_max_delta, n, ok, ok_lost, wrong, rep, corrupt + unknown,
           faults, H.nkills ? (double)faults / H.nkills : 0.0, n >= H.order_cap ? " (order log full: partial)" : "");
}

/* Of `sent` frames, how many arrived within ontime_ms of release (lost = never). */
static void ontime(const char *dir, const uint32_t *count, const uint64_t *first, const uint64_t *released, unsigned sent)
{
    unsigned on = 0, late = 0, lost = 0;
    uint64_t lim = (uint64_t)H.ontime_ms * 1000000ull;
    for (unsigned i = 0; i < sent; i++) {
        if (!count[i]) { lost++; continue; }
        uint64_t rel = released ? released[i] : H.t0 + (uint64_t)i * period_ns();
        if (first[i] <= rel + lim) on++; else late++;
    }
    printf("ONTIME %s deadline_ms=%u sent=%u on_time=%u late=%u lost=%u on_time_pct=%.3f\n",
           dir, H.ontime_ms, sent, on, late, lost, sent ? 100.0 * on / sent : 0.0);
}

/* OUTAGE: per kill, time from the kill to the first frame delivered after it (rx: read by the client;
 * tx: seen on the bus). At low rates this includes up to one frame period of waiting for the next frame.
 * RESTART (-m phoenix, back-end kills): kill to new back end started (supervisor notices the death and
 * spawns) and kill to serving (plus start-up and recovery), read from the shared memory. */
static void q3(uint64_t *v, unsigned n, double *med, double *mx)
{
    qsort(v, n, sizeof(*v), cmp_u64);
    *med = n ? v[(n - 1) / 2] / 1e6 : 0; *mx = n ? v[n - 1] / 1e6 : 0;
}
static void outage(const char *dir, const uint32_t *count, const uint64_t *first, unsigned sent)
{
    uint64_t v[MAX_KILLS]; unsigned n = 0;
    for (unsigned k = 0; k < H.nkills; k++) {
        uint64_t best = UINT64_MAX;
        for (unsigned i = 0; i < sent; i++) if (count[i] && first[i] > H.kill_ns[k] && first[i] < best) best = first[i];
        if (best != UINT64_MAX) v[n++] = best - H.kill_ns[k];
    }
    double med, mx; q3(v, n, &med, &mx);
    printf("OUTAGE %s kills=%u kill_to_next_frame_ms median=%.2f max=%.2f period_ms=%.2f\n", dir, n, med, mx, period_ns() / 1e6);
}

/* ACTUATOR view (see the top of this file). */
struct arr { uint64_t t; unsigned seq; };
static int arr_cmp(const void *a, const void *b)
{
    const struct arr *x = a, *y = b;
    return x->t < y->t ? -1 : x->t > y->t ? 1 : (x->seq < y->seq ? -1 : x->seq > y->seq);
}
/* ACTGAP: where the longest gap between fresh setpoints was, so a large one can be traced to its cause:
 * at_ms = gap start since the first release; since_kill_ms = gap start minus the last kill before the gap
 * ended (-1: no kill); for the setpoint that ended it: rel_ms = its release (rx: when the peer sent it;
 * tx: its slot in the schedule) and wr_ms = when the client's write returned (tx only), both relative to
 * the gap start. tx with a late wr_ms: the write call returned late (client thread or front end slow to
 * answer, not told apart); on-time wr_ms: the frame was held after the write (back end or bus). */
static void actuator(const char *dir, const uint32_t *count, const uint64_t *first, unsigned sent,
                     const uint64_t *released, const uint64_t *written)
{
    static const unsigned tmo[] = { 15, 20, 25, 30, 40, 50, 100 };
    unsigned trips[sizeof(tmo) / sizeof(tmo[0])] = { 0 }, n = 0, fresh = 0;
    struct arr *a = malloc((sent ? sent : 1) * sizeof(*a));
    if (!a) return;
    for (unsigned i = 0; i < sent; i++) if (count[i]) { a[n].t = first[i]; a[n].seq = i; n++; }
    qsort(a, n, sizeof(*a), arr_cmp);
    uint64_t last_t = 0, gmax = 0, g_t0 = 0; int64_t top = -1; unsigned g_from = 0, g_to = 0;
    for (unsigned i = 0; i < n; i++) {
        if ((int64_t)a[i].seq <= top) continue;        /* not newer: does not refresh the deadline */
        if (top >= 0) {
            uint64_t g = a[i].t - last_t;
            if (g > gmax) { gmax = g; g_from = (unsigned)top; g_to = a[i].seq; g_t0 = last_t; }
            for (unsigned k = 0; k < sizeof(tmo) / sizeof(tmo[0]); k++) if (g > (uint64_t)tmo[k] * 1000000ull) trips[k]++;
        }
        top = a[i].seq; last_t = a[i].t; fresh++;
    }
    printf("ACTUATOR %s period_ms=%.2f fresh=%u max_fresh_gap_ms=%.2f trips", dir, period_ns() / 1e6, fresh, gmax / 1e6);
    for (unsigned k = 0; k < sizeof(tmo) / sizeof(tmo[0]); k++) printf(" t%u=%u", tmo[k], trips[k]);
    printf(" kills=%u\n", H.nkills);
    if (gmax) {
        double sk = -1;
        for (unsigned k = 0; k < H.nkills; k++) if (H.kill_ns[k] <= g_t0 + gmax) sk = ((double)g_t0 - (double)H.kill_ns[k]) / 1e6;
        uint64_t rel = released ? released[g_to] : H.t0 + (uint64_t)g_to * period_ns();
        printf("ACTGAP %s gap_ms=%.2f from_seq=%u to_seq=%u at_ms=%.2f since_kill_ms=%.2f rel_ms=%.2f wr_ms=%.2f\n", dir,
               gmax / 1e6, g_from, g_to, ((double)g_t0 - (double)H.t0) / 1e6, sk, ((double)rel - (double)g_t0) / 1e6,
               written && written[g_to] ? ((double)written[g_to] - (double)g_t0) / 1e6 : -1.0);
    }
    free(a);
}

int main(int argc, char **argv)
{
    H.unit = 0; H.n = 20000; H.rate = 2000; H.kills = 10; H.kill_every_ms = 800; H.warmup_ms = 1000;
    H.e2e_max_delta = 2; H.ontime_ms = 10; H.reopen_us = 500;
    int opt; const char *mode = NULL;
    while ((opt = getopt(argc, argv, "m:u:n:r:k:K:W:fT:E:D:R:")) != -1) {
        switch (opt) {
        case 'm': mode = optarg; break;
        case 'u': H.unit = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'n': H.n = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'r': H.rate = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'k': H.kills = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'K': H.kill_every_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'W': H.warmup_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'f': H.fd64 = 1; break;
        case 'E': H.e2e_max_delta = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'R': H.reopen_us = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'D': H.ontime_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'T': H.kill_fe = strcmp(optarg, "fe") == 0; if (!H.kill_fe && strcmp(optarg, "be")) mode = NULL, optind = argc; break;
        default: mode = NULL; optind = argc; break;
        }
    }
    if (!mode || (strcmp(mode, "phoenix") && strcmp(mode, "mono")) || H.n == 0 || H.rate == 0) {
        fprintf(stderr, "usage: %s -m phoenix|mono [-u unit] [-n frames] [-r rate_hz] [-k kills] [-K ms] [-W ms] [-f] [-T be|fe] [-E max_delta] [-D ontime_ms] [-R reopen_us]\n", argv[0]);
        return 2;
    }
    H.mono = strcmp(mode, "mono") == 0;
    if (!H.mono && !(H.shm = ph_shm_view(H.unit))) { printf("FAIL: phoenix-fe not running (no /phoenix-can%u)\n", H.unit); return 1; }
    uint32_t gen0 = H.shm ? atomic_load(&H.shm->generation) : 0;
    uint64_t tk0 = H.shm ? atomic_load(&H.shm->c_takeovers) : 0;   /* hot-standby takeovers before the run */
    {   /* this run's number: one more than the last run's, so leftovers never match */
        unsigned r = 0;
        FILE *rf = fopen("/tmp/phoenix-harness.run", "r");
        if (rf) { if (fscanf(rf, "%u", &r) != 1) r = 0; fclose(rf); }
        r = (r + 1) & ID_RUNMASK;
        if ((rf = fopen("/tmp/phoenix-harness.run", "w"))) { fprintf(rf, "%u\n", r); fclose(rf); }
        H.id_rx = ID_RXBASE | r; H.id_tx = ID_TXBASE | r;
        H.nonce = (uint32_t)(ph_now_ns() ^ (r * 0x9E3779B1u)) | 1u;
    }

    H.rx_count = calloc(H.n, sizeof(uint32_t)); H.rx_first_ns = calloc(H.n, sizeof(uint64_t)); H.rx_sent_ns = calloc(H.n, sizeof(uint64_t));
    H.tx_count = calloc(H.n, sizeof(uint32_t)); H.tx_first_ns = calloc(H.n, sizeof(uint64_t)); H.tx_wr_ns = calloc(H.n, sizeof(uint64_t));
    H.order_cap = 2 * H.n + 1024;
    H.rx_order = calloc(H.order_cap, sizeof(uint32_t)); H.tx_order = calloc(H.order_cap, sizeof(uint32_t));
    if (!H.rx_count || !H.rx_first_ns || !H.rx_sent_ns || !H.tx_count || !H.tx_first_ns || !H.tx_wr_ns || !H.rx_order || !H.tx_order) { printf("FAIL: out of memory\n"); return 1; }

    struct ctu_dev d;
    if (ctu_open_flags(&d, pci_attachFlags_e_OWNER | pci_attachFlags_e_MULTI) != 0 || d.ncores < 2) { printf("FAIL: need core 1\n"); return 1; }
    volatile uint8_t *peer = d.core[1];
    ctu_reset(peer);
    ctu_wr(peer, CTU_INT_ENA_CLR, CTU_INT_ALL);     /* the peer polls; keep the shared IRQ quiet */
    ctu_enable(peer, true);
    ctu_wr(peer, CTU_COMMAND, CTU_CMD_CDO);

    printf("phoenix-harness: mode %s, %u frames each way at %u/s (%s), %u kills every %u ms after %u ms, client reopen pause %u us\n",
           mode, H.n, H.rate, H.fd64 ? "FD 64 bytes" : "classic 8 bytes", H.kills, H.kill_every_ms, H.warmup_ms, H.reopen_us);

    pthread_t tp, trx, ttx, tk;
    pthread_create(&trx, NULL, client_rx_thread, NULL);
    usleep(200000);                                     /* let the reader open before traffic */
    H.t0 = ph_now_ns() + 50000000ull;
    pthread_create(&tp, NULL, peer_thread, (void *)peer);
    pthread_create(&ttx, NULL, client_tx_thread, NULL);
    pthread_create(&tk, NULL, killer_thread, NULL);

    /* wait for both senders, but give up 5 s after the schedule ends (a driver that never comes back) */
    uint64_t deadline = H.t0 + (uint64_t)H.n * period_ns() + 5000000000ull;
    while ((!H.tx_finished || !H.peer_done) && ph_now_ns() < deadline) usleep(10000);
    if (!H.tx_finished) printf("note: client TX did not finish (driver did not come back); counted as lost\n");
    uint64_t end = ph_now_ns() + 2000000000ull;        /* 2 s for stragglers */
    while (ph_now_ns() < end) usleep(10000);
    H.stop = 1;
    pthread_join(tk, NULL);
    pthread_join(tp, NULL);

    printf("kills delivered: %u\n", H.nkills);
    printf("run ids 0x%03x/0x%03x; stale frames from earlier runs ignored: rx %u, tx %u\n", H.id_rx, H.id_tx, H.rx_stale, H.tx_stale);
    if (ctu_rd(peer, CTU_STATUS) & CTU_ST_DOR) H.peer_overruns++;
    printf("peer: sent %u of %u RX-test frames; peer RX overruns %u%s\n", H.rx_sent, H.n, H.peer_overruns,
           H.peer_overruns ? " (peer dropped frames: TX loss numbers are an upper bound)" : "");
    if (H.shm) printf("frontend: generation %u, queue overflows %llu\n", atomic_load(&H.shm->fe_generation),
               (unsigned long long)atomic_load(&H.shm->q_overflows));
    if (H.shm)
        printf("backend: restarts during run %u, generation %u, rx_lost %llu, rx_resumed %llu, tx_recovered_tok %llu, tx_resent %llu, overruns %llu, core_resets %llu, last recovery %.3f ms\n",
               atomic_load(&H.shm->generation) - gen0, atomic_load(&H.shm->generation), (unsigned long long)atomic_load(&H.shm->c_rx_lost),
               (unsigned long long)atomic_load(&H.shm->c_rx_resumed), (unsigned long long)atomic_load(&H.shm->c_tx_recovered_tok),
               (unsigned long long)atomic_load(&H.shm->c_tx_resent), (unsigned long long)atomic_load(&H.shm->c_overrun),
               (unsigned long long)atomic_load(&H.shm->c_core_resets),
               (double)(atomic_load(&H.shm->be_ready_ns) - atomic_load(&H.shm->be_start_ns)) / 1e6);
    if (H.shm)
        printf("guard: crash-loop drops rx %llu tx %llu, fifo flushes %llu\n", (unsigned long long)atomic_load(&H.shm->c_poison_rx),
               (unsigned long long)atomic_load(&H.shm->c_poison_tx), (unsigned long long)atomic_load(&H.shm->c_poison_flush));
    if (H.shm) printf("standby: takeovers during run %llu (restarts served by an already-running hot standby)\n",
                      (unsigned long long)(atomic_load(&H.shm->c_takeovers) - tk0));
    tally("rx", H.rx_count, H.rx_first_ns, H.rx_sent, H.rx_corrupt, H.rx_errors, H.rx_unknown);
    tally("tx", H.tx_count, H.tx_first_ns, H.n, H.tx_corrupt, H.tx_errors, H.tx_unknown);
    latency("rx", H.rx_count, H.rx_first_ns, H.rx_sent_ns, H.rx_sent);
    latency("tx", H.tx_count, H.tx_first_ns, NULL, H.n);
    e2e("rx", H.rx_order, H.rx_norder, H.rx_corrupt, H.rx_unknown);
    e2e("tx", H.tx_order, H.tx_norder, H.tx_corrupt, H.tx_unknown);
    ontime("rx", H.rx_count, H.rx_first_ns, H.rx_sent_ns, H.rx_sent);
    ontime("tx", H.tx_count, H.tx_first_ns, NULL, H.n);
    if (H.nkills) {
        outage("rx", H.rx_count, H.rx_first_ns, H.rx_sent);
        outage("tx", H.tx_count, H.tx_first_ns, H.n);
    }
    if (H.nlat) {
        double sm, sx, rm, rx; q3(H.start_lat, H.nlat, &sm, &sx); q3(H.ready_lat, H.nlat, &rm, &rx);
        printf("RESTART kills=%u kill_to_start_ms median=%.2f max=%.2f kill_to_serving_ms median=%.2f max=%.2f\n", H.nlat, sm, sx, rm, rx);
    }
    actuator("rx", H.rx_count, H.rx_first_ns, H.rx_sent, H.rx_sent_ns, NULL);
    actuator("tx", H.tx_count, H.tx_first_ns, H.n, NULL, H.tx_wr_ns);
    fflush(stdout);
    _exit(0);                                           /* the RX client may be blocked in devctl */
}
