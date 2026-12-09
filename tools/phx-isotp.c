/*
 * phx-isotp: a diagnostic flash session over /dev/canN. Two roles, one binary:
 *   phx-isotp tester -u unit -f image [options]   UDS client: programs a 1 MB image into the ECU
 *   phx-isotp ecu    -u unit [options]            ECU simulator: UDS server that stores and hashes it
 * SPDX-License-Identifier: Apache-2.0
 *
 * Transport: ISO 15765-2 (ISO-TP) over CAN FD, normal addressing, 11-bit IDs (tester 0x7E0 -> ECU,
 * ECU 0x7E8 -> tester by default), TX_DL 64. Frame types:
 *   single frame (SF)       0x0L + data (L <= 7), or 0x00 LL + data (CAN FD, 8..62 bytes)
 *   first frame (FF)        0x1H LL + data (12-bit length, 8..4095), or 0x10 0x00 + 32-bit length
 *   consecutive frame (CF)  0x2N + data, N = sequence number 1..15, 0, 1, ...
 *   flow control (FC)       0x3S BS STmin: S 0 continue / 1 wait / 2 overflow; BS frames per block
 *                           (0 = no limit); STmin minimum gap 0..127 ms or 0xF1..0xF9 = 100..900 us
 * Application: ISO 14229-1 (UDS) services 0x10 DiagnosticSessionControl, 0x34 RequestDownload,
 * 0x36 TransferData (blockSequenceCounter 1, 2, ... 0xFF, 0x00, ...), 0x37 RequestTransferExit,
 * negative response 0x7F SID NRC (0x78 = response pending). Our ECU puts the SHA-256 of what it
 * received in the 0x37 response (a manufacturer-specific transferResponseParameterRecord).
 *
 * Written from public descriptions of the frame formats and services only (no code from other
 * implementations). Not a certified stack: no extended or mixed addressing, no functional
 * addressing, no security access, no erase routine.
 *
 * The client uses only the documented QNX CAN devctls (CAN_DEVCTL_WRITE_CANMSG_EXT and
 * CAN_DEVCTL_READ_CANMSG_EXT), the same calls a client of any QNX dev-can-* driver makes. Read
 * timeouts use QNX kernel timeouts on the message pass (TimerTimeout on the devctl's send/reply).
 * Like any robust client, it reopens the device if a call fails (the driver went away) and resends
 * the frame whose write failed. Timeouts are generous (2 s per frame, 3 s per response) so a
 * driver restart of a few ms can never time a session out by itself: if a session fails, a frame
 * was lost, duplicated or reordered.
 *
 * Output: progress lines, then one "RESULT flash: PASS|FAIL ..." line (tester) or
 * "ECU RESULT ..." line (ECU). Exit 0 on success.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/stat.h>
#ifdef __QNXNTO__
#include <devctl.h>
#include <sys/neutrino.h>
#include <sys/can_dcmd.h>
#endif

/* ------------------------------------------------------------------ SHA-256 (FIPS 180-4) */

struct sha256 { uint32_t h[8]; uint64_t n; uint8_t buf[64]; unsigned used; };

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(struct sha256 *c, const uint8_t *p)
{
    uint32_t w[64], a, b, d, e, f, g, h, cc, t1, t2;
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3]; e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (int i = 0; i < 64; i++) {
        t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & cc) ^ (b & cc));
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha_init(struct sha256 *c)
{
    static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(c->h, iv, sizeof(iv)); c->n = 0; c->used = 0;
}

static void sha_update(struct sha256 *c, const uint8_t *p, size_t len)
{
    c->n += len;
    while (len) {
        unsigned k = 64 - c->used;
        if (k > len) k = (unsigned)len;
        memcpy(c->buf + c->used, p, k);
        c->used += k; p += k; len -= k;
        if (c->used == 64) { sha_block(c, c->buf); c->used = 0; }
    }
}

static void sha_final(struct sha256 *c, uint8_t out[32])
{
    uint64_t bits = c->n * 8;
    uint8_t pad = 0x80, z = 0, lb[8];
    sha_update(c, &pad, 1);
    while (c->used != 56) sha_update(c, &z, 1);
    for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_update(c, lb, 8);
    for (int i = 0; i < 8; i++) { out[4 * i] = (uint8_t)(c->h[i] >> 24); out[4 * i + 1] = (uint8_t)(c->h[i] >> 16); out[4 * i + 2] = (uint8_t)(c->h[i] >> 8); out[4 * i + 3] = (uint8_t)c->h[i]; }
}

static void hex32(const uint8_t d[32], char out[65])
{
    for (int i = 0; i < 32; i++) sprintf(out + 2 * i, "%02x", d[i]);
    out[64] = 0;
}

