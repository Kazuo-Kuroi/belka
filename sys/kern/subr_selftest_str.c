/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-22
 * SPDX-License-Identifier: MIT
 */

/*
 * Self-tests for the STREAMS framework, below the stream head: message
 * routines, queue order and flow control, back-enabling, syncqs (a put
 * to a claimed syncq waits for its holder; procedures never nest), the
 * service threads, and qtimeout. The head is tested from user mode by
 * libctest, through /dev/strloop.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/stream.h>
#include <sys/strsubr.h>
#include <sys/systm.h>

#include <sys/dlether.h>

#include <netinet/ip_var.h>

int selftest_str(void);

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("selftest: %s:%d: %s\n",                 \
                            __FILE__, __LINE__, #expr);                 \
                        failures++;                                     \
                }                                                       \
        } while (0)

static mblk_t *
msg(const char *s, unsigned char type, unsigned char band)
{
        size_t n = strlen(s);
        mblk_t *mp = allocb(n, BPRI_MED);

        if (mp == NULL)
                return NULL;
        memcpy(mp->b_wptr, s, n);
        mp->b_wptr += n;
        mp->b_datap->db_type = type;
        mp->b_band = band;
        return mp;
}

static int freed;

static void
ext_free(void *arg)
{
        *(int *)arg += 1;
}

static void
test_messages(void)
{
        static unsigned char ext[32];
        frtn_t fr = { ext_free, &freed };
        mblk_t *a, *b, *c, *d;

        a = msg("hello", M_PROTO, 0);
        b = msg(", ", M_DATA, 0);
        c = msg("world", M_DATA, 0);
        CHECK(a != NULL && b != NULL && c != NULL);
        if (a == NULL || b == NULL || c == NULL)
                return;
        linkb(a, b);
        linkb(a, c);
        CHECK(msgdsize(a) == 7);
        CHECK(msgsize(a) == 12);

        d = dupmsg(a);
        CHECK(d != NULL && d->b_datap == a->b_datap && a->b_datap->db_ref == 2);
        freemsg(d);
        CHECK(a->b_datap->db_ref == 1);

        d = copymsg(a);
        CHECK(d != NULL && d->b_datap != a->b_datap && msgsize(d) == 12 &&
            DB_TYPE(d) == M_PROTO && memcmp(d->b_cont->b_rptr, ", ", 2) == 0);
        freemsg(d);

        /* The data part: join it; the first block is kept. */
        c = unlinkb(a);
        CHECK(c == b && b->b_cont != NULL && msgdsize(b) == 7);
        freeb(a);
        a = b;
        CHECK(pullupmsg(a, -1) == 1 && MBLKL(a) == 7 && a->b_cont == NULL &&
            memcmp(a->b_rptr, ", world", 7) == 0);
        CHECK(pullupmsg(a, 8) == 0);
        CHECK(adjmsg(a, 2) == 1 && MBLKL(a) == 5);
        CHECK(adjmsg(a, -2) == 1 && MBLKL(a) == 3 &&
            memcmp(a->b_rptr, "wor", 3) == 0);
        CHECK(adjmsg(a, 4) == 0 && adjmsg(a, -4) == 0);
        b = msg("!", M_DATA, 0);
        linkb(a, b);
        CHECK(rmvb(a, b) == a && a->b_cont == NULL);
        CHECK(rmvb(a, b) == (mblk_t *)-1);
        freeb(b);
        freemsg(a);

        freed = 0;
        a = esballoc(ext, sizeof(ext), BPRI_MED, &fr);
        CHECK(a != NULL && a->b_rptr == ext && MBLKSIZE(a) == sizeof(ext));
        if (a != NULL) {
                b = dupb(a);
                freeb(a);
                CHECK(freed == 0);
                freeb(b);
                CHECK(freed == 1);
        }
}

