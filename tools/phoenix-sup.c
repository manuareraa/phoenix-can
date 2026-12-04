/*
 * phoenix-sup: a minimal supervisor. Starts a program and restarts it at once whenever it
 * dies, logging each death. Stand-in for HAM where HAM is not installed.
 *   phoenix-sup [-n max_restarts] -- program [args...]
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <errno.h>
#include <spawn.h>
#include <unistd.h>
#include <time.h>
#include <sys/wait.h>

extern char **environ;

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

int main(int argc, char **argv)
{
    long max = -1; int opt;
    while ((opt = getopt(argc, argv, "n:")) != -1) {
        if (opt == 'n') max = strtol(optarg, NULL, 0);
        else { fprintf(stderr, "usage: %s [-n max_restarts] -- program [args...]\n", argv[0]); return 2; }
    }
    if (optind >= argc) { fprintf(stderr, "phoenix-sup: no program given\n"); return 2; }
    char **cmd = &argv[optind];
    for (long n = 0; max < 0 || n <= max; n++) {
        pid_t pid;
        if (posix_spawnp(&pid, cmd[0], NULL, NULL, cmd, environ) != 0) { perror("phoenix-sup: spawn"); return 1; }
        fprintf(stderr, "phoenix-sup: started %s pid %d (start %ld)\n", cmd[0], pid, n);
        int st;
        int w;
        while ((w = waitpid(pid, &st, 0)) == -1 && errno == EINTR) {}
        if (w == -1) { perror("phoenix-sup: waitpid"); return 1; }
        double t = now_ms();
        fprintf(stderr, "phoenix-sup: pid %d died (%s %d) at %.3f ms; restarting\n", pid,
                WIFSIGNALED(st) ? "signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st), t);
    }
    return 0;
}