/* ------------------------------------------------------------------ settings and log */

static struct {
    unsigned unit, tx_id, rx_id;
    unsigned bs, stmin_ms;          /* what we ask a sender for in our flow control */
    unsigned n_ms, p2_ms, p2x_ms;   /* N_Bs/N_Cr, P2 (response), P2* (after 0x78) */
    unsigned retries;               /* tester: resend a failed TransferData block up to this many times */
    unsigned max_block;             /* ECU: maxNumberOfBlockLength it offers (SID + counter + data) */
    unsigned idle_s;                /* ECU: give up after this long with no request */
    unsigned verbose;
    uint32_t address;
} O = { .unit = 0, .bs = 16, .stmin_ms = 1, .n_ms = 2000, .p2_ms = 3000, .p2x_ms = 10000,
        .max_block = 4095, .idle_s = 300, .address = 0x00080000u };

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static uint64_t T0;
static void logf_(const char *fmt, ...)
{
    va_list ap;
    printf("[%9.3f] ", (double)(now_ns() - T0) / 1e9);
    va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
    printf("\n"); fflush(stdout);
}
#define LOG(...) logf_(__VA_ARGS__)

static void sleep_until(uint64_t t)
{
    struct timespec ts = { (time_t)(t / 1000000000ull), (long)(t % 1000000000ull) };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

/* ------------------------------------------------------------------ CAN device: /dev/canN/{rx0,tx0} */

struct frame { uint32_t id; uint8_t len; uint8_t d[64]; };

static struct { int rx, tx; char rxp[64], txp[64]; unsigned errors, reopens, eagain; } D = { .rx = -1, .tx = -1 };

/* Open one path, retrying until the deadline: a restarted driver takes a few ms to come back. */
static int open_until(const char *p, uint64_t deadline)
{
    for (;;) {
        int fd = open(p, O_RDWR);
        if (fd != -1) return fd;
        if (now_ns() > deadline) return -1;
        usleep(500);
    }
}

static int dev_open(uint64_t deadline)
{
    if (D.rx != -1) close(D.rx);
    if (D.tx != -1) close(D.tx);
    D.rx = open_until(D.rxp, deadline);
    D.tx = D.rx == -1 ? -1 : open_until(D.txp, deadline);
    return D.rx != -1 && D.tx != -1 ? 0 : -1;
}

/* Our frame lengths are always valid CAN FD lengths (padding below). */
static unsigned fd_len(unsigned n)
{
    static const uint8_t ok[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64 };
    for (unsigned i = 0; i < sizeof(ok); i++) if (ok[i] >= n) return ok[i];
    return 64;
}

#ifdef __QNXNTO__
/* Send one frame. EAGAIN (TX queue full) waits and retries; any other error means the driver went
 * away: reopen and resend the same frame. 0 = sent, -1 = gave up (deadline). */
static int can_send(const struct frame *f, uint64_t deadline)
{
    CAN_MSG m;
    memset(&m, 0, sizeof(m));
    m.mid = f->id; m.len = f->len;
    memcpy(m.dat, f->d, f->len);
    for (;;) {
        int r = D.tx == -1 ? EBADF : devctl(D.tx, CAN_DEVCTL_WRITE_CANMSG_EXT, &m, sizeof(m), NULL);
        if (r == EOK) return 0;
        if (now_ns() > deadline) return -1;
        if (r == EAGAIN) { D.eagain++; usleep(200); continue; }
        D.errors++; D.reopens++;
        if (O.verbose) LOG("tx devctl failed (%s): reopening /dev/can%u", strerror(r), O.unit);
        if (dev_open(deadline) != 0) return -1;
    }
}

/* Receive one frame with our rx_id before the deadline. 1 = got one, 0 = timeout, -1 = device lost
 * for good. The wait is a kernel timeout on the devctl's message pass: if it expires while the
 * driver holds the request, the driver gets an unblock pulse and fails it (EINTR) or the kernel
 * does (ETIMEDOUT). Frames with other IDs are skipped. */
static int can_recv(struct frame *f, uint64_t deadline)
{
    for (;;) {
        uint64_t t = now_ns();
        if (t >= deadline) return 0;
        uint64_t to = deadline - t;
        CAN_MSG m;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &to, NULL);
        int r = D.rx == -1 ? EBADF : devctl(D.rx, CAN_DEVCTL_READ_CANMSG_EXT, &m, sizeof(m), NULL);
        if (r == ETIMEDOUT || r == EINTR) continue;           /* loop re-checks the deadline */
        if (r != EOK) {
            D.errors++; D.reopens++;
            if (O.verbose) LOG("rx devctl failed (%s): reopening /dev/can%u", strerror(r), O.unit);
            if (dev_open(deadline) != 0) return now_ns() >= deadline ? 0 : -1;
            continue;
        }
        if ((m.mid & 0x7FF) != O.rx_id || m.ext.is_extended_mid) continue;
        f->id = m.mid & 0x7FF;
        f->len = m.len > 64 ? 64 : m.len;
        memcpy(f->d, m.dat, f->len);
        return 1;
    }
}