static void
test_pullup_prefix(void)
{
        mblk_t *first = msg("abcd", M_DATA, 0);
        mblk_t *second = msg("efgh", M_DATA, 0);
        mblk_t *control = msg("!", M_PROTO, 0);
        mblk_t *shared;
        dblk_t *original;

        CHECK(first != NULL && second != NULL && control != NULL);
        if (first == NULL || second == NULL || control == NULL) {
                freemsg(first);
                freemsg(second);
                freemsg(control);
                return;
        }
        first->b_cont = second;
        second->b_cont = control;
        original = first->b_datap;
        CHECK(pullupmsg(first, 3) && first->b_datap == original &&
            MBLKL(first) == 4 && first->b_cont == second);
        CHECK(!pullupmsg(first, 9) && first->b_datap == original &&
            first->b_cont == second && second->b_cont == control);

        shared = dupb(first);
        CHECK(shared != NULL);
        if (shared != NULL) {
                CHECK(pullupmsg(first, 3) && first->b_datap != original &&
                    shared->b_datap == original && MBLKL(shared) == 4 &&
                    memcmp(shared->b_rptr, "abcd", 4) == 0);
                freeb(shared);
        }
        CHECK(pullupmsg(first, 6) && MBLKL(first) == 6 &&
            memcmp(first->b_rptr, "abcdef", 6) == 0 &&
            msgdsize(first) == 8 && first->b_cont == second &&
            second->b_cont == control &&
            MBLKL(second) == 2 && memcmp(second->b_rptr, "gh", 2) == 0);
        freemsg(first);
}

/* --- Queues. --- */

static int srv_runs;

static int
count_srv(queue_t *q __unused)
{
        srv_runs++;
        return 0;
}

static struct module_info t_minfo = { 1, "stest", 0, INFPSZ, 100, 20 };
static struct qinit t_qinit = { NULL, count_srv, NULL, NULL, NULL, &t_minfo,
    NULL };

/* The message types, in queue order, as letters; for the checks. */
static void
qorder(queue_t *q, char *buf, size_t len)
{
        size_t i = 0;

        for (mblk_t *mp = q->q_first; mp != NULL && i + 1 < len;
            mp = mp->b_next)
                buf[i++] = (char)*mp->b_rptr;
        buf[i] = 0;
}

static void
test_queue_order(void)
{
        struct syncq *sq = sq_alloc();
        queue_t *rq = allocq(), *q = WR(rq);
        char order[16];
        mblk_t *mp;

        setq(rq, &t_qinit, &t_qinit, sq, NULL);
        noenable(q);
        CHECK(putq(q, msg("a", M_DATA, 0)) == 1);
        CHECK(putq(q, msg("b", M_DATA, 2)) == 1);
        CHECK(putq(q, msg("c", M_DATA, 1)) == 1);
        CHECK(putq(q, msg("d", M_PCPROTO, 0)) == 1);
        CHECK(putq(q, msg("e", M_DATA, 2)) == 1);
        CHECK(putq(q, msg("f", M_PCPROTO, 0)) == 1);
        qorder(q, order, sizeof(order));
        CHECK(strcmp(order, "dfbeca") == 0);
        CHECK(q->q_nband == 2 && qsize(q) == 6);

        mp = getq(q);
        CHECK(mp != NULL && *mp->b_rptr == 'd');
        CHECK(putbq(q, mp) == 1);
        mp = getq(q);
        freemsg(mp);
        mp = getq(q);                   /* f */
        freemsg(mp);
        mp = getq(q);                   /* b, then back ahead of e */
        CHECK(mp != NULL && *mp->b_rptr == 'b');
        CHECK(putbq(q, mp) == 1);
        qorder(q, order, sizeof(order));
        CHECK(strcmp(order, "beca") == 0);

        /* insq keeps the order or refuses. */
        mp = msg("g", M_DATA, 1);
        CHECK(insq(q, q->q_first, mp) == 0);
        CHECK(insq(q, q->q_last, mp) == 1);
        qorder(q, order, sizeof(order));
        CHECK(strcmp(order, "becga") == 0);
        rmvq(q, mp);
        freemsg(mp);

        flushband(q, 2, FLUSHALL);
        qorder(q, order, sizeof(order));
        CHECK(strcmp(order, "ca") == 0);
        CHECK(putq(q, msg("h", M_IOCTL, 0)) == 1);
        flushq(q, FLUSHDATA);
        qorder(q, order, sizeof(order));
        CHECK(strcmp(order, "h") == 0);
        flushq(q, FLUSHALL);
        CHECK(q->q_first == NULL && q->q_count == 0 && getq(q) == NULL);

        sq_enter(sq);
        sq_purge(sq, rq);
        sq_exit(sq);
        freeq(rq);
        sq_rele(sq);
}

