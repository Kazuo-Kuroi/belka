/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * log, the STREAMS log driver (/dev/log and /dev/conslog), as System
 * V has one (<sys/strlog.h>).
 *
 * Every open is a stream of its own. A message written down one is a
 * log_ctl (M_PROTO) and its text (M_DATA), or text alone; it goes to
 * the loggers its flags name: SL_CONSOLE to the console logger
 * (syslogd), SL_ERROR to the error logger, SL_TRACE to the trace
 * logger whose trace_ids match it. Each logger is a stream on /dev/log
 * that registered for its kind with an I_STR ioctl (I_CONSLOG,
 * I_ERRLOG, I_TRCLOG), the superuser only, one stream for each kind;
 * it reads its messages with getmsg, a log_ctl stamped with the time
 * and its kind's sequence number, then the text. Whatever is written
 * to /dev/conslog is a console message, with the priority given or
 * the user's notice.
 *
 * The kernel's own messages reach the console logger too. strlog()
 * from any context puts one in a ring that the loggers' service
 * procedures empty. And what the kernel prints (the message buffer)
 * the console logger takes a line at a time, as kernel notices, ten
 * times a second: from the start of the buffer for the first logger
 * after boot, so the boot's messages are logged, and for a later one
 * from where the last left off.
 *
 * A console message with no console logger is printed on the console,
 * so it is in the message buffer when syslogd comes. A message for a
 * logger whose queue is full is dropped.
 *
 * The driver is one syncq (SQLVL_MODULE): writers queue messages on a
 * logger's read queue directly. log_lock, a spin lock, guards what
 * strlog() and the ioctls share: the loggers, the trace list, the ring.
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/mkdev.h>
#include <sys/param.h>
#include <sys/spinlock.h>
#include <sys/stream.h>
#include <sys/strlog.h>
#include <sys/strsubr.h>
#include <sys/systm.h>
#include <sys/time.h>

#define LK_CONS         0               /* the kinds of logger */
#define LK_ERR          1
#define LK_TRC          2
#define LK_N            3

/* Syslog's priorities, as <syslog.h> numbers them. */
#define LOG_PRI_KERN_NOTICE     ((0 << 3) | 5)
#define LOG_PRI_USER_NOTICE     ((1 << 3) | 5)
#define LOG_PRI_FACMASK         0x03f8

#define LOG_NRING       32              /* strlog() messages kept */
#define LOG_TICK        (HZ / 10)       /* the message buffer's polling */

struct log_str {
        int             ls_kind;        /* LK_*, or -1: not a logger */
        int             ls_conslog;     /* opened as /dev/conslog */
        int64_t         ls_tid;         /* the console logger's qtimeout */
        uint64_t        ls_pos;         /* and its place in the msgbuf */
};

struct log_kmsg {
        struct log_ctl  lk_ctl;
        uint16_t        lk_len;
        char            lk_text[LOGMSGSZ];
};

static int log_open(queue_t *, dev_t *, int, int, struct cred *);
static int log_close(queue_t *, int, struct cred *);
static int log_wput(queue_t *, mblk_t *);
static int log_rsrv(queue_t *);

static struct module_info log_minfo = {
        0x4c47, "log", 0, INFPSZ, 65536, 1024
};
static struct qinit log_rinit = {
        NULL, log_rsrv, log_open, log_close, NULL, &log_minfo, NULL
};
static struct qinit log_winit = {
        log_wput, NULL, NULL, NULL, NULL, &log_minfo, NULL
};
struct streamtab loginfo = { &log_rinit, &log_winit, NULL, NULL };

static struct spinlock log_lock = SPINLOCK_INITIALIZER("strlog");
static queue_t *log_reader[LK_N];       /* each logger's read queue */
static struct trace_ids *log_trc;       /* the trace logger's list */
static size_t log_ntrc;
static struct log_kmsg log_ring[LOG_NRING];
static uint64_t log_rhead;              /* strlog() messages ever */
static uint64_t log_rpos[LK_N];         /* the next each logger takes */
static uint64_t log_drops;

/* Under the syncq only: sequence numbers, the msgbuf's place. */
static int32_t log_seq[LK_N];
static uint64_t log_cons_pos;
static char log_scratch[LOGMSGSZ];

/* Does a trace (mid, sid, level) match the trace logger's list? */
static int
log_traced(const struct log_ctl *lc)
{
        for (size_t i = 0; i < log_ntrc; i++) {
                const struct trace_ids *t = &log_trc[i];

                if ((t->ti_mid == -1 || t->ti_mid == lc->mid) &&
                    (t->ti_sid == -1 || t->ti_sid == lc->sid) &&
                    (t->ti_level == -1 || lc->level <= t->ti_level))
                        return 1;
        }
        return 0;
}

