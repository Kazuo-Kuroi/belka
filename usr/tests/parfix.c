/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * parfix case: a small trace, written to standard output, for par's
 * tests (usr/tests/partest.sh). Times are in microseconds from 1 s.
 *
 *   interleave  thread A enters read on CPU 0 at 1 ms, B enters getpid
 *               at 2 ms, A returns on CPU 1 at 3 ms; CPU 1's records come
 *               first, and a quiet CPU has only progress records
 *   threshold   one call of 2,000 us and one of 2,001 us, and a return
 *               with no entry
 *   data        a read that returns 3 bytes ("hi\n") of 5 asked, a write
 *               of "out", and a failed open with an error
 *   sched       sleep at 3 ms, runnable at 7, switched in at 9, out at 13
 *   loss        a lost-records record between two calls
 *   bad         a record whose length is not a multiple of 8
 *   short       a trace cut inside a record
 */

#define _XOPEN_SOURCE 700

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../sys/sys/syscall.h"
#include "../../sys/sys/trace.h"

#define US(x)   (1000000000ull + (uint64_t)(x) * 1000ull)

static uint8_t out[65536];
static size_t used;

static void
put(const void *p, size_t n)
{
        memcpy(out + used, p, n);
        used += n;
}

static void
rec(int type, int cpu, uint64_t t, const void *p, size_t n)
{
        struct tr_rec r;
        static const uint8_t zero[8];
        size_t len = (sizeof(r) + n + 7) & ~(size_t)7;

        r.tr_type = (uint16_t)type;
        r.tr_len = (uint16_t)len;
        r.tr_cpu = (uint16_t)cpu;
        r.tr_flags = 0;
        r.tr_time = t;
        put(&r, sizeof(r));
        put(p, n);
        put(zero, len - sizeof(r) - n);
}

static void
progress(int cpu, uint64_t t)
{
        rec(TR_PROGRESS, cpu, t, NULL, 0);
}

static void
name(uint64_t tid, int pid, const char *nm)
{
        struct tr_proc tp;

        memset(&tp, 0, sizeof(tp));
        tp.tp_who.tw_tid = tid;
        tp.tp_who.tw_pid = pid;
        tp.tp_who.tw_lwpid = 1;
        snprintf(tp.tp_name, sizeof(tp.tp_name), "%s", nm);
        rec(TR_NAME, 0, US(0), &tp, sizeof(tp));
}

/* A call's entry or exit, with data (argno, dir, bytes) if given. */
static void
sys(int type, int cpu, uint64_t t, uint64_t tid, int pid, unsigned int code,
    int error, int64_t rv, const int64_t *args, int argno, int dir,
    const char *data, size_t dlen, uint32_t total)
{
        uint8_t buf[512];
        struct tr_sys ts;
        struct tr_data td;
        size_t n = 0;

        memset(&ts, 0, sizeof(ts));
        ts.ts_who.tw_tid = tid;
        ts.ts_who.tw_pid = pid;
        ts.ts_who.tw_lwpid = 1;
        ts.ts_code = code;
        ts.ts_error = error;
        ts.ts_nargs = 6;
        ts.ts_rval[0] = rv;
        for (int i = 0; i < 6 && args != NULL; i++)
                ts.ts_arg[i] = args[i];
        memcpy(buf, &ts, sizeof(ts));
        n = sizeof(ts);
        if (data != NULL) {
                td.td_argno = (uint8_t)argno;
                td.td_dir = (uint8_t)dir;
                td.td_len = (uint16_t)dlen;
                td.td_total = total;
                memcpy(buf + n, &td, sizeof(td));
                memcpy(buf + n + sizeof(td), data, dlen);
                n += (sizeof(td) + dlen + 7) & ~(size_t)7;
                ((struct tr_sys *)(void *)buf)->ts_ndata = 1;
        }
        rec(type, cpu, t, buf, n);
}

static void
sched(int type, int cpu, uint64_t t, uint64_t tid, int pid, int reason)
{
        struct tr_sched tq;

        memset(&tq, 0, sizeof(tq));
        tq.tq_who.tw_tid = tid;
        tq.tq_who.tw_pid = pid;
        tq.tq_who.tw_lwpid = 1;
        tq.tq_reason = (int16_t)reason;
        tq.tq_cpu = (int16_t)cpu;
        tq.tq_pri = 60;
        rec(type, cpu, t, &tq, sizeof(tq));
}

