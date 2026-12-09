// SPDX-License-Identifier: Apache-2.0
/*
 * phoenix-scribble: TEST ONLY. Plays a back end gone bad: writes impossible values into the
 * back-end part of the shared memory (/phoenix-canN.be) to check that the front end refuses them,
 * counts them (c_fe_ring_errors) and keeps running. Opens the back-end part by itself, read-write;
 * run it while no back end is running, or the back end overwrites the values at its next frame.
 *   sudo phoenix-scribble [-u unit] head|seq|len|fix
 *     head  rx_head = rx_tail + 2^40           (a front end that trusted it would loop for ever)
 *     seq   publish one RX slot whose seq is wrong
 *     len   publish one RX slot with len = 255  (the front end must clamp it to the 64-byte buffer)
 *     fix   rx_head = rx_tail                   (undo, so a new back end starts from a sane ring)
 * Prints: SCRIBBLE mode=.. rx_tail=.. rx_head_before=.. rx_head_after=..
 * Copyright 2026 Phoenix CAN authors. Apache-2.0.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include "phoenix_shm.h"

#define BE_LEN (sizeof(struct ph_shm) - PH_OFF_BE)
#define AT(base, field) ((void *)((uint8_t *)(base) + offsetof(struct ph_shm, field) - PH_OFF_BE))

int main(int argc, char **argv)
{
    unsigned unit = 0;
    int opt;
    while ((opt = getopt(argc, argv, "u:")) != -1) {
        if (opt == 'u') unit = (unsigned)strtoul(optarg, NULL, 0);
        else return 2;
    }
    const char *mode = optind < argc ? argv[optind] : "";
    if (strcmp(mode, "head") && strcmp(mode, "seq") && strcmp(mode, "len") && strcmp(mode, "fix")) {
        fprintf(stderr, "usage: %s [-u unit] head|seq|len|fix\n", argv[0]);
        return 2;
    }
    struct ph_shm *view = ph_shm_view(unit);          /* checks the layout; read-only */
    if (!view) return 1;
    char name[40];
    snprintf(name, sizeof(name), "/phoenix-can%u.be", unit);
    int fd = shm_open(name, O_RDWR, 0);
    if (fd == -1) { perror("phoenix-scribble: shm_open"); return 1; }
    uint8_t *be = mmap(NULL, BE_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (be == MAP_FAILED) { perror("phoenix-scribble: mmap"); return 1; }

    _Atomic uint64_t *head = AT(be, rx_head);
    struct ph_slot *rx = AT(be, rx);
    uint64_t tail = atomic_load(&view->rx_tail), before = atomic_load(head);
    if (!strcmp(mode, "head")) {
        atomic_store(head, tail + (1ull << 40));
    } else if (!strcmp(mode, "fix")) {
        atomic_store(head, tail);
    } else {
        struct ph_slot *r = &rx[tail % PH_RING];
        memset(&r->f, 0, sizeof(r->f));
        r->f.id = 0x5a5;
        r->f.len = !strcmp(mode, "len") ? 255 : 8;
        memset(r->f.data, 'Z', sizeof(r->f.data));
        r->seq = !strcmp(mode, "seq") ? tail + 12345 : tail;
        atomic_store(head, tail + 1);
    }
    printf("SCRIBBLE mode=%s rx_tail=%llu rx_head_before=%llu rx_head_after=%llu\n", mode,
           (unsigned long long)tail, (unsigned long long)before, (unsigned long long)atomic_load(head));
    return 0;
}
