/*
 * Phoenix CAN: create/open the shared-memory objects (see "The state is in three shared-memory
 * objects" in include/phoenix_shm.h).
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "phoenix_shm.h"

enum { P_FE, P_SYNC, P_BE, P_N };
static const char *const sfx[P_N] = { "", ".sync", ".be" };
static size_t part_off(int p) { return p == P_FE ? 0 : p == P_SYNC ? PH_OFF_SYNC : PH_OFF_BE; }
static size_t part_len(int p) { return p == P_FE ? PH_OFF_SYNC : p == P_SYNC ? PH_OFF_BE - PH_OFF_SYNC : sizeof(struct ph_shm) - PH_OFF_BE; }
static void name_of(unsigned unit, int p, char *buf, size_t n) { snprintf(buf, n, "/phoenix-can%u%s", unit, sfx[p]); }

static int page_ok(void)
{
    long pg = sysconf(_SC_PAGESIZE);
    if (pg > 0 && PH_PAGE % (unsigned long)pg == 0) return 1;
    fprintf(stderr, "phoenix: page size %ld does not divide PH_PAGE %u: the parts cannot be protected apart\n", pg, PH_PAGE);
    return 0;
}

/* Map the three parts next to each other: reserve the whole range, then map each object over its
 * slice with MAP_FIXED. fd[p] < 0 is not allowed; wr[p] picks PROT_WRITE. Closes nothing. */
static struct ph_shm *map_parts(const int fd[P_N], const int wr[P_N])
{
    if (!page_ok()) return NULL;
    uint8_t *base = mmap(NULL, sizeof(struct ph_shm), PROT_NONE, MAP_PRIVATE | MAP_ANON, NOFD, 0);
    if (base == MAP_FAILED) { perror("phoenix: mmap(reserve)"); return NULL; }
    for (int p = 0; p < P_N; p++) {
        void *a = mmap(base + part_off(p), part_len(p), PROT_READ | (wr[p] ? PROT_WRITE : 0),
                       MAP_SHARED | MAP_FIXED, fd[p], 0);
        if (a == MAP_FAILED || a != base + part_off(p)) {
            perror("phoenix: mmap(part)");
            munmap(base, sizeof(struct ph_shm));
            return NULL;
        }
    }
    return (struct ph_shm *)base;
}

static void close_all(int fd[P_N]) { for (int p = 0; p < P_N; p++) if (fd[p] >= 0) { close(fd[p]); fd[p] = -1; } }

/* Open the three objects with the given flags. 0 ok; -1 one is missing (errno ENOENT) or unreadable. */
static int open_parts(unsigned unit, const int flags[P_N], int fd[P_N])
{
    for (int p = 0; p < P_N; p++) fd[p] = -1;
    for (int p = 0; p < P_N; p++) {
        char name[40];
        name_of(unit, p, name, sizeof(name));
        if ((fd[p] = shm_open(name, flags[p], 0)) == -1) { int e = errno; close_all(fd); errno = e; return -1; }
    }
    return 0;
}

struct ph_shm *ph_shm_create(unsigned unit)
{
    char name[40];
    int fd[P_N] = { -1, -1, -1 };
    if (!page_ok()) return NULL;
    for (int p = 0; p < P_N; p++) { name_of(unit, p, name, sizeof(name)); shm_unlink(name); }   /* a front-end start is a clean start */
    /* The front-end part (with the header the others check) is made last, so a back end that finds it
     * finds the other two as well. */
    for (int p = P_N - 1; p >= 0; p--) {
        name_of(unit, p, name, sizeof(name));
        fd[p] = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd[p] == -1) { perror("phoenix: shm_open(create)"); close_all(fd); return NULL; }
        if (ftruncate(fd[p], (off_t)part_len(p)) == -1) { perror("phoenix: ftruncate"); close_all(fd); return NULL; }
    }
    static const int all[P_N] = { 1, 1, 1 };
    struct ph_shm *s = map_parts(fd, all);
    if (!s) { close_all(fd); return NULL; }
    ph_shm_init(s);
    /* Initialised: from now on the back-end part is read-only here. Re-map it from a read-only open,
     * so this process could not make it writable again with mprotect. */
    close(fd[P_BE]);
    name_of(unit, P_BE, name, sizeof(name));
    fd[P_BE] = shm_open(name, O_RDONLY, 0);
    if (fd[P_BE] == -1 || mmap((uint8_t *)s + PH_OFF_BE, part_len(P_BE), PROT_READ, MAP_SHARED | MAP_FIXED, fd[P_BE], 0) == MAP_FAILED) {
        perror("phoenix: re-map back-end part read-only");
        close_all(fd); munmap(s, sizeof(*s)); return NULL;
    }
    close_all(fd);
    return s;
}

/* The first 16 bytes of the front-end part (magic, version, layout_size, fields_sig) are at the
 * same place in every layout version, so they can be read before trusting the rest. */
struct ph_hdr { uint32_t magic, version, layout_size, fields_sig; };