/* Throw away what is already queued for us (frames from an earlier run). */
static unsigned can_drain(void)
{
    struct frame f; unsigned n = 0;
    while (can_recv(&f, now_ns() + 50000000ull) == 1) n++;
    return n;
}
#else
static int can_send(const struct frame *f, uint64_t d) { (void)f; (void)d; return -1; }
static int can_recv(struct frame *f, uint64_t d) { (void)f; (void)d; return -1; }
static unsigned can_drain(void) { return 0; }
#endif

/* ------------------------------------------------------------------ ISO-TP */

enum { TP_OK = 0, TP_TIMEOUT_FC, TP_TIMEOUT_CF, TP_WRONG_SN, TP_OVERFLOW, TP_SEND_FAIL, TP_BAD_FRAME, TP_NO_FRAME, TP_DEV };
static const char *tp_err(int e)
{
    switch (e) {
    case TP_TIMEOUT_FC: return "ISO-TP timeout waiting for flow control (N_Bs)";
    case TP_TIMEOUT_CF: return "ISO-TP timeout waiting for the next consecutive frame (N_Cr)";
    case TP_WRONG_SN:   return "ISO-TP sequence error (wrong consecutive-frame number)";
    case TP_OVERFLOW:   return "ISO-TP receiver reported overflow";
    case TP_SEND_FAIL:  return "CAN write failed until the deadline";
    case TP_BAD_FRAME:  return "ISO-TP malformed frame";
    case TP_NO_FRAME:   return "no response before the deadline";
    case TP_DEV:        return "CAN device lost";
    default:            return "ok";
    }
}
static struct { unsigned sent_msgs, rcvd_msgs, frames_tx, frames_rx, wrong_sn, timeouts, interrupted, ignored, fc_wait; } TS;

static uint8_t stmin_byte(unsigned ms) { return (uint8_t)(ms > 127 ? 127 : ms); }
static uint64_t stmin_ns(uint8_t b)
{
    if (b <= 0x7F) return (uint64_t)b * 1000000ull;
    if (b >= 0xF1 && b <= 0xF9) return (uint64_t)(b - 0xF0) * 100000ull;
    return 127000000ull;                       /* reserved values: use the longest (ISO-TP says so) */
}

static int send_frame(const uint8_t *d, unsigned n)
{
    struct frame f;
    f.id = O.tx_id;
    f.len = (uint8_t)fd_len(n);
    memcpy(f.d, d, n);
    memset(f.d + n, 0xCC, f.len - n);         /* padding up to a valid CAN FD length */
    if (can_send(&f, now_ns() + (uint64_t)O.n_ms * 1000000ull) != 0) return TP_SEND_FAIL;
    TS.frames_tx++;
    return TP_OK;
}

static int send_fc(uint8_t fs)
{
    uint8_t d[3] = { (uint8_t)(0x30 | fs), (uint8_t)O.bs, stmin_byte(O.stmin_ms) };
    return send_frame(d, 3);
}