/* Wait for the service threads, at most a second. */
static void
await(volatile int *p, int want)
{
        for (int i = 0; i < HZ && *p < want; i++)
                delay(1);
}

static void
test_flow(void)
{
        struct syncq *sq = sq_alloc();
        queue_t *up = allocq(), *down = allocq();
        queue_t *uw = WR(up), *dw = WR(down);
        mblk_t *mp;

        setq(up, &t_qinit, &t_qinit, sq, NULL);
        setq(down, &t_qinit, &t_qinit, sq, NULL);
        uw->q_next = dw;
        dw->q_back = uw;

        srv_runs = 0;
        CHECK(canputnext(uw));
        /* The first put enables the queue; the service threads run it. */
        CHECK(putq(dw, msg("0123456789", M_DATA, 0)) == 1);
        await(&srv_runs, 1);
        CHECK(srv_runs == 1);
        for (int i = 0; i < 9; i++)
                (void)putq(dw, msg("0123456789", M_DATA, 0));
        CHECK((dw->q_flag & QFULL) != 0 && dw->q_count == 100);
        CHECK(!canputnext(uw) && (dw->q_flag & QWANTW) != 0);
        /* Band flow control is separate. */
        CHECK(bcanputnext(uw, 1));

        /* Draining to the low-water mark back-enables the writer. */
        srv_runs = 0;
        for (int i = 0; i < 7; i++)
                freemsg(getq(dw));
        CHECK(srv_runs == 0 && (dw->q_flag & QFULL) == 0);
        mp = getq(dw);                  /* 20 left: at the low-water mark */
        freemsg(mp);
        await(&srv_runs, 1);
        CHECK(srv_runs == 1 && (uw->q_flag & QBACK) != 0);
        CHECK(canputnext(uw));

        flushq(dw, FLUSHALL);
        sq_enter(sq);
        sq_purge(sq, up);
        sq_purge(sq, down);
        sq_exit(sq);
        freeq(up);
        freeq(down);
        sq_rele(sq);
}

/* --- Syncqs. --- */

static char trace[32];
static int ntrace, depth, maxdepth;
static queue_t *partner;

static int
trace_put(queue_t *q, mblk_t *mp)
{
        if (++depth > maxdepth)
                maxdepth = depth;
        if (ntrace < (int)sizeof(trace) - 1)
                trace[ntrace++] = (char)*mp->b_rptr;
        /* Each of 'a' and 'b' sends one more message to the pair. */
        if (*mp->b_rptr == 'a')
                (void)put(OTHERQ(q), msg("c", M_DATA, 0));
        if (*mp->b_rptr == 'b' && partner != NULL)
                (void)put(partner, msg("d", M_DATA, 0));
        freemsg(mp);
        depth--;
        return 0;
}

static struct qinit trace_qinit = { trace_put, NULL, NULL, NULL, NULL,
    &t_minfo, NULL };

static volatile int cb_runs;
static struct syncq *cb_sq;

static void
cb_fn(void *arg)
{
        /* Inside the syncq: it is claimed, by this thread. */
        if (cb_sq->sq_owner == curthread && (cb_sq->sq_flags & SQ_BUSY) != 0)
                cb_runs += (int)(intptr_t)arg;
        else
                cb_runs = -100;
}

