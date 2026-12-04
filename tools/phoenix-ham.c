/*
 * phoenix-ham: hand a driver to the QNX High Availability Manager (HAM) with a
 * "restart on death" rule, the stock way to keep a QNX driver alive.
 *   phoenix-ham <entity> '<full command line>'   HAM starts the program and restarts it whenever it dies
 *   phoenix-ham -d <entity>                     detach (HAM stops watching; the program keeps running)
 * The HAM itself (ham) must already be running. Follows the "Simple restart" example in the
 * HAM docs: ham_attach + CONDDEATH condition + restart action, both rearmed after each restart.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <ha/ham.h>

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "-d") == 0) {
        if (ham_detach_name(0, argv[2], 0) == -1) { fprintf(stderr, "phoenix-ham: detach %s: %s\n", argv[2], strerror(errno)); return 1; }
        printf("phoenix-ham: detached %s\n", argv[2]);
        return 0;
    }
    if (argc != 3) { fprintf(stderr, "usage: %s <entity> '<full command line>' | -d <entity>\n", argv[0]); return 2; }
    const char *name = argv[1], *line = argv[2];
    if (ham_connect(0) == -1) { fprintf(stderr, "phoenix-ham: no HAM running (%s)\n", strerror(errno)); return 1; }
    int rc = 1;
    ham_entity_t *e = ham_attach(name, 0, -1, line, 0);
    if (!e) { fprintf(stderr, "phoenix-ham: attach %s: %s\n", name, strerror(errno)); goto out; }
    ham_condition_t *c = ham_condition(e, CONDDEATH, "death", HREARMAFTERRESTART);
    if (!c) { fprintf(stderr, "phoenix-ham: condition: %s\n", strerror(errno)); goto out; }
    if (!ham_action_restart(c, "restart", line, HREARMAFTERRESTART)) { fprintf(stderr, "phoenix-ham: restart action: %s\n", strerror(errno)); goto out; }
    printf("phoenix-ham: HAM now runs and restarts '%s' as entity %s\n", line, name);
    rc = 0;
out:
    ham_disconnect(0);
    return rc;
}
