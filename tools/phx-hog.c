// SPDX-License-Identifier: Apache-2.0
/* phx-hog: burn one CPU with no kernel calls at all (load for scripts/trace.sh).
 * Run it with "on -p <prio> -C <cpu> phx-hog"; stop it with slay. */
int main(void)
{
    volatile unsigned long n = 0;
    for (;;)
        n++;
}