static void
test_syncq(void)
{
        struct syncq *sq = sq_alloc(), *sq2 = sq_alloc();
        queue_t *p = allocq(), *p2 = allocq();
        int64_t id;

        setq(p, &trace_qinit, &trace_qinit, sq, NULL);
        setq(p2, &trace_qinit, &trace_qinit, sq2, NULL);

        /* A put into one's own syncq runs after, not inside. */
        ntrace = depth = maxdepth = 0;
        partner = NULL;
        (void)put(p, msg("a", M_DATA, 0));
        trace[ntrace] = 0;
        CHECK(strcmp(trace, "ac") == 0 && maxdepth == 1);

        /* A put to a claimed syncq waits for its holder to let go. */
        ntrace = 0;
        sq_enter(sq);
        (void)put(p, msg("x", M_DATA, 0));
        (void)put(WR(p), msg("y", M_DATA, 0));
        CHECK(ntrace == 0);
        sq_exit(sq);
        trace[ntrace] = 0;
        CHECK(strcmp(trace, "xy") == 0);

        /* Into another, free, syncq it runs at once, nested. */
        ntrace = depth = maxdepth = 0;
        partner = p2;
        (void)put(p, msg("b", M_DATA, 0));
        trace[ntrace] = 0;
        CHECK(strcmp(trace, "bd") == 0 && maxdepth == 2);
        partner = NULL;

        /* qtimeout's function runs in the queue's syncq. */
        cb_sq = sq;
        cb_runs = 0;
        (void)qtimeout(p, cb_fn, (void *)1, 1);
        await(&cb_runs, 1);
        CHECK(cb_runs == 1);
        cb_runs = 0;
        id = qtimeout(p, cb_fn, (void *)10, HZ);
        sq_enter(sq);
        quntimeout(p, id);
        sq_exit(sq);
        delay(HZ + 2);
        CHECK(cb_runs == 0);
        /* One that fires while the syncq is held waits, then is dropped. */
        sq_enter(sq);
        (void)qtimeout(p, cb_fn, (void *)100, 1);
        delay(3);
        CHECK(cb_runs == 0 && sq->sq_cbhead != NULL);
        sq_purge(sq, p);
        CHECK(sq->sq_cbhead == NULL);
        sq_exit(sq);
        CHECK(cb_runs == 0);

        sq_enter(sq2);
        sq_purge(sq2, p2);
        sq_exit(sq2);
        freeq(p);
        freeq(p2);
        sq_rele(sq);
        sq_rele(sq2);
}

/* Reference checksum over bytes, independent of native word loads. */
static uint16_t
checksum_reference(const uint8_t *data, size_t len, uint32_t seed)
{
        for (size_t i = 0; i < len; i++)
                seed += (uint32_t)data[i] << ((i & 1) == 0 ? 8 : 0);
        while (seed > 0xffff)
                seed = (seed >> 16) + (seed & 0xffff);
        return (uint16_t)~seed;
}

static void
test_chain_checksum(void)
{
        uint8_t data[99];
        mblk_t *first = allocb(sizeof(data), BPRI_MED);
        mblk_t *second = allocb(sizeof(data) + 1, BPRI_MED);
        const uint32_t seed = 0x13579;

        CHECK(first != NULL && second != NULL);
        if (first == NULL || second == NULL) {
                if (first != NULL)
                        freeb(first);
                if (second != NULL)
                        freeb(second);
                return;
        }
        first->b_cont = second;
        second->b_rptr++;       /* Exercise native loads at odd addresses. */
        for (int pattern = 0; pattern < 2; pattern++) {
                for (size_t i = 0; i < sizeof(data); i++)
                        data[i] = pattern ? 0xff : (uint8_t)(37 * i + 13);
                CHECK(in_cksum_buf(data, sizeof(data)) ==
                    checksum_reference(data, sizeof(data), 0));
                for (size_t split = 0; split <= sizeof(data); split++) {
                        memcpy(first->b_rptr, data, split);
                        first->b_wptr = first->b_rptr + split;
                        memcpy(second->b_rptr, data + split,
                            sizeof(data) - split);
                        second->b_wptr = second->b_rptr + sizeof(data) - split;
                        for (size_t off = 0; off < 8; off++) {
                                size_t len = sizeof(data) - off - 1;

                                CHECK(in_fold(in_sum(first, off, len, seed)) ==
                                    checksum_reference(data + off, len, seed));
                        }
                }
        }
        freemsg(first);
}

/*
 * Receive coalescing (dlether_lro), with its deliveries caught: which
 * frames merge, what the merged headers say, and that the data comes
 * up whole and in order.
 */
#define LT_FRAMES       60
#define LT_FRAMESZ      1600
#define LT_MSS          1448

static uint8_t lt_frames[LT_FRAMES][LT_FRAMESZ];
static struct lt_got {
        int             n;              /* pieces */
        size_t          len;
        unsigned int    offload, mss;
        uint8_t         hdr[80];
        uint32_t        firstdata;      /* the first data word */
        int             inorder;        /* data words follow on */
} lt_got[LT_FRAMES];
static int lt_ngot;