/* The kinds of logger a message's flags send it to; log_lock held. */
static unsigned int
log_kinds(const struct log_ctl *lc)
{
        unsigned int k = 0;

        if ((lc->flags & SL_CONSOLE) != 0 && log_reader[LK_CONS] != NULL)
                k |= 1u << LK_CONS;
        if ((lc->flags & SL_ERROR) != 0 && log_reader[LK_ERR] != NULL)
                k |= 1u << LK_ERR;
        if ((lc->flags & SL_TRACE) != 0 && log_reader[LK_TRC] != NULL &&
            log_traced(lc))
                k |= 1u << LK_TRC;
        return k;
}

static void
log_stamp(struct log_ctl *lc)
{
        struct timespec ts;

        gethrestime(&ts);
        lc->ltime = (int64_t)lbolt;
        lc->ttime = (int64_t)ts.tv_sec;
}

/* A message of ctl and text, for a logger; NULL if no memory. */
static mblk_t *
log_mkmsg(const struct log_ctl *lc, const char *text, size_t len)
{
        mblk_t *cp = allocb(sizeof(*lc), BPRI_MED), *dp;

        if (cp == NULL)
                return NULL;
        if ((dp = allocb(len + 1, BPRI_MED)) == NULL) {
                freeb(cp);
                return NULL;
        }
        DB_TYPE(cp) = M_PROTO;
        memcpy(cp->b_wptr, lc, sizeof(*lc));
        cp->b_wptr += sizeof(*lc);
        memcpy(dp->b_wptr, text, len);
        dp->b_wptr += len;
        *dp->b_wptr = '\0';             /* not counted: for C readers */
        cp->b_cont = dp;
        return cp;
}

/* Up the logger's stream, with its kind's next sequence number. */
static void
log_send(queue_t *q, int kind, mblk_t *mp)
{
        ((struct log_ctl *)mp->b_rptr)->seq_no = ++log_seq[kind];
        (void)putnext(q, mp);
}

/*
 * The kernel's log: a message for the loggers its flags name. Any
 * context; it is formatted into the ring, which the loggers' service
 * procedures empty. 0, or -1 if no logger wants it.
 */
int
strlog(short mid, short sid, char level, unsigned short flags,
    const char *fmt, ...)
{
        struct log_ctl lc = { 0 };
        struct log_kmsg *lk;
        unsigned int kinds;
        va_list ap;
        int n, s;

        lc.mid = mid;
        lc.sid = sid;
        lc.level = level;
        lc.flags = (int16_t)flags;
        lc.pri = LOG_PRI_KERN_NOTICE;
        log_stamp(&lc);
        s = spin_lock(&log_lock);
        if ((kinds = log_kinds(&lc)) == 0) {
                spin_unlock(&log_lock, s);
                return -1;
        }
        lk = &log_ring[log_rhead % LOG_NRING];
        lk->lk_ctl = lc;
        va_start(ap, fmt);
        n = vsnprintf(lk->lk_text, sizeof(lk->lk_text), fmt, ap);
        va_end(ap);
        lk->lk_len = (uint16_t)(n < 0 ? 0 : (size_t)n >= sizeof(lk->lk_text) ?
            sizeof(lk->lk_text) - 1 : (size_t)n);
        log_rhead++;
        for (int k = 0; k < LK_N; k++)
                if ((kinds & (1u << k)) != 0)
                        qenable(log_reader[k]);
        spin_unlock(&log_lock, s);
        return 0;
}

/* The next strlog() message for kind into lk; 0 if none. */
static int
log_ring_take(int kind, struct log_kmsg *lk)
{
        int s = spin_lock(&log_lock), got = 0;

        if (log_rhead - log_rpos[kind] > LOG_NRING) {
                log_drops += log_rhead - log_rpos[kind] - LOG_NRING;
                log_rpos[kind] = log_rhead - LOG_NRING;
        }
        while (log_rpos[kind] < log_rhead) {
                const struct log_kmsg *r =
                    &log_ring[log_rpos[kind]++ % LOG_NRING];
                unsigned int f = (unsigned int)r->lk_ctl.flags;

                /* Each kind takes only what was meant for it. */
                if ((kind == LK_CONS && (f & SL_CONSOLE) == 0) ||
                    (kind == LK_ERR && (f & SL_ERROR) == 0) ||
                    (kind == LK_TRC && ((f & SL_TRACE) == 0 ||
                    !log_traced(&r->lk_ctl))))
                        continue;
                lk->lk_ctl = r->lk_ctl;
                lk->lk_len = r->lk_len;
                memcpy(lk->lk_text, r->lk_text, r->lk_len);
                got = 1;
                break;
        }
        spin_unlock(&log_lock, s);
        return got;
}