/* Send one message (up to 2^32-1 bytes). */
static int tp_send(const uint8_t *p, uint32_t len)
{
    uint8_t d[64];
    if (len <= 7) {
        d[0] = (uint8_t)len; memcpy(d + 1, p, len);
        int r = send_frame(d, 1 + len); if (!r) TS.sent_msgs++; return r;
    }
    if (len <= 62) {
        d[0] = 0x00; d[1] = (uint8_t)len; memcpy(d + 2, p, len);
        int r = send_frame(d, 2 + len); if (!r) TS.sent_msgs++; return r;
    }
    uint32_t off;
    if (len <= 4095) { d[0] = (uint8_t)(0x10 | (len >> 8)); d[1] = (uint8_t)len; memcpy(d + 2, p, 62); off = 62; }
    else { d[0] = 0x10; d[1] = 0; d[2] = (uint8_t)(len >> 24); d[3] = (uint8_t)(len >> 16); d[4] = (uint8_t)(len >> 8); d[5] = (uint8_t)len; memcpy(d + 6, p, 58); off = 58; }
    int r = send_frame(d, 64);
    if (r) return r;
    uint8_t sn = 1;
    while (off < len) {
        /* wait for flow control */
        unsigned bs = 0; uint64_t gap = 0; unsigned waits = 0;
        for (;;) {
            struct frame f;
            int g = can_recv(&f, now_ns() + (uint64_t)O.n_ms * 1000000ull);
            if (g < 0) return TP_DEV;
            if (g == 0) { TS.timeouts++; return TP_TIMEOUT_FC; }
            TS.frames_rx++;
            if (f.len < 3 || (f.d[0] & 0xF0) != 0x30) { TS.ignored++; continue; }   /* not a flow control */
            uint8_t fs = f.d[0] & 0x0F;
            if (fs == 0) { bs = f.d[1]; gap = stmin_ns(f.d[2]); break; }
            if (fs == 1) { TS.fc_wait++; if (++waits > 10) return TP_TIMEOUT_FC; continue; }   /* WAIT: N_WFTmax 10 */
            return TP_OVERFLOW;
        }
        uint64_t next = now_ns();
        for (unsigned k = 0; off < len && (bs == 0 || k < bs); k++) {
            sleep_until(next);
            uint32_t n = len - off > 63 ? 63 : len - off;
            d[0] = (uint8_t)(0x20 | (sn & 0x0F)); memcpy(d + 1, p + off, n);
            if ((r = send_frame(d, 1 + n))) return r;
            off += n; sn++;
            next = now_ns() + gap;
        }
    }
    TS.sent_msgs++;
    return TP_OK;
}

/* Receive one message into buf (max bytes). Waits until first_deadline for its first frame. A new
 * SF or FF in the middle of a reception ends that reception and starts the new one, as ISO-TP
 * says; a CF with the wrong number aborts it (the sender then times out at its own layer). */
static int tp_recv(uint8_t *buf, uint32_t max, uint32_t *out_len, uint64_t first_deadline)
{
    struct frame f;
    int g = can_recv(&f, first_deadline);
    for (;;) {
        if (g < 0) return TP_DEV;
        if (g == 0) return TP_NO_FRAME;
        TS.frames_rx++;
        uint8_t t = f.d[0] >> 4;
        if (f.len == 0) { TS.ignored++; g = can_recv(&f, first_deadline); continue; }
        if (t == 0) {                                          /* single frame */
            uint32_t n = f.d[0] & 0x0F, at = 1;
            if (n == 0) { if (f.len <= 8) { TS.ignored++; g = can_recv(&f, first_deadline); continue; } n = f.d[1]; at = 2; }
            if (n == 0 || at + n > f.len || n > max) { TS.ignored++; g = can_recv(&f, first_deadline); continue; }
            memcpy(buf, f.d + at, n); *out_len = n; TS.rcvd_msgs++;
            return TP_OK;
        }
        if (t != 1) { TS.ignored++; g = can_recv(&f, first_deadline); continue; }   /* stray CF or FC */
        /* first frame */
        uint32_t len = (uint32_t)(f.d[0] & 0x0F) << 8 | f.d[1], at = 2;
        if (len == 0) { if (f.len < 64) { TS.ignored++; g = can_recv(&f, first_deadline); continue; } len = (uint32_t)f.d[2] << 24 | (uint32_t)f.d[3] << 16 | (uint32_t)f.d[4] << 8 | f.d[5]; at = 6; }
        if (f.len < 8 || len < f.len - at) { TS.ignored++; g = can_recv(&f, first_deadline); continue; }
        if (len > max) { send_fc(2); return TP_OVERFLOW; }
        unsigned rx_dl = f.len;                                /* every CF but the last has this length */
        uint32_t got = f.len - at;
        memcpy(buf, f.d + at, got);
        uint8_t sn = 1; unsigned inblock = 0; int restart = 0;
        if (send_fc(0)) return TP_SEND_FAIL;
        while (got < len) {
            g = can_recv(&f, now_ns() + (uint64_t)O.n_ms * 1000000ull);
            if (g < 0) return TP_DEV;
            if (g == 0) { TS.timeouts++; return TP_TIMEOUT_CF; }
            TS.frames_rx++;
            uint8_t tt = f.len ? f.d[0] >> 4 : 0xF;
            if (tt == 0 || tt == 1) { TS.interrupted++; restart = 1; break; }   /* new message: start over */
            if (tt != 2) { TS.ignored++; continue; }
            if ((f.d[0] & 0x0F) != (sn & 0x0F)) {
                TS.wrong_sn++;
                LOG("ISO-TP: wrong consecutive frame number: expected %u, got %u, at byte %u of %u: reception aborted",
                                        sn & 0x0F, f.d[0] & 0x0F, got, len);
                return TP_WRONG_SN;
            }
            uint32_t n = len - got > (uint32_t)(f.len - 1) ? (uint32_t)(f.len - 1) : len - got;
            if (len - got > (uint32_t)(f.len - 1) && f.len != rx_dl) { TS.ignored++; return TP_BAD_FRAME; }
            memcpy(buf + got, f.d + 1, n); got += n; sn++;
            if (O.bs && ++inblock == O.bs && got < len) { inblock = 0; if (send_fc(0)) return TP_SEND_FAIL; }
        }
        if (restart) continue;                                 /* f holds the new SF/FF */
        *out_len = len; TS.rcvd_msgs++;
        return TP_OK;
    }
}

