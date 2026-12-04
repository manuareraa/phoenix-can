/*
 * Restartable-driver template: the state that must outlive the back end.
 * Copy this folder, rename rs_ to your prefix, and put every piece of state that a new back end needs
 * to carry on into struct rs_state. The walk-through is docs/CODELAB.md; Phoenix's real version is
 * include/phoenix_shm.h.
 *
 * Rules (each one cost Phoenix a bug or a test):
 *  1. Fixed 16-byte header first (magic, layout version, layout size). A new build reads it before it
 *     trusts the rest, and refuses an object made by an incompatible build instead of wiping it.
 *  2. Only plain data: no pointers (each process maps it at its own address), no process-local handles.
 *  3. Counters that cross processes are _Atomic. Ordering matters only where noted (journal, done).
 *  4. Bump RS_VERSION on any change to the struct.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef RS_STATE_H
#define RS_STATE_H

#include <stdint.h>
#include <stdatomic.h>
#include <semaphore.h>
#include <time.h>

#define RS_MAGIC    0x52535442u      /* "RSTB" */
#define RS_VERSION  1u               /* layout version: bump on any change to struct rs_state */
#define RS_RING     256u             /* requests in flight, power of two */
#define RS_DATA     56u              /* payload bytes per request */
#define RS_STATE_NAME "/rs-state0"

enum { RS_BE_NONE = 0, RS_BE_RECOVERING = 1, RS_BE_SERVING = 2 };

struct rs_req {
    uint64_t seq;                    /* request number, 0, 1, 2, ... */
    uint32_t len, sum;               /* payload length and checksum (rs_sum) */
    uint8_t  data[RS_DATA];
};

struct rs_state {
    /* 1. header: same place in every layout version */
    uint32_t magic, version, layout_size, reserved;

    /* 2. back-end identity: a new back end bumps generation, so everyone can tell a restart happened */
    _Atomic uint32_t generation;
    _Atomic int32_t  be_pid;
    _Atomic uint32_t be_state;

    /* 3. the work: producer (in Phoenix, the front end) appends at head; the back end completes in
     *    order and advances done. Every seq < done is finished and will never be handed to the device
     *    again. Process-shared semaphores live here too, so they survive a back-end restart. */
    sem_t            work;           /* producer -> back end: new requests */
    _Atomic uint64_t head, done;
    struct rs_req    ring[RS_RING];

    /* 4. the journal: seq + 1 of the request handed to the device and not yet counted in done;
     *    0 = none. Written BEFORE the side effect, cleared after done moves. A new back end that finds
     *    it set asks the device whether that request took effect (rs_be.c, recover). In Phoenix this is
     *    tx_journal, and the device's answer is the CTU's TX buffer status. */
    _Atomic uint64_t journal;

    /* 5. counters (telemetry: a test or an operator tool reads them) */
    _Atomic uint64_t c_ops, c_rec_done, c_rec_reissued, c_rec_stale;
};

static inline uint32_t rs_sum(const uint8_t *p, uint32_t n)      /* FNV-1a */
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static inline uint64_t rs_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* rs_state_create: a new, empty object (deliberate clean start; removes any old one).
 * rs_state_open: an existing, compatible object. NULL with errno ENOENT if it does not exist yet, or
 * EAGAIN if its creator has not finished it (magic still 0); no message for either, the caller may
 * wait. Otherwise NULL with a message (EINVAL: made by an incompatible build).
 * A restart must use rs_state_open: never silently re-create the state it is meant to recover. */
struct rs_state *rs_state_create(void);
struct rs_state *rs_state_open(void);

#endif
