/*
 * Restartable-driver template: a stand-in device, so the template runs and can be tested without
 * hardware. Replace it with your controller.
 *
 * What it models is the one property the pattern depends on: the DEVICE outlives the driver. It lives
 * in its own shared-memory object (/rs-dev0) that a crashed back end does not take with it, just as a
 * CAN controller keeps its FIFO and TX buffer state when phoenix-be dies.
 *  - rs_dev_issue: the side effect, NOT idempotent (doing it twice is a duplicate frame, a second
 *    actuator command). One atomic increment, so it either happened or did not, like a frame that
 *    either left the TX buffer or did not.
 *  - rs_dev_done: the device's own record of whether request seq took effect (Phoenix: the CTU's TX
 *    buffer status says whether the in-flight frame was sent). Recovery asks this; it never guesses.
 * exec[] doubles as the test oracle: after a run every request must show exactly 1.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef RS_FAKEDEV_H
#define RS_FAKEDEV_H

#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include "rs_state.h"

#define RS_DEV_NAME "/rs-dev0"
#define RS_DEV_MAX  (1u << 20)       /* requests the oracle can count */

struct rs_dev {
    uint32_t         magic, nmax;
    _Atomic uint64_t bad;            /* requests that arrived with a wrong checksum or an out-of-range seq */
    _Atomic uint8_t  exec[RS_DEV_MAX];   /* times each request took effect */
};

static inline struct rs_dev *rs_dev_map(int create)
{
    if (create) shm_unlink(RS_DEV_NAME);
    int fd = shm_open(RS_DEV_NAME, O_RDWR | (create ? O_CREAT | O_EXCL : 0), 0600);
    if (fd == -1) { perror("rs: shm_open " RS_DEV_NAME); return NULL; }
    if (create && ftruncate(fd, sizeof(struct rs_dev)) == -1) { perror("rs: ftruncate dev"); close(fd); return NULL; }
    struct rs_dev *d = mmap(NULL, sizeof(*d), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (d == MAP_FAILED) { perror("rs: mmap dev"); return NULL; }
    if (create) { d->nmax = RS_DEV_MAX; d->magic = RS_MAGIC; }   /* shm starts zeroed */
    else if (d->magic != RS_MAGIC) { fprintf(stderr, "rs: %s not initialised\n", RS_DEV_NAME); return NULL; }
    return d;
}

static inline void rs_dev_issue(struct rs_dev *d, const struct rs_req *r)
{
    if (r->seq >= RS_DEV_MAX || r->len > RS_DATA || rs_sum(r->data, r->len) != r->sum) {
        atomic_fetch_add(&d->bad, 1);
        return;
    }
    atomic_fetch_add(&d->exec[r->seq], 1);
}

static inline int rs_dev_done(struct rs_dev *d, uint64_t seq)
{
    return seq < RS_DEV_MAX && atomic_load(&d->exec[seq]) != 0;
}

#endif