/* ------------------------------------------------------------------ UDS tester */

static const char *nrc_name(uint8_t n)
{
    switch (n) {
    case 0x11: return "serviceNotSupported";
    case 0x12: return "subFunctionNotSupported";
    case 0x13: return "incorrectMessageLengthOrInvalidFormat";
    case 0x22: return "conditionsNotCorrect";
    case 0x24: return "requestSequenceError";
    case 0x31: return "requestOutOfRange";
    case 0x70: return "uploadDownloadNotAccepted";
    case 0x71: return "transferDataSuspended";
    case 0x72: return "generalProgrammingFailure";
    case 0x73: return "wrongBlockSequenceCounter";
    case 0x78: return "requestCorrectlyReceived-ResponsePending";
    default:   return "?";
    }
}

static char why[256];

/* One request/response exchange. 0 = positive response in rsp, -1 = failure (reason in why). */
static int uds(const uint8_t *req, uint32_t rlen, uint8_t *rsp, uint32_t *rsp_len)
{
    int r = tp_send(req, rlen);
    if (r) { snprintf(why, sizeof(why), "sending 0x%02X: %s", req[0], tp_err(r)); return -1; }
    uint64_t deadline = now_ns() + (uint64_t)O.p2_ms * 1000000ull;
    for (;;) {
        r = tp_recv(rsp, 4096, rsp_len, deadline);
        if (r == TP_NO_FRAME) { TS.timeouts++; snprintf(why, sizeof(why), "no response to 0x%02X within P2 %u ms", req[0], O.p2_ms); return -1; }
        if (r) { snprintf(why, sizeof(why), "receiving the response to 0x%02X: %s", req[0], tp_err(r)); return -1; }
        if (*rsp_len >= 3 && rsp[0] == 0x7F && rsp[1] == req[0]) {
            if (rsp[2] == 0x78) { deadline = now_ns() + (uint64_t)O.p2x_ms * 1000000ull; continue; }
            snprintf(why, sizeof(why), "negative response to 0x%02X: NRC 0x%02X %s", req[0], rsp[2], nrc_name(rsp[2]));
            return -1;
        }
        if (*rsp_len >= 1 && rsp[0] == (uint8_t)(req[0] + 0x40)) return 0;
        TS.ignored++;                                           /* a response to something else: keep waiting */
    }
}

