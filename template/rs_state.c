/*
 * Restartable-driver template: create / open the state object. Phoenix's version: src/phoenix_shm.c.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "rs_state.h"

struct rs_state *rs_state_create(void)
{
    shm_unlink(RS_STATE_NAME);
    int fd = shm_open(RS_STATE_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd == -1) { perror("rs: shm_open(create)"); return NULL; }
    if (ftruncate(fd, sizeof(struct rs_state)) == -1) { perror("rs: ftruncate"); close(fd); return NULL; }
    struct rs_state *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) { perror("rs: mmap"); return NULL; }
    memset(s, 0, sizeof(*s));
    sem_init(&s->work, 1, 0);        /* pshared = 1: used across processes */
    s->version = RS_VERSION;
    s->layout_size = (uint32_t)sizeof(*s);
    atomic_thread_fence(memory_order_release);
    s->magic = RS_MAGIC;             /* last: a half-made object never looks valid */
    return s;
}

struct rs_state *rs_state_open(void)
{
    int fd = shm_open(RS_STATE_NAME, O_RDWR, 0);
    if (fd == -1) {                  /* ENOENT: not made yet, the caller may wait; say nothing */
        if (errno != ENOENT) perror("rs: shm_open " RS_STATE_NAME);
        return NULL;
    }
    struct stat st; uint32_t h[4] = { 0 };
    int ok = fstat(fd, &st) == 0 && pread(fd, h, sizeof(h), 0) == (ssize_t)sizeof(h);
    if (ok && h[0] == 0 && st.st_size == (off_t)sizeof(struct rs_state)) {
        close(fd);                   /* the creator has not written the magic yet: may wait; say nothing */
        errno = EAGAIN;
        return NULL;
    }
    if (!ok || h[0] != RS_MAGIC || h[1] != RS_VERSION || h[2] != sizeof(struct rs_state)
        || st.st_size != (off_t)sizeof(struct rs_state)) {
        fprintf(stderr, "rs: %s is missing a valid header or was made by an incompatible build "
                "(needs layout v%u, %zu bytes); refusing to use or wipe it\n",
                RS_STATE_NAME, RS_VERSION, sizeof(struct rs_state));
        close(fd);
        errno = EINVAL;
        return NULL;
    }
    struct rs_state *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) { perror("rs: mmap"); return NULL; }
    return s;
}
