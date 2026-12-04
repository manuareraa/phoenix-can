/*
 * Phoenix CAN: create/open the shared-memory object.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "phoenix_shm.h"

static void name_of(unsigned unit, char *buf, size_t n) { snprintf(buf, n, "/phoenix-can%u", unit); }

struct ph_shm *ph_shm_create(unsigned unit)
{
    char name[32];
    name_of(unit, name, sizeof(name));
    shm_unlink(name);                         /* a front-end start is a clean start */
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd == -1) { perror("phoenix: shm_open(create)"); return NULL; }
    if (ftruncate(fd, sizeof(struct ph_shm)) == -1) { perror("phoenix: ftruncate"); close(fd); return NULL; }
    struct ph_shm *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) { perror("phoenix: mmap"); return NULL; }
    ph_shm_init(s);
    return s;
}

struct ph_shm *ph_shm_open(unsigned unit)
{
    char name[32];
    name_of(unit, name, sizeof(name));
    int fd = shm_open(name, O_RDWR, 0);
    if (fd == -1) { perror("phoenix: shm_open"); return NULL; }
    struct ph_shm *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) { perror("phoenix: mmap"); return NULL; }
    if (s->magic != PH_MAGIC || s->version != PH_VERSION) {
        fprintf(stderr, "phoenix: %s has wrong magic/version\n", name);
        munmap(s, sizeof(*s));
        return NULL;
    }
    return s;
}

struct ph_shm *ph_shm_attach(unsigned unit, int *reused)
{
    char name[32];
    name_of(unit, name, sizeof(name));
    *reused = 0;
    int fd = shm_open(name, O_RDWR, 0);
    if (fd != -1) {
        struct stat st;
        int ok = fstat(fd, &st) == 0 && st.st_size == (off_t)sizeof(struct ph_shm);
        struct ph_shm *s = ok ? mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
        close(fd);
        if (s != MAP_FAILED && s->magic == PH_MAGIC && s->version == PH_VERSION) { *reused = 1; return s; }
        if (s != MAP_FAILED) munmap(s, sizeof(*s));
        fprintf(stderr, "phoenix: %s exists but does not match this build; starting clean\n", name);
    }
    return ph_shm_create(unit);
}