static int tester(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd == -1) { perror(path); return 2; }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 0x7FFFFFFF) { fprintf(stderr, "bad image %s\n", path); return 2; }
    uint32_t size = (uint32_t)st.st_size;
    uint8_t *img = malloc(size);
    if (!img) return 2;
    for (uint32_t o = 0; o < size; ) { ssize_t k = read(fd, img + o, size - o); if (k <= 0) { perror("read"); return 2; } o += (uint32_t)k; }
    close(fd);
    uint8_t dig[32]; char hex[65];
    struct sha256 c; sha_init(&c); sha_update(&c, img, size); sha_final(&c, dig); hex32(dig, hex);
    LOG("tester: image %s, %u bytes, sha256 %s", path, size, hex);
    LOG("tester: /dev/can%u, tx 0x%03X rx 0x%03X, CAN FD 64, BS %u, STmin %u ms, N_Bs/N_Cr %u ms, P2 %u ms, block retries %u",
        O.unit, O.tx_id, O.rx_id, O.bs, O.stmin_ms, O.n_ms, O.p2_ms, O.retries);
    if (dev_open(now_ns() + 5000000000ull) != 0) { printf("RESULT flash: FAIL cannot open /dev/can%u\n", O.unit); return 1; }
    unsigned stale = can_drain();
    if (stale) LOG("tester: dropped %u stale frame(s) queued from before", stale);

    uint8_t req[4096 + 8], rsp[4096 + 8]; uint32_t rl;
    uint64_t t_start = now_ns();
    unsigned blocks = 0, retried = 0, nblocks = 0; uint32_t sent = 0;

    req[0] = 0x10; req[1] = 0x02;                               /* programming session */
    if (uds(req, 2, rsp, &rl)) goto fail;
    LOG("tester: 0x10 programming session: ok");

    req[0] = 0x34; req[1] = 0x00; req[2] = 0x44;                /* no compression/encryption; 4-byte address, 4-byte size */
    req[3] = (uint8_t)(O.address >> 24); req[4] = (uint8_t)(O.address >> 16); req[5] = (uint8_t)(O.address >> 8); req[6] = (uint8_t)O.address;
    req[7] = (uint8_t)(size >> 24); req[8] = (uint8_t)(size >> 16); req[9] = (uint8_t)(size >> 8); req[10] = (uint8_t)size;
    if (uds(req, 11, rsp, &rl)) goto fail;
    unsigned nl = rl >= 2 ? rsp[1] >> 4 : 0;
    if (nl < 1 || nl > 4 || rl < 2 + nl) { snprintf(why, sizeof(why), "0x74 response malformed"); goto fail; }
    uint32_t mnbl = 0;
    for (unsigned i = 0; i < nl; i++) mnbl = mnbl << 8 | rsp[2 + i];
    if (mnbl < 3) { snprintf(why, sizeof(why), "maxNumberOfBlockLength %u too small", mnbl); goto fail; }
    if (mnbl > 4095) mnbl = 4095;                               /* our buffers; also keeps every block in a 12-bit FF */
    uint32_t chunk = mnbl - 2;
    nblocks = (size + chunk - 1) / chunk;
    LOG("tester: 0x34 request download: ok, maxNumberOfBlockLength %u -> %u blocks of up to %u bytes", mnbl, nblocks, chunk);

    uint8_t bsc = 1;
    uint64_t last_progress = now_ns();
    while (sent < size) {
        uint32_t n = size - sent > chunk ? chunk : size - sent;
        req[0] = 0x36; req[1] = bsc; memcpy(req + 2, img + sent, n);
        unsigned tries = 0;
        for (;;) {
            rl = 0;
            if (uds(req, 2 + n, rsp, &rl) == 0 && rl >= 2 && rsp[1] == bsc) break;
            if (rl >= 2 && rsp[0] == 0x76 && rsp[1] != bsc) snprintf(why, sizeof(why), "0x76 echoed counter 0x%02X, expected 0x%02X", rsp[1], bsc);
            if (tries++ >= O.retries) goto fail;
            retried++;
            LOG("tester: block %u (counter 0x%02X) failed: %s; resending (retry %u of %u)", blocks + 1, bsc, why, tries, O.retries);
        }
        sent += n; blocks++; bsc++;
        if (now_ns() - last_progress > 2000000000ull || sent == size) {
            last_progress = now_ns();
            double s = (double)(now_ns() - t_start) / 1e9;
            LOG("tester: progress %u/%u blocks, %u/%u bytes, %.1f s, %.1f KiB/s", blocks, nblocks, sent, size, s, sent / 1024.0 / s);
        }
    }

    req[0] = 0x37;
    if (uds(req, 1, rsp, &rl)) goto fail;
    double secs = (double)(now_ns() - t_start) / 1e9;
    char ehex[65] = "none";
    if (rl >= 33) hex32(rsp + 1, ehex);
    int match = rl >= 33 && memcmp(rsp + 1, dig, 32) == 0;
    LOG("tester: 0x37 transfer exit: ok, ECU reports sha256 %s", ehex);
    printf("RESULT flash: %s bytes=%u blocks=%u time_s=%.2f kib_s=%.1f block_retries=%u sha256=%s ecu_sha256=%s match=%d "
           "frames_tx=%u frames_rx=%u client_reopens=%u wrong_sn=%u timeouts=%u\n",
           match ? "PASS" : "FAIL", size, blocks, secs, size / 1024.0 / secs, retried, hex, ehex, match,
           TS.frames_tx, TS.frames_rx, D.reopens, TS.wrong_sn, TS.timeouts);
    return match ? 0 : 1;
fail:
    secs = (double)(now_ns() - t_start) / 1e9;
    printf("RESULT flash: FAIL at block %u of %u (byte %u of %u) after %.2f s: %s. block_retries=%u frames_tx=%u frames_rx=%u client_reopens=%u wrong_sn=%u timeouts=%u\n",
           blocks + 1, nblocks, sent, size, secs, why, retried, TS.frames_tx, TS.frames_rx, D.reopens, TS.wrong_sn, TS.timeouts);
    return 1;
}

/* ------------------------------------------------------------------ UDS ECU simulator */

static void nrc(uint8_t sid, uint8_t code)
{
    uint8_t r[3] = { 0x7F, sid, code };
    tp_send(r, 3);
}