static int check_fds(const int fd[P_N], unsigned unit, int verbose)
{
    char name[40];
    name_of(unit, P_FE, name, sizeof(name));
    struct stat st[P_N]; struct ph_hdr h;
    for (int p = 0; p < P_N; p++)
        if (fstat(fd[p], &st[p]) == -1) { fprintf(stderr, "phoenix: %s%s: unreadable\n", name, sfx[p]); return -2; }
    if (pread(fd[P_FE], &h, sizeof(h), 0) != (ssize_t)sizeof(h)) { fprintf(stderr, "phoenix: %s: too small or unreadable\n", name); return -2; }
    int sizes_ok = 1;
    for (int p = 0; p < P_N; p++) if (st[p].st_size != (off_t)part_len(p)) sizes_ok = 0;
    if (h.magic != PH_MAGIC || h.version != PH_VERSION || h.layout_size != sizeof(struct ph_shm) || h.fields_sig != PH_FIELDS_SIG || !sizes_ok) {
        char m[400];   /* one write, so it cannot interleave with stdout on a shared terminal */
        snprintf(m, sizeof(m), "phoenix: %s is incompatible: it has magic 0x%08x layout v%u size %u fields 0x%08x (parts %lld+%lld+%lld bytes); "
                 "this build needs 0x%08x v%u size %zu fields 0x%08x (parts %zu+%zu+%zu)\n", name, h.magic, h.version, h.layout_size, h.fields_sig,
                 (long long)st[P_FE].st_size, (long long)st[P_SYNC].st_size, (long long)st[P_BE].st_size,
                 PH_MAGIC, PH_VERSION, sizeof(struct ph_shm), (unsigned)PH_FIELDS_SIG, part_len(P_FE), part_len(P_SYNC), part_len(P_BE));
        fflush(stdout); fputs(m, stderr);
        return -2;
    }
    if (verbose) {
        uint32_t sw = 0;
        if (pread(fd[P_BE], &sw, sizeof(sw), (off_t)(offsetof(struct ph_shm, be_sw_version) - PH_OFF_BE)) != (ssize_t)sizeof(sw)) sw = 0;
        printf("phoenix: %s is compatible: layout v%u size %u; running back end is software v%u\n", name, h.version, h.layout_size, sw);
    }
    return 0;
}

int ph_shm_check(unsigned unit, int verbose)
{
    static const int fl[P_N] = { O_RDONLY, O_RDONLY, O_RDONLY };
    int fd[P_N];
    if (open_parts(unit, fl, fd) != 0) { perror("phoenix: shm_open"); return -1; }
    int rc = check_fds(fd, unit, verbose);
    close_all(fd);
    return rc;
}

static struct ph_shm *open_as(unsigned unit, const int fl[P_N], const int wr[P_N])
{
    int fd[P_N];
    if (open_parts(unit, fl, fd) != 0) { perror("phoenix: shm_open"); return NULL; }
    if (check_fds(fd, unit, 0) != 0) { close_all(fd); return NULL; }
    struct ph_shm *s = map_parts(fd, wr);
    close_all(fd);
    return s;
}

struct ph_shm *ph_shm_open(unsigned unit)          /* back end */
{
    static const int fl[P_N] = { O_RDONLY, O_RDWR, O_RDWR }, wr[P_N] = { 0, 1, 1 };
    return open_as(unit, fl, wr);
}

struct ph_shm *ph_shm_view(unsigned unit)          /* read-only tools */
{
    static const int fl[P_N] = { O_RDONLY, O_RDONLY, O_RDONLY }, wr[P_N] = { 0, 0, 0 };
    return open_as(unit, fl, wr);
}

struct ph_shm *ph_shm_attach(unsigned unit, int *reused)   /* front end */
{
    static const int fl[P_N] = { O_RDWR, O_RDWR, O_RDONLY }, wr[P_N] = { 1, 1, 0 };
    char name[40];
    name_of(unit, P_FE, name, sizeof(name));
    *reused = 0;
    int fd[P_N];
    if (open_parts(unit, fl, fd) != 0) {
        /* Nothing to reuse: a first start, or a part is missing (an operator removed /phoenix-canN for
         * a clean start, or a create died half-way). The parts are only usable together. */
        if (errno != ENOENT) { perror("phoenix: shm_open"); return NULL; }
        return ph_shm_create(unit);
    }
    struct stat st;
    if (fstat(fd[P_FE], &st) == 0 && st.st_size == 0) { close_all(fd); return ph_shm_create(unit); }   /* a create that died before ftruncate */
    /* It exists. A restart must never silently wipe it: it holds the clients' queued frames and the
     * back end's state. If it was made by an incompatible build (other layout version or size),
     * refuse and say so; the operator decides (phoenix-fe -c starts clean on purpose). */
    if (check_fds(fd, unit, 0) != 0) {
        close_all(fd);
        fprintf(stderr, "phoenix: refusing to reuse or wipe %s; run phoenix-fe -c for a deliberate clean start\n", name);
        return NULL;
    }
    struct ph_shm *s = map_parts(fd, wr);
    close_all(fd);
    if (s) *reused = 1;
    return s;
}
