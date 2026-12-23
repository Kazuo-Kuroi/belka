/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-22
 * SPDX-License-Identifier: MIT
 */

/*
 * Machine faults, as /proc names them (<sys/procfs.h>): System V's
 * numbers. A traced fault stops the process before its signal is sent;
 * the tracer may clear it (PRCFAULT, PIOCCFAULT), and then no signal is
 * sent. On amd64 these come from:
 *   FLTILL     an invalid opcode (SIGILL)
 *   FLTPRIV    a general protection fault (SIGSEGV)
 *   FLTBPT     int3 (SIGTRAP); %rip is past it
 *   FLTTRACE   a single step (SIGTRAP), after PRSTEP or the trace flag
 *   FLTACCESS  a misaligned access, or a mapping past its object (SIGBUS)
 *   FLTBOUNDS  an address with no mapping, or not allowed (SIGSEGV)
 *   FLTIZDIV   an integer division by zero (SIGFPE)
 *   FLTFPE     an x87 or SSE exception (SIGFPE)
 * FLTIOVF, FLTSTACK and FLTPAGE are never raised.
 *
 * This header is shared with user programs and uses no kernel types.
 */

#ifndef _SYS_FAULT_H_
#define _SYS_FAULT_H_

#include <stdint.h>

#define FLTILL          1
#define FLTPRIV         2
#define FLTBPT          3
#define FLTTRACE        4
#define FLTACCESS       5
#define FLTBOUNDS       6
#define FLTIOVF         7
#define FLTIZDIV        8
#define FLTFPE          9
#define FLTSTACK        10
#define FLTPAGE         11

/* A set of faults: fault n is bit n % 64 of word n / 64 (praddset). */
typedef struct {
        uint64_t        word[2];
} fltset_t;

#endif /* _SYS_FAULT_H_ */
