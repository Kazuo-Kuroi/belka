/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * swaptest MB: more anonymous memory than the machine has, so that the
 * pager writes some out and faults bring it back. Every page gets its
 * own pattern, and is checked twice over; then a forked child checks
 * half of them and writes the last quarter (copies, under pressure),
 * while the parent checks that its own are unchanged. Prints
 * "swaptest: ok" and exits 0, or says what was wrong and exits 1.
 */

#define _XOPEN_SOURCE 600

#include <sys/mman.h>
#include <sys/wait.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define PAGE    4096

static uint64_t
pattern(size_t page, unsigned int salt)
{
        return UINT64_C(0x9e3779b97f4a7c15) * (page + 1) ^ salt;
}

/* Each page's words its pattern (with the word's index); 0 or the page. */
static void
fill(volatile uint64_t *m, size_t from, size_t to, unsigned int salt)
{
        for (size_t p = from; p < to; p++)
                for (size_t w = 0; w < PAGE / 8; w += 64)
                        m[p * (PAGE / 8) + w] = pattern(p, salt) + w;
}

static long
check(volatile uint64_t *m, size_t from, size_t to, unsigned int salt)
{
        for (size_t p = from; p < to; p++)
                for (size_t w = 0; w < PAGE / 8; w += 64)
                        if (m[p * (PAGE / 8) + w] != pattern(p, salt) + w)
                                return (long)p;
        return -1;
}

int
main(int argc, char **argv)
{
        size_t mb = argc > 1 ? strtoul(argv[1], NULL, 10) : 640;
        size_t npages = mb * 1024 * 1024 / PAGE, half = npages / 2;
        size_t quarter = npages - npages / 4;
        volatile uint64_t *m;
        long bad;
        pid_t pid;
        int status;

        m = mmap(NULL, npages * PAGE, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANON, -1, 0);
        if (m == MAP_FAILED) {
                perror("swaptest: mmap");
                return 1;
        }
        fill(m, 0, npages, 0);
        for (int round = 0; round < 2; round++) {
                if ((bad = check(m, 0, npages, 0)) >= 0) {
                        printf("swaptest: page %ld wrong, round %d\n", bad,
                            round);
                        return 1;
                }
        }
        if ((pid = fork()) < 0) {
                perror("swaptest: fork");
                return 1;
        }
        if (pid == 0) {
                if ((bad = check(m, 0, half, 0)) >= 0) {
                        printf("swaptest: child: page %ld wrong\n", bad);
                        _exit(1);
                }
                fill(m, quarter, npages, 1);
                if ((bad = check(m, quarter, npages, 1)) >= 0) {
                        printf("swaptest: child: copy %ld wrong\n", bad);
                        _exit(1);
                }
                _exit(0);
        }
        if ((bad = check(m, half, npages, 0)) >= 0) {
                printf("swaptest: parent: page %ld wrong\n", bad);
                return 1;
        }
        if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
            WEXITSTATUS(status) != 0) {
                printf("swaptest: the child failed (status %#x)\n", status);
                return 1;
        }
        if ((bad = check(m, 0, npages, 0)) >= 0) {
                printf("swaptest: parent, after: page %ld wrong\n", bad);
                return 1;
        }
        printf("swaptest: ok, %zu MB\n", mb);
        return 0;
}