static int ecu(unsigned sessions)
{
    LOG("ecu: /dev/can%u, rx 0x%03X tx 0x%03X, offers block length %u, BS %u, STmin %u ms, N_Cr %u ms",
        O.unit, O.rx_id, O.tx_id, O.max_block, O.bs, O.stmin_ms, O.n_ms);
    if (dev_open(now_ns() + 5000000000ull) != 0) { printf("ECU RESULT: FAIL cannot open /dev/can%u\n", O.unit); return 1; }
    unsigned stale = can_drain();
    if (stale) LOG("ecu: dropped %u stale frame(s) queued from before", stale);
    static uint8_t req[1u << 16];
    uint8_t rsp[64];
    uint8_t session = 1, expect = 0, last_ok = 0; int active = 0, any = 0;
    uint8_t *mem = NULL; uint32_t size = 0, got = 0, addr = 0; unsigned blocks = 0, repeats = 0, aborted = 0, done = 0;
    struct sha256 c;
    uint64_t t_dl = 0;
    for (;;) {
        uint32_t len = 0;
        int r = tp_recv(req, sizeof(req), &len, now_ns() + (uint64_t)O.idle_s * 1000000000ull);
        if (r == TP_NO_FRAME) { LOG("ecu: idle for %u s, stopping", O.idle_s); break; }
        if (r == TP_DEV) { LOG("ecu: CAN device lost"); break; }
        if (r) { aborted++; LOG("ecu: reception aborted: %s (aborts so far %u)", tp_err(r), aborted); continue; }
        if (len == 0) continue;
        uint8_t sid = req[0];
        if (sid == 0x10) {
            if (len != 2) { nrc(sid, 0x13); continue; }
            uint8_t sub = req[1] & 0x7F;
            if (sub < 1 || sub > 3) { nrc(sid, 0x12); continue; }
            session = sub;
            uint8_t p[6] = { 0x50, sub, 0x00, 0x32, 0x01, 0xF4 };   /* P2 50 ms, P2* 5000 ms (10 ms units) */
            tp_send(p, 6);
            LOG("ecu: 0x10 session 0x%02X", sub);
        } else if (sid == 0x3E) {
            if (!(req[1] & 0x80)) { rsp[0] = 0x7E; rsp[1] = 0x00; tp_send(rsp, 2); }
        } else if (sid == 0x34) {
            if (session != 2) { nrc(sid, 0x22); continue; }
            if (len < 3) { nrc(sid, 0x13); continue; }
            unsigned al = req[2] & 0x0F, sl = req[2] >> 4;
            if (req[1] != 0 || al < 1 || al > 4 || sl < 1 || sl > 4 || len != 3 + al + sl) { nrc(sid, 0x31); continue; }
            addr = 0; size = 0;
            for (unsigned i = 0; i < al; i++) addr = addr << 8 | req[3 + i];
            for (unsigned i = 0; i < sl; i++) size = size << 8 | req[3 + al + i];
            if (size == 0 || size > (64u << 20)) { nrc(sid, 0x70); continue; }
            free(mem); mem = malloc(size);
            if (!mem) { nrc(sid, 0x70); continue; }
            got = 0; blocks = 0; repeats = 0; expect = 1; last_ok = 0; active = 1; any = 0;
            sha_init(&c); t_dl = now_ns();
            rsp[0] = 0x74; rsp[1] = 0x20; rsp[2] = (uint8_t)(O.max_block >> 8); rsp[3] = (uint8_t)O.max_block;
            tp_send(rsp, 4);
            LOG("ecu: 0x34 download to 0x%08X, %u bytes: accepted, block length %u", addr, size, O.max_block);
        } else if (sid == 0x36) {
            if (!active) { nrc(sid, 0x24); continue; }
            if (len < 2 || len > O.max_block) { nrc(sid, 0x13); continue; }
            uint8_t bsc = req[1]; uint32_t n = len - 2;
            if (bsc == expect) {
                if (got + n > size) { nrc(sid, 0x71); continue; }
                memcpy(mem + got, req + 2, n); sha_update(&c, req + 2, n);
                got += n; blocks++; last_ok = bsc; any = 1; expect++;
            } else if (any && bsc == last_ok) {
                repeats++;                                  /* a repeat of the block we already took: answer, don't write twice */
                LOG("ecu: 0x36 counter 0x%02X repeated: acknowledged, not written again", bsc);
            } else {
                LOG("ecu: 0x36 counter 0x%02X, expected 0x%02X: wrongBlockSequenceCounter", bsc, expect);
                nrc(sid, 0x73); continue;
            }
            rsp[0] = 0x76; rsp[1] = bsc; tp_send(rsp, 2);
        } else if (sid == 0x37) {
            if (!active || got != size) { LOG("ecu: 0x37 with %u of %u bytes: requestSequenceError", got, size); nrc(sid, 0x24); continue; }
            uint8_t dig[32]; char hex[65];
            sha_final(&c, dig); hex32(dig, hex);
            uint8_t p[33]; p[0] = 0x77; memcpy(p + 1, dig, 32);
            tp_send(p, 33);
            active = 0; done++;
            double s = (double)(now_ns() - t_dl) / 1e9;
            LOG("ecu: 0x37 transfer exit: %u bytes in %u blocks, %.2f s", got, blocks, s);
            printf("ECU RESULT: complete bytes=%u blocks=%u repeats=%u tp_aborts=%u wrong_sn=%u sha256=%s\n",
                   got, blocks, repeats, aborted, TS.wrong_sn, hex);
            fflush(stdout);
            if (sessions && done >= sessions) break;
        } else {
            nrc(sid, 0x11);
        }
    }
    if (active) printf("ECU RESULT: incomplete bytes=%u of %u blocks=%u repeats=%u tp_aborts=%u wrong_sn=%u\n",
                       got, size, blocks, repeats, aborted, TS.wrong_sn);
    else if (!done) printf("ECU RESULT: no download tp_aborts=%u wrong_sn=%u\n", aborted, TS.wrong_sn);
    fflush(stdout);
    return done ? 0 : 1;
}

