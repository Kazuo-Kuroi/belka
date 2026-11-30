/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * par: process activity, collected through /dev/trace (<sys/trace.h>)
 * and reported, or saved and reported later.
 *
 *   par [options] command [argument ...]    trace a command (held until
 *                                           traced, then released)
 *   par [options] -p pid ...                trace running processes
 *   par [options] -s|-r|-k [-t secs]        trace the whole system
 *   par [report options] < trace            report a saved trace
 *
 * Collection: -s system calls and signals, -r scheduling, -k disk I/O,
 * -p pid (repeatable) a target, -i its children (and a command's) too,
 * -t seconds a time limit, -O file the trace saved. Report: -S a
 * summary of system calls, -SS also each call and signal, -Q
 * scheduling summaries, -QQ also each scheduling event, -P pid
 * (repeatable) only those processes, -n name (or number) only those
 * calls in the detail, -e name not those, -l thread ids too, -c no CPU
 * numbers, -d every call on two lines, -u microseconds, -a n and -b n
 * the bytes of text and of binary data shown, -A and -B data as text or
 * as binary, -z the summary by name, -o file the report there.
 *
 * A command with no report or collection option is "-s -SS".
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "../../../sys/sys/trace.h"

#include "sysnames.h"           /* sysname[n] */

#define NNAMES          (sizeof(sysname) / sizeof(sysname[0]))
#define MAXCPU          64
#define MAXTHREADS      1024
#define MAXPIDS         64
#define MAXSEL          64
#define SPLIT_NS        2000000ull      /* 2,000 microseconds */

static const char *prog = "par";
static FILE *rep;

/* Options. */
static int opt_s, opt_r, opt_k, opt_i, opt_S, opt_Q, opt_l, opt_c, opt_d,
    opt_u, opt_z, opt_alim = 30, opt_blim = 16, opt_binary = -1;
static unsigned int opt_t;
static const char *opt_O;
static pid_t cap_pids[MAXPIDS], rep_pids[MAXPIDS];
static int ncap, nrep;
static struct { int on; int num; char name[32]; } sel[MAXSEL];
static int nsel, sel_first_include = -1;

/* --- Selection. --- */

static int
pid_reported(pid_t pid)
{
        if (nrep == 0)
                return 1;
        for (int i = 0; i < nrep; i++)
                if (rep_pids[i] == pid)
                        return 1;
        return 0;
}

static void
pid_report_add(pid_t pid)
{
        if (pid_reported(pid) && nrep > 0)
                return;
        if (nrep < MAXPIDS)
                rep_pids[nrep++] = pid;
}

static const char *
callname(unsigned int n, char *buf, size_t len)
{
        if (n < NNAMES && sysname[n] != NULL)
                return sysname[n];
        snprintf(buf, len, "syscall#%u", n);
        return buf;
}

static int
call_number(const char *name)
{
        char *end;
        long v = strtol(name, &end, 10);

        if (*end == '\0' && v >= 0)
                return (int)v;
        for (size_t i = 0; i < NNAMES; i++)
                if (sysname[i] != NULL && strcasecmp(sysname[i], name) == 0)
                        return (int)i;
        return -1;
}

/* Whether call n's detail is shown (summary counts are not filtered). */
static int
call_shown(unsigned int n)
{
        int shown = sel_first_include != 1;

        for (int i = 0; i < nsel; i++)
                if (sel[i].num == (int)n)
                        shown = sel[i].on;
        return shown;
}

/* --- Threads. --- */

struct thr {
        uint64_t        tid;
        int32_t         pid, lwpid;
        char            name[16];
        /* The call it is in. */
        int             in;
        unsigned int    code;
        uint64_t        t0;
        int             cpu0;
        char            entry[512];
        int             printed;        /* its entry line is out */
        /* Scheduling. */
        int             running;
        uint64_t        run0, queue0, sleep0;
        int             queued, sleeping;
        uint64_t        run, queue, sleep, slices, migrations;
        int             lastcpu;
        uint64_t        reasons[5];
        int             exited;
};

static struct thr thr[MAXTHREADS];
static int nthr;

static struct thr *
thread(const struct tr_who *w)
{
        for (int i = 0; i < nthr; i++)
                if (thr[i].tid == w->tw_tid)
                        return &thr[i];
        if (nthr == MAXTHREADS)
                return &thr[MAXTHREADS - 1];
        memset(&thr[nthr], 0, sizeof(thr[nthr]));
        thr[nthr].tid = w->tw_tid;
        thr[nthr].pid = w->tw_pid;
        thr[nthr].lwpid = w->tw_lwpid;
        thr[nthr].lastcpu = -1;
        snprintf(thr[nthr].name, sizeof(thr[nthr].name), "%d",
            (int)w->tw_pid);
        return &thr[nthr++];
}

/* A process's name, for each of its threads known. */
static void
name_pid(int32_t pid, const char *name)
{
        for (int i = 0; i < nthr; i++)
                if (thr[i].pid == pid)
                        snprintf(thr[i].name, sizeof(thr[i].name), "%.15s",
                            name);
}

/* --- Summary of calls. --- */

struct sumrec {
        char            name[24];
        uint64_t        count, ns;
};

static struct sumrec sums[600];
static int nsums;

static void
sum_add(const char *name, int entered, uint64_t ns)
{
        int i;

        for (i = 0; i < nsums; i++)
                if (strcmp(sums[i].name, name) == 0)
                        break;
        if (i == nsums) {
                if (nsums == (int)(sizeof(sums) / sizeof(sums[0])))
                        return;
                snprintf(sums[nsums++].name, sizeof(sums[0].name), "%s",
                    name);
        }
        sums[i].count += (uint64_t)entered;
        sums[i].ns += ns;
}

static int
sum_cmp(const void *a, const void *b)
{
        const struct sumrec *x = a, *y = b;

        if (!opt_z) {
                if (x->ns != y->ns)
                        return x->ns > y->ns ? -1 : 1;
                if (x->count != y->count)
                        return x->count > y->count ? -1 : 1;
        }
        return strcmp(x->name, y->name);
}

/* --- Lines. --- */

static uint64_t t_first;
static int have_first;

static void
stamp(uint64_t t, int cpu, const struct thr *th)
{
        double ms = (double)(t - t_first) / 1e6;

        if (opt_u)
                fprintf(rep, "%10.3fms", ms);
        else
                fprintf(rep, "%7.0fmS", ms);
        if (!opt_c)
                fprintf(rep, "[%2d]", cpu);
        if (th != NULL) {
                if (opt_l)
                        fprintf(rep, " %8s(%d.%d) ", th->name, (int)th->pid,
                            (int)th->lwpid);
                else
                        fprintf(rep, " %8s(%d) ", th->name, (int)th->pid);
        } else {
                fprintf(rep, " ");
        }
}

/* Data: text in quotes (control bytes escaped), or binary in <hex>. */
static size_t
show_data(char *out, size_t len, const uint8_t *p, size_t n, size_t total,
    int string)
{
        int binary = opt_binary == 1;
        size_t k = 0, lim;

        if (opt_binary != 1 && !string)
                for (size_t i = 0; i < n && i < 64; i++)
                        if (!isprint(p[i]) && !isspace(p[i]))
                                binary = 1;
        if (string || (opt_binary == 0 && !binary))
                binary = 0;
        lim = binary ? (size_t)opt_blim : (size_t)opt_alim;
        if (binary) {
                k += (size_t)snprintf(out + k, len - k, "<");
                for (size_t i = 0; i < n && i < lim && k + 4 < len; i++)
                        k += (size_t)snprintf(out + k, len - k, "%s%02x",
                            i > 0 ? " " : "", p[i]);
                k += (size_t)snprintf(out + k, len - k, ">");
        } else {
                out[k++] = '"';
                for (size_t i = 0; i < n && i < lim && k + 5 < len; i++) {
                        int c = p[i];

                        if (c == '\n')
                                k += (size_t)snprintf(out + k, len - k, "\\n");
                        else if (c == '\t')
                                k += (size_t)snprintf(out + k, len - k, "\\t");
                        else if (!isprint(c))
                                k += (size_t)snprintf(out + k, len - k,
                                    "\\%03o", c);
                        else
                                out[k++] = (char)c;
                }
                out[k++] = '"';
                out[k] = '\0';
        }
        if (total > lim || total > n)
                k += (size_t)snprintf(out + k, len - k, "...");
        return k;
}

/*
 * The arguments of a call: each data the record carries in place of
 * its pointer, the rest as numbers.
 */
static void
format_args(const struct tr_sys *ts, const uint8_t *data, size_t dlen,
    int dir, char *out, size_t len, const char **outdata)
{
        const uint8_t *dp[6] = { 0 };
        const struct tr_data *dd[6] = { 0 };
        size_t k = 0, off = 0;
        char tmp[256];

        for (unsigned int i = 0; i < ts->ts_ndata; i++) {
                struct tr_data td;

                if (off + sizeof(td) > dlen)
                        break;
                memcpy(&td, data + off, sizeof(td));
                if (off + sizeof(td) + td.td_len > dlen || td.td_argno >= 6)
                        break;
                if ((td.td_dir & dir) != 0 || (td.td_dir & TRD_STRING) != 0) {
                        dd[td.td_argno] = (const struct tr_data *)(const void *)
                            (data + off);
                        dp[td.td_argno] = data + off + sizeof(td);
                }
                off += (sizeof(td) + td.td_len + 7) & ~(size_t)7;
        }
        if (outdata != NULL)
                *outdata = NULL;
        out[0] = '\0';
        for (int i = 0; i < 3; i++) {
                if (dp[i] != NULL) {
                        show_data(tmp, sizeof(tmp), dp[i], dd[i]->td_len,
                            dd[i]->td_total,
                            (dd[i]->td_dir & TRD_STRING) != 0);
                } else {
                        int64_t v = ts->ts_arg[i];

                        if (v >= -4096 && v <= 65536)
                                snprintf(tmp, sizeof(tmp), "%lld",
                                    (long long)v);
                        else
                                snprintf(tmp, sizeof(tmp), "0x%llx",
                                    (unsigned long long)v);
                }
                k += (size_t)snprintf(out + k, k < len ? len - k : 0, "%s%s",
                    i > 0 ? ", " : "", tmp);
        }
}

static void
result(const struct tr_sys *ts, char *out, size_t len)
{
        if (ts->ts_error != 0)
                snprintf(out, len, "errno = %d (%s)", (int)ts->ts_error,
                    strerror(ts->ts_error));
        else if (ts->ts_rval[0] == 0)
                snprintf(out, len, "OK");
        else
                snprintf(out, len, "%lld", (long long)ts->ts_rval[0]);
}

/* A pending entry printed by itself (it is not over yet). */
static void
flush_entry(struct thr *th)
{
        char nb[24];

        if (!th->in || th->printed || opt_S < 2 || !call_shown(th->code))
                return;
        stamp(th->t0, th->cpu0, th);
        fprintf(rep, "%s(%s)\n", callname(th->code, nb, sizeof(nb)),
            th->entry);
        th->printed = 1;
}

static void
sys_enter(const struct tr_rec *r, const struct tr_sys *ts, const uint8_t *d,
    size_t dlen)
{
        struct thr *th = thread(&ts->ts_who);
        char nb[24];

        if (!pid_reported(th->pid))
                return;
        flush_entry(th);                /* a new one without the end */
        th->in = 1;
        th->printed = 0;
        th->code = ts->ts_code;
        th->t0 = r->tr_time;
        th->cpu0 = r->tr_cpu;
        format_args(ts, d, dlen, TRD_IN, th->entry, sizeof(th->entry), NULL);
        sum_add(callname(ts->ts_code, nb, sizeof(nb)), 1, 0);
}

static void
sys_exit(const struct tr_rec *r, const struct tr_sys *ts, const uint8_t *d,
    size_t dlen)
{
        struct thr *th = thread(&ts->ts_who);
        char nb[24], res[96], args[512];
        const char *name = callname(ts->ts_code, nb, sizeof(nb));
        int matched = th->in && th->code == ts->ts_code;
        uint64_t ns = matched ? r->tr_time - th->t0 : 0;

        if (!pid_reported(th->pid) || ts->ts_restart)
                return;
        if (th->in && !matched)
                flush_entry(th);
        if (matched)
                sum_add(name, 0, ns);
        result(ts, res, sizeof(res));
        format_args(ts, d, dlen, TRD_OUT, args, sizeof(args), NULL);
        if (opt_S < 2 || !call_shown(ts->ts_code)) {
                th->in = 0;
                return;
        }
        if (matched && !th->printed && (opt_d ? ns == 0 : ns <= SPLIT_NS)) {
                stamp(th->t0, th->cpu0, th);
                fprintf(rep, "%s(%s)%s%s\n", name,
                    ts->ts_error == 0 && ts->ts_ndata > 0 ? args : th->entry,
                    ts->ts_error == 0 ? " = " : " ", res);
                th->in = 0;
                return;
        }
        if (matched && !th->printed)
                flush_entry(th);
        th->in = 0;
        stamp(r->tr_time, r->tr_cpu, th);
        fprintf(rep, "END-%s()%s%s", name, ts->ts_error == 0 ? " = " : " ",
            res);
        if (ts->ts_error == 0 && ts->ts_ndata > 0)
                fprintf(rep, " (%s)", args);
        fprintf(rep, "\n");
}

/* --- Scheduling. --- */

static struct {
        uint64_t        run, idle, idle0;
        int             idling, seen;
        uint64_t        dispatches;
} cpus[MAXCPU];

static uint64_t t_last;

static void
sched_event(const struct tr_rec *r, const struct tr_sched *tq)
{
        struct thr *th = thread(&tq->tq_who);
        int cpu = r->tr_cpu;
        uint64_t t = r->tr_time;
        static const char *const why[] = { "unknown", "sleep", "preempt",
            "yield", "exit" };

        switch (r->tr_type) {
        case TR_RUNNABLE:
                if (th->sleeping && t >= th->sleep0)
                        th->sleep += t - th->sleep0;
                th->sleeping = 0;
                th->queued = 1;
                th->queue0 = t;
                break;
        case TR_SWITCHIN:
                if (th->queued && t >= th->queue0)
                        th->queue += t - th->queue0;
                th->queued = 0;
                th->running = 1;
                th->run0 = t;
                th->slices++;
                if (th->lastcpu >= 0 && th->lastcpu != cpu)
                        th->migrations++;
                th->lastcpu = cpu;
                cpus[cpu].dispatches++;
                if (cpus[cpu].idling && t >= cpus[cpu].idle0)
                        cpus[cpu].idle += t - cpus[cpu].idle0;
                cpus[cpu].idling = 0;
                break;
        case TR_SWITCHOUT:
                if (th->running && t >= th->run0) {
                        th->run += t - th->run0;
                        cpus[cpu].run += t - th->run0;
                }
                th->running = 0;
                if (tq->tq_reason >= 0 && tq->tq_reason < 5)
                        th->reasons[tq->tq_reason]++;
                if (tq->tq_reason == TRW_SLEEP) {
                        th->sleeping = 1;
                        th->sleep0 = t;
                } else if (tq->tq_reason == TRW_PREEMPT ||
                    tq->tq_reason == TRW_YIELD) {
                        th->queued = 1;
                        th->queue0 = t;
                }
                break;
        default:
                break;
        }
        if (opt_Q >= 2 && pid_reported(th->pid)) {
                stamp(t, cpu, th);
                if (r->tr_type == TR_RUNNABLE)
                        fprintf(rep, "runnable on cpu %d, pri %d\n",
                            tq->tq_cpu, tq->tq_pri);
                else if (r->tr_type == TR_SWITCHIN)
                        fprintf(rep, "switch in, pri %d\n", tq->tq_pri);
                else
                        fprintf(rep, "switch out (%s), pri %d\n",
                            tq->tq_reason >= 0 && tq->tq_reason < 5 ?
                            why[tq->tq_reason] : "?", tq->tq_pri);
        }
}

static void
sched_idle(const struct tr_rec *r)
{
        int cpu = r->tr_cpu;

        if (!cpus[cpu].idling) {
                cpus[cpu].idling = 1;
                cpus[cpu].idle0 = r->tr_time;
        }
        if (opt_Q >= 2) {
                stamp(r->tr_time, cpu, NULL);
                fprintf(rep, "idle\n");
        }
}

/* --- One record. --- */

static uint64_t lost_total;
static pid_t gone_pids[MAXPIDS];
static int ngone;

/* Whether pid has been seen to exit (its TR_EXIT read). */
static int
seen_gone(pid_t pid)
{
        for (int i = 0; i < ngone; i++)
                if (gone_pids[i] == pid)
                        return 1;
        return 0;
}

static void
record(const struct tr_rec *r, const uint8_t *p, size_t plen)
{
        const struct tr_sys *ts = (const void *)p;
        const struct tr_sig *tg = (const void *)p;
        const struct tr_proc *tp = (const void *)p;
        const struct tr_disk *tk = (const void *)p;

        if (r->tr_type != TR_CONFIG && r->tr_type != TR_PROGRESS) {
                if (!have_first) {
                        t_first = r->tr_time;
                        have_first = 1;
                }
                if (r->tr_time > t_last)
                        t_last = r->tr_time;
        }
        if (r->tr_cpu < MAXCPU)
                cpus[r->tr_cpu].seen = 1;
        switch (r->tr_type) {
        case TR_SYSENTER:
        case TR_SYSEXIT:
                if (plen < sizeof(*ts))
                        return;
                if (r->tr_type == TR_SYSENTER)
                        sys_enter(r, ts, p + sizeof(*ts), plen - sizeof(*ts));
                else
                        sys_exit(r, ts, p + sizeof(*ts), plen - sizeof(*ts));
                break;
        case TR_SIGSEND:
        case TR_SIGDELIVER:
                if (plen < sizeof(*tg) || opt_S < 2)
                        return;
                if (r->tr_type == TR_SIGSEND && !pid_reported(tg->tg_pid) &&
                    !pid_reported(tg->tg_who.tw_pid))
                        return;
                if (r->tr_type == TR_SIGDELIVER &&
                    !pid_reported(tg->tg_who.tw_pid))
                        return;
                flush_entry(thread(&tg->tg_who));
                stamp(r->tr_time, r->tr_cpu, thread(&tg->tg_who));
                if (r->tr_type == TR_SIGSEND)
                        fprintf(rep, "send %s to pid %d\n",
                            strsignal(tg->tg_sig), (int)tg->tg_pid);
                else if (tg->tg_handler != 0)
                        fprintf(rep, "received %s (handler 0x%llx)\n",
                            strsignal(tg->tg_sig),
                            (unsigned long long)tg->tg_handler);
                else
                        fprintf(rep, "received %s\n", strsignal(tg->tg_sig));
                break;
        case TR_RUNNABLE:
        case TR_SWITCHIN:
        case TR_SWITCHOUT:
                if (plen >= sizeof(struct tr_sched))
                        sched_event(r, (const void *)p);
                break;
        case TR_IDLE:
                sched_idle(r);
                break;
        case TR_FORK:
                if (plen < sizeof(*tp))
                        return;
                {
                        struct thr *child = thread(&tp->tp_child);

                        snprintf(child->name, sizeof(child->name), "%s",
                            thread(&tp->tp_who)->name);
                        if (opt_i && nrep > 0 && pid_reported(tp->tp_who.tw_pid))
                                pid_report_add(tp->tp_child.tw_pid);
                        if (opt_S >= 2 && pid_reported(tp->tp_who.tw_pid)) {
                                flush_entry(thread(&tp->tp_who));
                                stamp(r->tr_time, r->tr_cpu,
                                    thread(&tp->tp_who));
                                fprintf(rep, "fork: child %d\n",
                                    (int)tp->tp_child.tw_pid);
                        }
                }
                break;
        case TR_EXEC:
        case TR_NAME:
                if (plen < sizeof(*tp))
                        return;
                (void)thread(&tp->tp_who);
                name_pid(tp->tp_who.tw_pid, tp->tp_name);
                break;
        case TR_EXIT:
                if (plen < sizeof(*tp))
                        return;
                {
                        struct thr *th = thread(&tp->tp_who);

                        flush_entry(th);
                        if (th->running && r->tr_time >= th->run0)
                                th->run += r->tr_time - th->run0;
                        th->running = 0;
                        th->exited = 1;
                        if (ngone < MAXPIDS && !seen_gone(th->pid))
                                gone_pids[ngone++] = th->pid;
                        if (opt_S >= 2 && pid_reported(th->pid)) {
                                stamp(r->tr_time, r->tr_cpu, th);
                                fprintf(rep, "exit, status 0x%x\n",
                                    (unsigned int)tp->tp_status);
                        }
                }
                break;
        case TR_DISKSTART:
        case TR_DISKDONE:
                if (plen < sizeof(*tk) || !opt_k ||
                    !pid_reported(tk->tk_who.tw_pid))
                        return;
                stamp(r->tr_time, r->tr_cpu, thread(&tk->tk_who));
                fprintf(rep, "disk %.15s %s %s %llu bytes at sector %llu\n",
                    tk->tk_dev, r->tr_type == TR_DISKSTART ? "start" : "done",
                    (tk->tk_flags & TRK_WRITE) != 0 ? "write" : "read",
                    (unsigned long long)tk->tk_bytes,
                    (unsigned long long)tk->tk_sector);
                break;
        case TR_LOST:
                if (plen >= sizeof(struct tr_lost)) {
                        lost_total += ((const struct tr_lost *)
                            (const void *)p)->tl_count;
                        stamp(r->tr_time, r->tr_cpu, NULL);
                        fprintf(rep, "*** events lost on cpu %d: %llu in "
                            "all\n", r->tr_cpu,
                            (unsigned long long)lost_total);
                }
                break;
        default:
                break;
        }
}

/* --- The merge. --- */

struct pending {
        uint64_t        time, seq;
        int             cpu;
        size_t          len;
        uint8_t         *rec;
};

static struct pending *pend;
static size_t npend, cappend;
static uint64_t progress[MAXCPU];
static int has_progress[MAXCPU];
static uint64_t seqno;

static int
pend_cmp(const void *a, const void *b)
{
        const struct pending *x = a, *y = b;

        if (x->time != y->time)
                return x->time < y->time ? -1 : 1;
        if (x->cpu != y->cpu)
                return x->cpu < y->cpu ? -1 : 1;
        return x->seq < y->seq ? -1 : 1;
}

/* Every pending record before limit, in order (all at the end: ~0). */
static void
drain(uint64_t limit)
{
        size_t k = 0;

        qsort(pend, npend, sizeof(*pend), pend_cmp);
        while (k < npend && pend[k].time < limit) {
                const struct tr_rec *r = (const void *)pend[k].rec;

                record(r, pend[k].rec + sizeof(*r), pend[k].len - sizeof(*r));
                free(pend[k].rec);
                k++;
        }
        memmove(pend, pend + k, (npend - k) * sizeof(*pend));
        npend -= k;
}

static void
merge_progress(void)
{
        uint64_t min = UINT64_MAX;
        int any = 0;

        for (int i = 0; i < MAXCPU; i++)
                if (has_progress[i]) {
                        any = 1;
                        if (progress[i] < min)
                                min = progress[i];
                }
        if (any)
                drain(min);
}

/*
 * A chunk of records (as read, or from a file): checked, queued, and
 * those every CPU has passed handed on. 0, or -1 if it is malformed.
 */
static int
feed(const uint8_t *buf, size_t len, size_t *used)
{
        size_t off = 0;

        while (off + sizeof(struct tr_rec) <= len) {
                struct tr_rec r;

                memcpy(&r, buf + off, sizeof(r));
                if (r.tr_len < sizeof(r) || (r.tr_len & 7) != 0 ||
                    r.tr_cpu >= MAXCPU) {
                        *used = off;
                        return -1;
                }
                if (off + r.tr_len > len)
                        break;                  /* the rest comes later */
                if (r.tr_type == TR_PROGRESS) {
                        progress[r.tr_cpu] = r.tr_time;
                        has_progress[r.tr_cpu] = 1;
                } else {
                        if (npend == cappend) {
                                cappend = cappend == 0 ? 1024 : cappend * 2;
                                pend = realloc(pend, cappend * sizeof(*pend));
                                if (pend == NULL) {
                                        fprintf(stderr, "%s: out of memory\n",
                                            prog);
                                        exit(1);
                                }
                        }
                        pend[npend].time = r.tr_type == TR_CONFIG ? 0 :
                            r.tr_time;
                        pend[npend].cpu = r.tr_cpu;
                        pend[npend].seq = seqno++;
                        pend[npend].len = r.tr_len;
                        pend[npend].rec = malloc(r.tr_len);
                        if (pend[npend].rec == NULL)
                                exit(1);
                        memcpy(pend[npend].rec, buf + off, r.tr_len);
                        npend++;
                }
                off += r.tr_len;
        }
        *used = off;
        merge_progress();
        return 0;
}

/* --- Reports at the end. --- */

static void
summaries(void)
{
        drain(UINT64_MAX);
        for (int i = 0; i < nthr; i++)
                flush_entry(&thr[i]);
        if (opt_S >= 1 && nsums > 0) {
                qsort(sums, (size_t)nsums, sizeof(sums[0]), sum_cmp);
                fprintf(rep, "\nSystem call summary\n");
                fprintf(rep, "%-20s %8s %12s %12s\n", "name", "count",
                    "total (ms)", "avg (ms)");
                for (int i = 0; i < nsums; i++)
                        fprintf(rep, "%-20s %8llu %12.2f %12.2f\n",
                            sums[i].name, (unsigned long long)sums[i].count,
                            (double)sums[i].ns / 1e6, sums[i].count > 0 ?
                            (double)sums[i].ns / 1e6 / (double)sums[i].count :
                            0.0);
        }
        if (opt_Q >= 1) {
                fprintf(rep, "\nProcessors\n");
                fprintf(rep, "%4s %12s %12s %10s %10s\n", "cpu", "run (ms)",
                    "idle (ms)", "busy (%)", "switches");
                for (int c = 0; c < MAXCPU; c++) {
                        double run, idle;

                        if (!cpus[c].seen)
                                continue;
                        if (cpus[c].idling && t_last >= cpus[c].idle0)
                                cpus[c].idle += t_last - cpus[c].idle0;
                        cpus[c].idling = 0;
                        run = (double)cpus[c].run / 1e6;
                        idle = (double)cpus[c].idle / 1e6;
                        fprintf(rep, "%4d %12.2f %12.2f %10.1f %10llu\n", c,
                            run, idle, run + idle > 0 ?
                            100.0 * run / (run + idle) : 0.0,
                            (unsigned long long)cpus[c].dispatches);
                }
                fprintf(rep, "\nThreads\n");
                fprintf(rep, "%-16s %7s %8s %10s %10s %10s %6s %6s %6s\n",
                    "name(pid.lwp)", "slices", "migrate", "run (ms)",
                    "queue (ms)", "sleep (ms)", "sleep", "preempt",
                    "yield");
                for (int i = 0; i < nthr; i++) {
                        struct thr *th = &thr[i];
                        char id[48];

                        if (!pid_reported(th->pid) || th->slices == 0)
                                continue;
                        if (th->running && t_last >= th->run0)
                                th->run += t_last - th->run0;
                        th->running = 0;
                        snprintf(id, sizeof(id), "%.8s(%d.%d)", th->name,
                            (int)th->pid, (int)th->lwpid);
                        fprintf(rep, "%-16s %7llu %8llu %10.2f %10.2f %10.2f "
                            "%6llu %6llu %6llu\n", id,
                            (unsigned long long)th->slices,
                            (unsigned long long)th->migrations,
                            (double)th->run / 1e6, (double)th->queue / 1e6,
                            (double)th->sleep / 1e6,
                            (unsigned long long)th->reasons[TRW_SLEEP],
                            (unsigned long long)th->reasons[TRW_PREEMPT],
                            (unsigned long long)th->reasons[TRW_YIELD]);
                }
        }
        if (lost_total > 0)
                fprintf(rep, "\n*** %llu events were lost: the figures "
                    "above are incomplete\n", (unsigned long long)lost_total);
        fflush(rep);
}

/* --- Replay. --- */

static int
replay(FILE *in)
{
        struct tr_filehdr h;
        static uint8_t buf[1 << 17];
        size_t have = 0, used;

        if (fread(&h, 1, sizeof(h), in) != sizeof(h) ||
            memcmp(h.th_magic, TR_MAGIC, 8) != 0) {
                fprintf(stderr, "%s: not a Belka trace\n", prog);
                return 1;
        }
        if (h.th_byteorder != TR_BYTEORDER || h.th_version != TR_VERSION ||
            h.th_hdrlen != sizeof(h)) {
                fprintf(stderr, "%s: a trace of another version or byte "
                    "order\n", prog);
                return 1;
        }
        for (;;) {
                size_t n = fread(buf + have, 1, sizeof(buf) - have, in);

                have += n;
                if (feed(buf, have, &used) != 0) {
                        fprintf(stderr, "%s: a malformed record; the rest "
                            "is not read\n", prog);
                        summaries();
                        return 1;
                }
                memmove(buf, buf + used, have - used);
                have -= used;
                if (n == 0)
                        break;
        }
        if (have != 0)
                fprintf(stderr, "%s: the trace ends in a short record\n",
                    prog);
        summaries();
        return have != 0;
}

/* --- Collection. --- */

static volatile sig_atomic_t stop_now;

static void
on_stop(int sig)
{
        (void)sig;
        stop_now = 1;
}

static int
collect(char **argv, int reporting)
{
        struct tr_start st;
        struct tr_filehdr h;
        static uint8_t buf[TR_READMIN];
        FILE *save = NULL;
        pid_t child = 0;
        int fd, gate[2] = { -1, -1 }, status = 0, alive;
        time_t end = opt_t > 0 ? time(NULL) + (time_t)opt_t : 0;
        char go = 'g';

        if ((fd = open("/dev/trace", O_RDWR)) < 0) {
                fprintf(stderr, "%s: /dev/trace: %s\n", prog, strerror(errno));
                return 1;
        }
        memset(&st, 0, sizeof(st));
        st.ts_classes = (opt_s ? TRC_SYSCALL | TRC_SIGNAL : 0) |
            (opt_r ? TRC_SCHED : 0) | (opt_k ? TRC_DISK : 0) | TRC_PROC;
        st.ts_flags = argv[0] == NULL && ncap == 0 ? TRS_ALL : 0;
        st.ts_datalimit = (uint32_t)(opt_alim > opt_blim ? opt_alim :
            opt_blim);
        if (ioctl(fd, TRIOC_START, &st) != 0) {
                fprintf(stderr, "%s: cannot start tracing: %s\n", prog,
                    strerror(errno));
                return 1;
        }
        if (opt_O != NULL) {
                if ((save = fopen(opt_O, "w")) == NULL) {
                        fprintf(stderr, "%s: %s: %s\n", prog, opt_O,
                            strerror(errno));
                        return 1;
                }
                memset(&h, 0, sizeof(h));
                memcpy(h.th_magic, TR_MAGIC, 8);
                h.th_version = TR_VERSION;
                h.th_byteorder = TR_BYTEORDER;
                h.th_hdrlen = sizeof(h);
                h.th_classes = st.ts_classes;
                h.th_clock_hz = 1000000000;
                h.th_ncpus = (uint32_t)sysconf(_SC_NPROCESSORS_ONLN);
                snprintf(h.th_abi, sizeof(h.th_abi), "belka-amd64");
                fwrite(&h, 1, sizeof(h), save);
        }
        for (int i = 0; i < ncap; i++) {
                struct tr_target tt = { cap_pids[i], opt_i ? TRT_INHERIT : 0 };

                if (ioctl(fd, TRIOC_TARGET, &tt) != 0) {
                        fprintf(stderr, "%s: pid %d: %s\n", prog,
                            (int)cap_pids[i], strerror(errno));
                        return 1;
                }
        }
        if (argv[0] != NULL) {
                if (pipe(gate) != 0 || (child = fork()) < 0) {
                        perror(prog);
                        return 1;
                }
                if (child == 0) {
                        close(fd);
                        close(gate[1]);
                        if (read(gate[0], &go, 1) != 1)
                                _exit(127);
                        close(gate[0]);
                        execvp(argv[0], argv);
                        fprintf(stderr, "%s: %s: %s\n", prog, argv[0],
                            strerror(errno));
                        _exit(127);
                }
                close(gate[0]);
                {
                        struct tr_target tt = { child,
                            opt_i ? TRT_INHERIT : 0 };

                        if (ioctl(fd, TRIOC_TARGET, &tt) != 0) {
                                fprintf(stderr, "%s: cannot trace the "
                                    "command: %s\n", prog, strerror(errno));
                                kill(child, SIGKILL);
                                return 1;
                        }
                }
                if (nrep > 0)
                        pid_report_add(child);
                (void)write(gate[1], &go, 1);
                close(gate[1]);
        }
        signal(SIGINT, on_stop);
        signal(SIGTERM, on_stop);
        signal(SIGHUP, on_stop);
        alive = 1;
        while (!stop_now) {
                ssize_t n = read(fd, buf, sizeof(buf));
                size_t used;

                if (n < 0) {
                        if (errno == EINTR)
                                continue;
                        fprintf(stderr, "%s: reading: %s\n", prog,
                            strerror(errno));
                        break;
                }
                if (n == 0)
                        break;
                if (save != NULL)
                        fwrite(buf, 1, (size_t)n, save);
                if (reporting && feed(buf, (size_t)n, &used) != 0)
                        fprintf(stderr, "%s: a malformed record from the "
                            "kernel\n", prog);
                if (!alive)
                        break;                  /* that read was the last */
                if (child > 0 && waitpid(child, &status, WNOHANG) == child)
                        alive = 0;              /* one more read, then out */
                if (end != 0 && time(NULL) >= end)
                        break;
                if (child == 0 && ncap > 0) {
                        int left = 0;

                        /* Gone: its exit read, or no such process. */
                        for (int i = 0; i < ncap; i++)
                                if (!seen_gone(cap_pids[i]) &&
                                    kill(cap_pids[i], 0) == 0)
                                        left++;
                        if (left == 0)
                                alive = 0;
                }
        }
        (void)ioctl(fd, TRIOC_STOP, 0);
        close(fd);
        if (save != NULL)
                fclose(save);
        if (child > 0 && alive)
                (void)waitpid(child, &status, 0);
        if (reporting)
                summaries();
        return 0;
}

static void
usage(void)
{
        fprintf(stderr, "usage: %s [-srkiSQlcduzAB] [-t secs] [-p pid] "
            "[-P pid] [-n call] [-e call]\n"
            "           [-a n] [-b n] [-o file] [-O file] "
            "[command [argument ...]]\n", prog);
        exit(2);
}

static void
add_sel(const char *name, int on)
{
        int n = call_number(name);

        if (n < 0) {
                fprintf(stderr, "%s: %s: no such system call\n", prog, name);
                exit(2);
        }
        if (sel_first_include < 0)
                sel_first_include = on;
        if (nsel < MAXSEL) {
                sel[nsel].on = on;
                sel[nsel].num = n;
                snprintf(sel[nsel].name, sizeof(sel[nsel].name), "%s", name);
                nsel++;
        }
        if (opt_S < 2)
                opt_S = 2;
}

int
main(int argc, char **argv)
{
        int c, trigger_collect, trigger_report;
        const char *repfile = NULL;

        rep = stdout;
        while ((c = getopt(argc, argv, "srkip:P:t:O:o:SQn:N:e:lKcdua:b:ABzD"))
            != -1) {
                switch (c) {
                case 's': opt_s = 1; break;
                case 'r': opt_r = 1; break;
                case 'k': opt_k = 1; break;
                case 'i': opt_i = 1; break;
                case 'p':
                        if (ncap < MAXPIDS)
                                cap_pids[ncap++] = (pid_t)atoi(optarg);
                        pid_report_add((pid_t)atoi(optarg));
                        break;
                case 'P': pid_report_add((pid_t)atoi(optarg)); break;
                case 't': opt_t = (unsigned int)atoi(optarg); break;
                case 'O': opt_O = optarg; break;
                case 'o': repfile = optarg; break;
                case 'S': opt_S++; break;
                case 'Q': opt_Q++; break;
                case 'n':
                case 'N': add_sel(optarg, 1); break;
                case 'e': add_sel(optarg, 0); break;
                case 'l':
                case 'K': opt_l = 1; break;
                case 'c': opt_c = 1; break;
                case 'd': opt_d = 1; break;
                case 'u': opt_u = 1; break;
                case 'a': opt_alim = atoi(optarg); break;
                case 'b': opt_blim = atoi(optarg); break;
                case 'A': opt_binary = 0; break;
                case 'B': opt_binary = 1; break;
                case 'z': opt_z = 1; break;
                case 'D': break;
                default: usage();
                }
        }
        argv += optind;
        if (opt_alim < 0 || opt_blim < 0 || opt_alim > TR_DATAMAX ||
            opt_blim > TR_DATAMAX)
                usage();
        if (repfile != NULL && (rep = fopen(repfile, "w")) == NULL) {
                fprintf(stderr, "%s: %s: %s\n", prog, repfile,
                    strerror(errno));
                return 2;
        }
        trigger_collect = opt_s || opt_r || opt_k || opt_t > 0 ||
            argv[0] != NULL || ncap > 0;
        trigger_report = opt_S > 0 || opt_Q > 0;
        if ((argv[0] != NULL || ncap > 0) && !trigger_report &&
            !opt_s && !opt_r && !opt_k) {
                opt_s = 1;
                opt_S = 2;
                trigger_report = 1;
        }
        if (opt_Q > 0 && trigger_collect)
                opt_r = 1;
        if (opt_S > 0 && trigger_collect)
                opt_s = 1;
        /* A call filter reports calls: when collecting, collect them. */
        if (nsel > 0 && trigger_collect)
                opt_s = 1;
        if (!trigger_collect) {
                if (!trigger_report)
                        usage();
                return replay(stdin);
        }
        if (!trigger_report && opt_O == NULL) {
                fprintf(stderr, "%s: collecting with no report needs -O\n",
                    prog);
                return 2;
        }
        return collect(argv, trigger_report);
}