static uint32_t
lt_get32(const uint8_t *p)
{
        return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
            (uint32_t)p[2] << 8 | p[3];
}

static void
lt_put32(uint8_t *p, uint32_t v)
{
        p[0] = (uint8_t)(v >> 24);
        p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
}

/* Data bytes carry their sequence number, a word at a time. */
static void
lt_deliver(struct dlether *de __unused, const struct dlether_seg *segs,
    int n, size_t len, unsigned int offload, unsigned int mss)
{
        struct lt_got *g = &lt_got[lt_ngot++];
        size_t hl = segs[0].dg_len < sizeof(g->hdr) ? segs[0].dg_len :
            sizeof(g->hdr), skip;
        const uint8_t *ip = segs[0].dg_buf + ETHER_HDRLEN;
        size_t iphl = (ip[0] >> 4) == 4 ? 20 : 40;
        uint32_t want;

        g->n = n;
        g->len = len;
        g->offload = offload;
        g->mss = mss;
        memcpy(g->hdr, segs[0].dg_buf, hl);
        skip = ETHER_HDRLEN + iphl + (size_t)(ip[iphl + 12] >> 4) * 4;
        g->inorder = 1;
        g->firstdata = segs[0].dg_len > skip ?
            lt_get32(segs[0].dg_buf + skip) : 0;
        want = g->firstdata;
        for (int i = 0; i < n; i++) {
                const uint8_t *p = segs[i].dg_buf + (i == 0 ? skip : 0);
                size_t m = segs[i].dg_len - (i == 0 ? skip : 0);

                for (size_t o = 0; o + 4 <= m; o += 4, want += 4)
                        if (lt_get32(p + o) != want)
                                g->inorder = 0;
        }
}

/*
 * Frame k: a TCP segment from 10.0.0.2:5001 to 10.0.0.1:40000 (or the
 * IPv6 pair), sequence seq, dlen data bytes, the given flags, and 12
 * bytes of timestamp option.
 */
static size_t
lt_frame(int k, int v6, uint32_t seq, size_t dlen, uint8_t flags,
    uint32_t ack)
{
        uint8_t *f = lt_frames[k], *ip = f + ETHER_HDRLEN, *th;
        size_t iphl = v6 ? 40 : 20, thl = 32, iplen = iphl + thl + dlen;

        memset(f, 0, LT_FRAMESZ);
        memcpy(f, "\x52\x54\x00\x00\x00\x01\x52\x54\x00\x00\x00\x02",
            12);
        f[12] = v6 ? 0x86 : 0x08;
        f[13] = v6 ? 0xdd : 0x00;
        if (v6) {
                ip[0] = 0x60;
                ip[4] = (uint8_t)((iplen - 40) >> 8);
                ip[5] = (uint8_t)(iplen - 40);
                ip[6] = 6;
                ip[7] = 64;
                ip[8] = 0xfd;
                ip[23] = 2;
                ip[24] = 0xfd;
                ip[39] = 1;
        } else {
                ip[0] = 0x45;
                ip[2] = (uint8_t)(iplen >> 8);
                ip[3] = (uint8_t)iplen;
                ip[4] = (uint8_t)k;             /* IDs differ */
                ip[6] = 0x40;                   /* DF */
                ip[8] = 64;
                ip[9] = 6;
                lt_put32(ip + 12, 0x0a000002);
                lt_put32(ip + 16, 0x0a000001);
        }
        th = ip + iphl;
        th[0] = 5001 >> 8;
        th[1] = 5001 & 0xff;
        th[2] = 40000 >> 8;
        th[3] = 40000 & 0xff;
        lt_put32(th + 4, seq);
        lt_put32(th + 8, ack);
        th[12] = (uint8_t)(thl / 4 << 4);
        th[13] = flags;
        th[14] = (uint8_t)(k + 1);              /* the window, per frame */
        th[20] = 1;
        th[21] = 1;
        th[22] = 8;
        th[23] = 10;
        lt_put32(th + 24, 1000);
        for (size_t o = 0; o + 4 <= dlen; o += 4)
                lt_put32(th + thl + o, seq + (uint32_t)o);
        return ETHER_HDRLEN + iplen;
}