/* ------------------------------------------------------------------ main */

#ifdef SHA_SELFTEST
int main(int argc, char **argv)
{   /* host check: phx-isotp-sha <file> prints the same line as sha256sum */
    FILE *f = fopen(argv[1], "rb"); if (!f || argc < 2) return 2;
    struct sha256 c; sha_init(&c); uint8_t b[4096]; size_t k;
    while ((k = fread(b, 1, sizeof(b), f)) > 0) sha_update(&c, b, k);
    uint8_t d[32]; char h[65]; sha_final(&c, d); hex32(d, h); printf("%s  %s\n", h, argv[1]); return 0;
}
#else
static void usage(const char *p)
{
    fprintf(stderr,
        "usage: %s tester -f image [-u unit] [common]  |  %s ecu [-u unit] [-n sessions] [-L block_len] [-I idle_s] [common]\n"
        "  common: [-t tx_id] [-r rx_id] [-B bs] [-S stmin_ms] [-N n_timeout_ms] [-P p2_ms] [-R block_retries] [-a address] [-v]\n"
        "  defaults: tester tx 0x7E0 rx 0x7E8 (ECU the other way), BS 16, STmin 1 ms, N_Bs/N_Cr 2000 ms, P2 3000 ms,\n"
        "            block length 4095, 0 block retries (a failed block ends the session, as most flash tools do)\n", p, p);
}

int main(int argc, char **argv)
{
    T0 = now_ns();
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) { usage(argv[0]); return 2; }
    int is_ecu = strcmp(argv[1], "ecu") == 0;
    if (!is_ecu && strcmp(argv[1], "tester") != 0) { usage(argv[0]); return 2; }
    O.tx_id = is_ecu ? 0x7E8 : 0x7E0; O.rx_id = is_ecu ? 0x7E0 : 0x7E8;
    const char *img = NULL; unsigned sessions = 1; int opt;
    optind = 2;
    while ((opt = getopt(argc, argv, "u:f:t:r:B:S:N:P:R:L:I:n:a:v")) != -1) {
        unsigned long v = optarg ? strtoul(optarg, NULL, 0) : 0;
        switch (opt) {
        case 'u': O.unit = (unsigned)v; break;
        case 'f': img = optarg; break;
        case 't': O.tx_id = (unsigned)v & 0x7FF; break;
        case 'r': O.rx_id = (unsigned)v & 0x7FF; break;
        case 'B': O.bs = (unsigned)v > 255 ? 255 : (unsigned)v; break;
        case 'S': O.stmin_ms = (unsigned)v; break;
        case 'N': O.n_ms = (unsigned)v; break;
        case 'P': O.p2_ms = (unsigned)v; break;
        case 'R': O.retries = (unsigned)v; break;
        case 'L': O.max_block = v < 3 ? 3 : v > 4095 ? 4095 : (unsigned)v; break;
        case 'I': O.idle_s = (unsigned)v; break;
        case 'n': sessions = (unsigned)v; break;
        case 'a': O.address = (uint32_t)v; break;
        case 'v': O.verbose = 1; break;
        default: usage(argv[0]); return 2;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    snprintf(D.rxp, sizeof(D.rxp), "/dev/can%u/rx0", O.unit);
    snprintf(D.txp, sizeof(D.txp), "/dev/can%u/tx0", O.unit);
    if (is_ecu) return ecu(sessions);
    if (!img) { usage(argv[0]); return 2; }
    return tester(img);
}
#endif