int
main(int argc, char **argv)
{
        const char *c = argc > 1 ? argv[1] : "";
        struct tr_filehdr h;
        int64_t a[6] = { 0 };

        memset(&h, 0, sizeof(h));
        memcpy(h.th_magic, TR_MAGIC, 8);
        h.th_version = TR_VERSION;
        h.th_byteorder = TR_BYTEORDER;
        h.th_hdrlen = sizeof(h);
        h.th_classes = TRC_ALL;
        h.th_clock_hz = 1000000000;
        h.th_ncpus = 3;
        snprintf(h.th_abi, sizeof(h.th_abi), "belka-amd64");
        put(&h, sizeof(h));
        name(1, 100, "alpha");
        name(2, 200, "beta");

        if (strcmp(c, "interleave") == 0) {
                /* CPU 1's chunk first, then CPU 0's; CPU 2 only progress. */
                a[0] = 3; a[1] = 0x1000; a[2] = 5;
                sys(TR_SYSEXIT, 1, US(3000), 1, 100, SYS_read, 0, 5, a, -1,
                    0, NULL, 0, 0);
                progress(1, US(3500));
                progress(2, US(3500));
                sys(TR_SYSENTER, 0, US(1000), 1, 100, SYS_read, 0, 0, a, -1,
                    0, NULL, 0, 0);
                sys(TR_SYSENTER, 0, US(2000), 2, 200, SYS_getpid, 0, 0, NULL,
                    -1, 0, NULL, 0, 0);
                progress(0, US(3500));
        } else if (strcmp(c, "threshold") == 0) {
                sys(TR_SYSENTER, 0, US(1000), 1, 100, SYS_getpid, 0, 0, NULL,
                    -1, 0, NULL, 0, 0);
                sys(TR_SYSEXIT, 0, US(3000), 1, 100, SYS_getpid, 0, 100,
                    NULL, -1, 0, NULL, 0, 0);
                sys(TR_SYSENTER, 0, US(4000), 1, 100, SYS_getpid, 0, 0, NULL,
                    -1, 0, NULL, 0, 0);
                sys(TR_SYSEXIT, 0, US(6001), 1, 100, SYS_getpid, 0, 100,
                    NULL, -1, 0, NULL, 0, 0);
                sys(TR_SYSEXIT, 0, US(7000), 2, 200, SYS_getpid, 0, 200,
                    NULL, -1, 0, NULL, 0, 0);
                progress(0, US(8000));
        } else if (strcmp(c, "data") == 0) {
                a[0] = 0; a[1] = 0x1000; a[2] = 5;
                sys(TR_SYSENTER, 0, US(1000), 1, 100, SYS_read, 0, 0, a, -1,
                    0, NULL, 0, 0);
                sys(TR_SYSEXIT, 0, US(1100), 1, 100, SYS_read, 0, 3, a, 1,
                    TRD_OUT, "hi\n", 3, 3);
                a[0] = 1; a[2] = 3;
                sys(TR_SYSENTER, 0, US(1200), 1, 100, SYS_write, 0, 0, a, 1,
                    TRD_IN, "out", 3, 3);
                sys(TR_SYSEXIT, 0, US(1300), 1, 100, SYS_write, 0, 3, a, -1,
                    0, NULL, 0, 0);
                sys(TR_SYSENTER, 0, US(1400), 1, 100, SYS_open, 0, 0, a, 0,
                    TRD_IN | TRD_STRING, "/nonexistent", 12, 12);
                sys(TR_SYSEXIT, 0, US(1500), 1, 100, SYS_open, ENOENT, -1, a,
                    -1, 0, NULL, 0, 0);
                progress(0, US(2000));
        } else if (strcmp(c, "sched") == 0) {
                sched(TR_SWITCHIN, 0, US(1000), 1, 100, 0);
                sched(TR_SWITCHOUT, 0, US(3000), 1, 100, TRW_SLEEP);
                rec(TR_IDLE, 0, US(3000), NULL, 0);
                sched(TR_RUNNABLE, 0, US(7000), 1, 100, 0);
                sched(TR_SWITCHIN, 0, US(9000), 1, 100, 0);
                sched(TR_SWITCHOUT, 0, US(13000), 1, 100, TRW_PREEMPT);
                progress(0, US(14000));
        } else if (strcmp(c, "loss") == 0) {
                struct tr_lost tl = { 7 };

                sys(TR_SYSENTER, 0, US(1000), 1, 100, SYS_getpid, 0, 0, NULL,
                    -1, 0, NULL, 0, 0);
                sys(TR_SYSEXIT, 0, US(1001), 1, 100, SYS_getpid, 0, 100,
                    NULL, -1, 0, NULL, 0, 0);
                rec(TR_LOST, 0, US(1500), &tl, sizeof(tl));
                sys(TR_SYSENTER, 0, US(2000), 1, 100, SYS_getpid, 0, 0, NULL,
                    -1, 0, NULL, 0, 0);
                sys(TR_SYSEXIT, 0, US(2001), 1, 100, SYS_getpid, 0, 100,
                    NULL, -1, 0, NULL, 0, 0);
                progress(0, US(3000));
        } else if (strcmp(c, "bad") == 0) {
                struct tr_rec r = { TR_SYSENTER, 13, 0, 0, US(1000) };

                put(&r, sizeof(r));
                put("12345", 5);
        } else if (strcmp(c, "short") == 0) {
                sys(TR_SYSENTER, 0, US(1000), 1, 100, SYS_getpid, 0, 0, NULL,
                    -1, 0, NULL, 0, 0);
                used -= 20;             /* cut inside it */
        } else {
                fprintf(stderr, "parfix: no case %s\n", c);
                return 2;
        }
        fwrite(out, 1, used, stdout);
        return 0;
}
