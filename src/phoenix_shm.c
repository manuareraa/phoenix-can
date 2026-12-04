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

/* The first 16 bytes (magic, version, layout_size, be_sw_version) are at the same place in every
 * layout version, so they can be read before trusting the rest. */
struct ph_hdr { uint32_t magic, version, layout_size, be_sw_version; };

static int check_fd(int fd, const char *name, int verbose)
{
    struct stat st; struct ph_hdr h;
    if (fstat(fd, &st) == -1 || pread(fd, &h, sizeof(h), 0) != (ssize_t)sizeof(h)) {
        fprintf(stderr, "phoenix: %s: too small or unreadable\n", name); return -2;
    }
    if (h.magic != PH_MAGIC || h.version != PH_VERSION || h.layout_size != sizeof(struct ph_shm)
        || st.st_size != (off_t)sizeof(struct ph_shm)) {
        char m[256];   /* one write, so it cannot interleave with stdout on a shared terminal */
        snprintf(m, sizeof(m), "phoenix: %s is incompatible: it has magic 0x%08x layout v%u size %u (file %lld bytes); "
                 "this build needs 0x%08x v%u size %zu\n", name, h.magic, h.version, h.layout_size,
                 (long long)st.st_size, PH_MAGIC, PH_VERSION, sizeof(struct ph_shm));
        fflush(stdout); fputs(m, stderr);
        return -2;
    }
    if (verbose) printf("phoenix: %s is compatible: layout v%u size %u; running back end is software v%u\n",
                        name, h.version, h.layout_size, h.be_sw_version);
    return 0;
}

int ph_shm_check(unsigned unit, int verbose)
{
    char name[32];
    name_of(unit, name, sizeof(name));
    int fd = shm_open(name, O_RDONLY, 0);
    if (fd == -1) { perror("phoenix: shm_open"); return -1; }
    int rc = check_fd(fd, name, verbose);
    close(fd);
    return rc;
}

struct ph_shm *ph_shm_open(unsigned unit)
{
    char name[32];
    name_of(unit, name, sizeof(name));
    int fd = shm_open(name, O_RDWR, 0);
    if (fd == -1) { perror("phoenix: shm_open"); return NULL; }
    if (check_fd(fd, name, 0) != 0) { close(fd); return NULL; }
    struct ph_shm *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) { perror("phoenix: mmap"); return NULL; }
    return s;
}

struct ph_shm *ph_shm_attach(unsigned unit, int *reused)
{
    char name[32];
    name_of(unit, name, sizeof(name));
    *reused = 0;
    int fd = shm_open(name, O_RDWR, 0);
    if (fd == -1) return ph_shm_create(unit);   /* nothing to reuse: first start */
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size == 0) { close(fd); return ph_shm_create(unit); }   /* a create that died before ftruncate */
    /* It exists. A restart must never silently wipe it: it holds the clients' queued frames and the
     * back end's state. If it was made by an incompatible build (other layout version or size),
     * refuse and say so; the operator decides (phoenix-fe -c starts clean on purpose). */
    if (check_fd(fd, name, 0) != 0) {
        close(fd);
        fprintf(stderr, "phoenix: refusing to reuse or wipe %s; run phoenix-fe -c for a deliberate clean start\n", name);
        return NULL;
    }
    struct ph_shm *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) { perror("phoenix: mmap"); return NULL; }
    *reused = 1;
    return s;
}