/*
 * The next whole line the kernel printed, for the console logger, as a
 * message; NULL if none is complete yet (or no memory). A line longer
 * than a message is cut.
 */
static mblk_t *
log_msgbuf_line(struct log_str *ls)
{
        uint64_t pos = ls->ls_pos;
        size_t n = msgbuf_read(&pos, log_scratch, sizeof(log_scratch)), len;
        struct log_ctl lc = { 0 };
        mblk_t *mp;

        for (len = 0; len < n && log_scratch[len] != '\n'; len++)
                continue;
        if (len == n && n < sizeof(log_scratch))
                return NULL;            /* not ended yet */
        lc.flags = SL_CONSOLE | SL_NOTE;
        lc.pri = LOG_PRI_KERN_NOTICE;
        log_stamp(&lc);
        if ((mp = log_mkmsg(&lc, log_scratch, len)) == NULL)
                return NULL;
        /* Past the line, and its newline if it had one. */
        ls->ls_pos = pos - n + len + (len < n ? 1 : 0);
        return mp;
}

/*
 * A logger's messages up to its reader, while the stream head has
 * room: those writers queued here, then the kernel's.
 */
static int
log_rsrv(queue_t *q)
{
        struct log_str *ls = q->q_ptr;
        static struct log_kmsg lk;
        mblk_t *mp;

        if (ls->ls_kind < 0) {
                flushq(q, FLUSHALL);
                return 0;
        }
        while ((mp = getq(q)) != NULL) {
                if (!canputnext(q)) {
                        (void)putbq(q, mp);
                        return 0;
                }
                log_send(q, ls->ls_kind, mp);
        }
        while (canputnext(q) && log_ring_take(ls->ls_kind, &lk)) {
                if ((mp = log_mkmsg(&lk.lk_ctl, lk.lk_text,
                    lk.lk_len)) != NULL)
                        log_send(q, ls->ls_kind, mp);
        }
        if (ls->ls_kind == LK_CONS) {
                while (canputnext(q) && (mp = log_msgbuf_line(ls)) != NULL)
                        log_send(q, LK_CONS, mp);
                log_cons_pos = ls->ls_pos;
        }
        return 0;
}

/* The console logger's look at the message buffer, ten times a second. */
static void
log_tick(void *arg)
{
        queue_t *q = arg;
        struct log_str *ls = q->q_ptr;

        qenable(q);
        ls->ls_tid = qtimeout(q, log_tick, q, LOG_TICK);
}

static int
log_open(queue_t *q, dev_t *devp, int flag __unused, int sflag,
    struct cred *cr __unused)
{
        struct log_str *ls;

        if (sflag != CLONEOPEN)
                return ENXIO;
        ls = kmem_zalloc(sizeof(*ls), KM_SLEEP);
        ls->ls_kind = -1;
        ls->ls_conslog = major(*devp) == DEV_CONSLOG_MAJOR;
        q->q_ptr = WR(q)->q_ptr = ls;
        return 0;
}

static int
log_close(queue_t *q, int flag __unused, struct cred *cr __unused)
{
        struct log_str *ls = q->q_ptr;
        struct trace_ids *trc = NULL;
        size_t ntrc = 0;
        int s;

        if (ls->ls_kind >= 0) {
                s = spin_lock(&log_lock);
                log_reader[ls->ls_kind] = NULL;
                if (ls->ls_kind == LK_TRC) {
                        trc = log_trc;
                        ntrc = log_ntrc;
                        log_trc = NULL;
                        log_ntrc = 0;
                }
                spin_unlock(&log_lock, s);
                if (ls->ls_kind == LK_CONS) {
                        quntimeout(q, ls->ls_tid);
                        log_cons_pos = ls->ls_pos;
                }
                if (trc != NULL)
                        kmem_free(trc, ntrc * sizeof(*trc));
        }
        flushq(q, FLUSHALL);
        kmem_free(ls, sizeof(*ls));
        q->q_ptr = WR(q)->q_ptr = NULL;
        return 0;
}