/* Frame k's TCP checksum, filled in (IPv4). */
static void
lt_tcpsum(int k, size_t len)
{
        uint8_t *ip = lt_frames[k] + ETHER_HDRLEN, *th = ip + 20;
        size_t tlen = len - ETHER_HDRLEN - 20;
        uint32_t sum = 6 + (uint32_t)tlen;

        th[16] = th[17] = 0;
        for (int i = 12; i < 20; i += 2)
                sum += (uint32_t)(ip[i] << 8 | ip[i + 1]);
        for (size_t i = 0; i + 1 < tlen; i += 2)
                sum += (uint32_t)(th[i] << 8 | th[i + 1]);
        while (sum > 0xffff)
                sum = (sum & 0xffff) + (sum >> 16);
        sum = ~sum & 0xffff;
        th[16] = (uint8_t)(sum >> 8);
        th[17] = (uint8_t)sum;
}

static int
lt_ipsum_ok(const uint8_t *ip)
{
        uint32_t sum = 0;

        for (int i = 0; i < 20; i += 2)
                sum += (uint32_t)(ip[i] << 8 | ip[i + 1]);
        while (sum > 0xffff)
                sum = (sum & 0xffff) + (sum >> 16);
        return sum == 0xffff;
}

static void
test_lro(void)
{
        static struct dlether_lro lr;
        uint32_t seq = 1000000;
        size_t len[LT_FRAMES];
        int k;

        memset(&lr, 0, sizeof(lr));
        lr.lr_deliver = lt_deliver;

        /* Ten full segments, the last with PSH: one datagram. */
        lt_ngot = 0;
        for (k = 0; k < 10; k++)
                len[k] = lt_frame(k, 0, seq + (uint32_t)k * LT_MSS, LT_MSS,
                    k == 9 ? 0x18 : 0x10, 77);
        for (k = 0; k < 10; k++)
                dlether_lro_input(NULL, &lr, lt_frames[k], len[k],
                    MSGO_CKVALID);
        CHECK(lt_ngot == 1);
        CHECK(lt_got[0].n == 10);
        CHECK(lt_got[0].len == 66 + 10 * LT_MSS);
        CHECK(lt_got[0].offload == (MSGO_CKVALID | MSGO_TSO));
        CHECK(lt_got[0].mss == LT_MSS);
        CHECK(lt_got[0].inorder && lt_got[0].firstdata == seq);
        CHECK((lt_got[0].hdr[16] << 8 | lt_got[0].hdr[17]) ==
            52 + 10 * LT_MSS);
        CHECK(lt_ipsum_ok(lt_got[0].hdr + ETHER_HDRLEN));
        CHECK(lt_got[0].hdr[47] == 0x18);       /* PSH, from the last */
        CHECK(lt_got[0].hdr[48] == 10);         /* the last's window */

        /* A gap, a changed acknowledgment, and a frame not checked. */
        lt_ngot = 0;
        seq += 10 * LT_MSS;
        len[0] = lt_frame(0, 0, seq, LT_MSS, 0x10, 77);
        len[1] = lt_frame(1, 0, seq + LT_MSS, LT_MSS, 0x10, 77);
        len[2] = lt_frame(2, 0, seq + 3 * LT_MSS, LT_MSS, 0x10, 77);
        len[3] = lt_frame(3, 0, seq + 4 * LT_MSS, LT_MSS, 0x10, 78);
        len[4] = lt_frame(4, 0, seq + 5 * LT_MSS, LT_MSS, 0x10, 78);
        for (k = 0; k < 5; k++)
                dlether_lro_input(NULL, &lr, lt_frames[k], len[k],
                    k == 4 ? 0 : MSGO_CKVALID);
        dlether_lro_flush(NULL, &lr);
        CHECK(lt_ngot == 4);
        CHECK(lt_got[0].n == 2 && lt_got[0].inorder);
        CHECK(lt_got[1].n == 1 && lt_got[1].offload == MSGO_CKVALID &&
            lt_got[1].mss == 0);
        CHECK(lt_got[2].n == 1 && lt_got[2].firstdata == seq + 4 * LT_MSS);
        CHECK(lt_got[3].n == 1 && lt_got[3].offload == 0);

        /* A short segment ends a run; a SYN is never merged. */
        lt_ngot = 0;
        seq += 6 * LT_MSS;
        len[0] = lt_frame(0, 0, seq, LT_MSS, 0x10, 77);
        len[1] = lt_frame(1, 0, seq + LT_MSS, 100, 0x10, 77);
        len[2] = lt_frame(2, 0, seq + LT_MSS + 100, LT_MSS, 0x12, 77);
        for (k = 0; k < 3; k++)
                dlether_lro_input(NULL, &lr, lt_frames[k], len[k],
                    MSGO_CKVALID);
        dlether_lro_flush(NULL, &lr);
        CHECK(lt_ngot == 2);
        CHECK(lt_got[0].n == 2 && lt_got[0].len == 66 + LT_MSS + 100);
        CHECK(lt_got[1].n == 1 && lt_got[1].offload == MSGO_CKVALID);

        /*
         * Not checked by the device: checked here. Two right ones merge;
         * a wrong one goes up alone, unmarked.
         */
        lt_ngot = 0;
        seq += LT_MSS + 100;
        for (k = 0; k < 3; k++) {
                len[k] = lt_frame(k, 0, seq + (uint32_t)k * LT_MSS, LT_MSS,
                    0x10, 77);
                lt_tcpsum(k, len[k]);
        }
        lt_frames[2][100] ^= 1;
        for (k = 0; k < 3; k++)
                dlether_lro_input(NULL, &lr, lt_frames[k], len[k], 0);
        dlether_lro_flush(NULL, &lr);
        CHECK(lt_ngot == 2);
        CHECK(lt_got[0].n == 2 &&
            lt_got[0].offload == (MSGO_CKVALID | MSGO_TSO));
        CHECK(lt_got[1].n == 1 && lt_got[1].offload == 0);

        /*
         * Left partial by the device (its host's own frames): taken as
         * good. Three merge, and one alone keeps its marking.
         */
        lt_ngot = 0;
        seq += 3 * LT_MSS;
        for (k = 0; k < 4; k++)
                len[k] = lt_frame(k, 0, seq + (uint32_t)k * LT_MSS,
                    k == 3 ? 100 : LT_MSS, 0x10, 77);
        len[4] = lt_frame(4, 0, seq + 3 * LT_MSS + 100, LT_MSS, 0x10, 78);
        for (k = 0; k < 5; k++)
                dlether_lro_input(NULL, &lr, lt_frames[k], len[k],
                    MSGO_CKPART);
        dlether_lro_flush(NULL, &lr);
        CHECK(lt_ngot == 2);
        CHECK(lt_got[0].n == 4 && lt_got[0].inorder &&
            lt_got[0].offload == (MSGO_CKVALID | MSGO_TSO));
        CHECK(lt_got[1].n == 1 && lt_got[1].offload == MSGO_CKPART &&
            lt_got[1].mss == 0);
        seq += 4 * LT_MSS + 100;

        /* Sixty IPv6 segments: 45 (64 KB at most), then 15. */
        lt_ngot = 0;
        for (k = 0; k < LT_FRAMES; k++)
                len[k] = lt_frame(k, 1, seq + (uint32_t)k * LT_MSS, LT_MSS,
                    0x10, 77);
        for (k = 0; k < LT_FRAMES; k++)
                dlether_lro_input(NULL, &lr, lt_frames[k], len[k],
                    MSGO_CKVALID);
        dlether_lro_flush(NULL, &lr);
        CHECK(lt_ngot == 2);
        CHECK(lt_got[0].n == DLETHER_LRO_SEGS && lt_got[0].inorder);
        CHECK(lt_got[0].len - ETHER_HDRLEN <= 65535);
        CHECK((lt_got[0].hdr[18] << 8 | lt_got[0].hdr[19]) ==
            32 + DLETHER_LRO_SEGS * LT_MSS);
        CHECK(lt_got[1].n == LT_FRAMES - DLETHER_LRO_SEGS &&
            lt_got[1].inorder &&
            lt_got[1].firstdata == seq + DLETHER_LRO_SEGS * LT_MSS);
        CHECK(lt_got[1].mss == LT_MSS);
}

int
selftest_str(void)
{
        failures = 0;
        test_messages();
        test_pullup_prefix();
        test_queue_order();
        test_flow();
        test_syncq();
        test_chain_checksum();
        test_lro();
        return failures;
}