/* I_CONSLOG, I_ERRLOG, I_TRCLOG: this stream is that kind's logger. */
static void
log_ioctl(queue_t *q, mblk_t *mp)
{
        struct iocblk *ioc = (struct iocblk *)mp->b_rptr;
        struct log_str *ls = q->q_ptr;
        struct trace_ids *trc = NULL;
        size_t ntrc = 0;
        int kind, s;

        switch (ioc->ioc_cmd) {
        case I_CONSLOG:
                kind = LK_CONS;
                break;
        case I_ERRLOG:
                kind = LK_ERR;
                break;
        case I_TRCLOG:
                kind = LK_TRC;
                break;
        default:
                miocnak(q, mp, 0, EINVAL);
                return;
        }
        if (ioc->ioc_count == TRANSPARENT || ls->ls_conslog ||
            ls->ls_kind >= 0) {
                miocnak(q, mp, 0, EINVAL);
                return;
        }
        if (!CRED_ISROOT(ioc->ioc_cr)) {
                miocnak(q, mp, 0, EPERM);
                return;
        }
        if (kind == LK_TRC) {
                mblk_t *dp = mp->b_cont;

                ntrc = ioc->ioc_count / sizeof(*trc);
                if (ntrc == 0 || dp == NULL ||
                    (dp = msgpullup(dp, -1)) == NULL) {
                        miocnak(q, mp, 0, EINVAL);
                        return;
                }
                trc = kmem_alloc(ntrc * sizeof(*trc), KM_NOSLEEP);
                if (trc == NULL) {
                        freemsg(dp);
                        miocnak(q, mp, 0, ENOSR);
                        return;
                }
                memcpy(trc, dp->b_rptr, ntrc * sizeof(*trc));
                freemsg(dp);
        }
        s = spin_lock(&log_lock);
        if (log_reader[kind] != NULL) {
                spin_unlock(&log_lock, s);
                if (trc != NULL)
                        kmem_free(trc, ntrc * sizeof(*trc));
                miocnak(q, mp, 0, EBUSY);
                return;
        }
        log_reader[kind] = RD(q);
        log_rpos[kind] = log_rhead;     /* the kernel's from now on */
        if (kind == LK_TRC) {
                log_trc = trc;
                log_ntrc = ntrc;
        }
        spin_unlock(&log_lock, s);
        ls->ls_kind = kind;
        if (kind == LK_CONS) {
                ls->ls_pos = log_cons_pos;
                ls->ls_tid = qtimeout(RD(q), log_tick, RD(q), LOG_TICK);
                qenable(RD(q));
        }
        if (mp->b_cont != NULL) {
                freemsg(mp->b_cont);
                mp->b_cont = NULL;
        }
        miocack(q, mp, 0, 0);
}

/* A message written: to the loggers it is for. */
static void
log_write(queue_t *q, mblk_t *mp)
{
        struct log_str *ls = q->q_ptr;
        struct log_ctl lc = { 0 };
        mblk_t *data = mp, *text;
        unsigned int kinds;
        size_t len;
        int s;

        if (DB_TYPE(mp) != M_DATA) {
                if ((size_t)(mp->b_wptr - mp->b_rptr) < sizeof(lc)) {
                        freemsg(mp);
                        return;
                }
                memcpy(&lc, mp->b_rptr, sizeof(lc));
                data = mp->b_cont;
        } else {
                lc.pri = LOG_PRI_USER_NOTICE;
        }
        if (ls->ls_conslog)
                lc.flags = (int16_t)((lc.flags & (SL_FATAL | SL_NOTIFY |
                    SL_WARN | SL_NOTE)) | SL_CONSOLE);
        if ((lc.pri & LOG_PRI_FACMASK) == 0)
                lc.pri |= LOG_PRI_USER_NOTICE & LOG_PRI_FACMASK;
        log_stamp(&lc);

        /* The text, in one block, at most LOGMSGSZ, without its newline. */
        text = data != NULL ? msgpullup(data, -1) : NULL;
        len = text != NULL ? (size_t)(text->b_wptr - text->b_rptr) : 0;
        if (len > LOGMSGSZ - 1)
                len = LOGMSGSZ - 1;
        while (len > 0 && (text->b_rptr[len - 1] == '\n' ||
            text->b_rptr[len - 1] == '\0'))
                len--;

        s = spin_lock(&log_lock);
        kinds = log_kinds(&lc);
        spin_unlock(&log_lock, s);
        if ((lc.flags & SL_CONSOLE) != 0 &&
            (kinds & (1u << LK_CONS)) == 0 && len > 0)
                printf("%.*s\n", (int)len, (const char *)text->b_rptr);
        for (int k = 0; k < LK_N; k++) {
                queue_t *rq = log_reader[k];
                mblk_t *m;

                if ((kinds & (1u << k)) == 0)
                        continue;
                if (!canput(rq) || (m = log_mkmsg(&lc, len > 0 ?
                    (const char *)text->b_rptr : "", len)) == NULL) {
                        log_drops++;
                        continue;
                }
                (void)putq(rq, m);
        }
        if (text != NULL)
                freemsg(text);
        freemsg(mp);
}

static int
log_wput(queue_t *q, mblk_t *mp)
{
        switch (DB_TYPE(mp)) {
        case M_DATA:
        case M_PROTO:
        case M_PCPROTO:
                log_write(q, mp);
                return 0;
        case M_FLUSH:
                flushq_reply(q, mp);
                return 0;
        case M_IOCTL:
                log_ioctl(q, mp);
                return 0;
        default:
                freemsg(mp);
                return 0;
        }
}
