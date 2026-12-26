/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-23
 * SPDX-License-Identifier: MIT
 */

/*
 * TCP (RFC 9293) over /dev/tcp and /dev/tcp6, STREAMS multiplexing
 * drivers and TPI providers with orderly release (T_COTS_ORD).
 * Each has one lower IP stream for its address family, linked by
 * I_PLINK, which TCP binds to protocol 6; IP fills in the source of a
 * segment sent before it is known, and computes the checksum.
 *
 * A connection's state is a tcb. A stream has at most one: bound,
 * listening or connected. A connection a listener takes is a child of
 * its tcb until T_CONN_RES gives it to the acceptor stream; one whose
 * stream has closed is an orphan, which finishes closing by itself.
 * Each family has its own module syncq (SQLVL_MODULE), including its
 * 100 ms timer on the lower stream.
 *
 * Options come by T_OPTMGMT_REQ: a stream's, kept in its tcp_up until
 * it binds, then in its tcb too; a child takes its listener's, and the
 * stream that accepts it takes them from the child.
 *
 * Initial sequence numbers are RFC 6528's: a clock and a keyed hash.
 * Congestion control is RFC 5681's, with fast retransmit and NewReno's
 * fast recovery (RFC 6582); windows are scaled (RFC 7323 2) when both
 * sides offer it. IPv4 segments carry DF and adapt to "fragmentation
 * needed" (RFC 1191). IPv6 segments fit the minimum link MTU.
 * Segments that come
 * out of order are held until the gap fills; ACKs for data in order
 * are delayed (to the second segment, or 200 ms), and small writes wait
 * for what is unacknowledged (Nagle's algorithm) unless TCP_NODELAY.
 * Not yet: timestamps, SACK, and urgent data. See doc/design/
 * decisions.md, "TCP and stream sockets over TPI", "Socket options, and
 * connecting without waiting", and "TCP: sequence numbers, congestion,
 * windows and the path MTU".
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/ipconf.h>
#include <sys/kmem.h>
#include <sys/param.h>
#include <sys/random.h>
#include <sys/siphash.h>
#include <sys/socket.h>
#include <sys/stream.h>
#include <sys/stropts.h>
#include <sys/systm.h>
#include <sys/tihdr.h>
#include <sys/time.h>

#include <net/net_profile.h>

#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_var.h>
#include <netinet/ip6_ext.h>
#include <netinet/ip6_var.h>
#include <netinet/tcp.h>

#define TCP_HLEN        20
#define TCP_MSS         1460    /* what we take: an Ethernet's */
#define TCP_DEFMSS      536     /* what a peer takes without saying */
#define TCP6_MSS        1220    /* fits the IPv6 minimum MTU */
#define TCP_LOMSS       16344   /* over loopback: a 16 KB datagram */
#define TCP_SNDBUF      65536
#define TCP_TSO_MAX     65000   /* data in one TSO segment, at most */
#define TCP_RCVBUF      131072  /* a window past 64 KB needs scaling */
#define TCP_MAXRCVBUF   262144
#define TCP_RCVWSCALE   3       /* ours: 65535 << 3 covers TCP_MAXRCVBUF */
#define TCP_MAXWSCALE   14      /* the most a peer's may be (RFC 7323) */
#define TCP_MINPMTU     296     /* the least path MTU taken (RFC 1191) */
#define TCP_MAXOOO      64      /* segments held out of order, at most */
#define TCP_MINBUF      2048    /* the least SO_SNDBUF and SO_RCVBUF */
#define TCP_MAXSNDBUF   262144
#define TCP_BACKLOG     128
#define TCP_REPLYSZ     64

/* Times, in ticks of TCP's timer, ten a second. */
#define TCP_TICK        (HZ / 10)
#define TCP_RTOINIT     10
#define TCP_RTOMIN      2
#define TCP_RTOMAX      600
#define TCP_DELACK      2       /* an ACK held at most this long */
#define TCP_MAXRXT      12      /* retransmissions before giving up */
#define TCP_MAXSYNRXT   6
#define TCP_2MSL        600     /* TIME_WAIT: twice a 30-second MSL */
#define TCP_FW2ORPHAN   600     /* an orphan's FIN_WAIT_2, at most */
#define TCP_KEEPIDLE_DEF 7200   /* keep-alives: seconds idle before them */
#define TCP_KEEPINTVL_DEF 75    /* seconds between them */
#define TCP_KEEPCNT_DEF 8       /* unanswered before giving up */
#define TCP_KEEPMAX     32767   /* the most seconds for either */

#define TCP_PORT_FIRST  49152
#define TCP_PORT_LAST   65535

#define TH_FIN          0x01
#define TH_SYN          0x02
#define TH_RST          0x04
#define TH_PSH          0x08
#define TH_ACK          0x10

enum {
        TCPS_CLOSED, TCPS_LISTEN, TCPS_SYN_SENT, TCPS_SYN_RCVD,
        TCPS_ESTABLISHED, TCPS_CLOSE_WAIT, TCPS_FIN_WAIT_1, TCPS_CLOSING,
        TCPS_LAST_ACK, TCPS_FIN_WAIT_2, TCPS_TIME_WAIT
};

#define TCPS_SYNCED(s)  ((s) >= TCPS_ESTABLISHED)

#define SEQ_LT(a, b)    ((int32_t)((a) - (b)) < 0)
#define SEQ_LEQ(a, b)   ((int32_t)((a) - (b)) <= 0)
#define SEQ_GT(a, b)    ((int32_t)((a) - (b)) > 0)
#define SEQ_GEQ(a, b)   ((int32_t)((a) - (b)) >= 0)

#define TF_ACKNOW       0x0001  /* send an ACK at the next output */
#define TF_FORCE        0x0002  /* a window probe: one byte past it */
#define TF_DELACK       0x0004  /* an ACK owed, held for a while */
#define TF_ONESEG       0x0008  /* output: one segment, a retransmission */

struct tcb;
struct tcp_stack;

struct tcp_addr {
        union {
                in_addr_t       v4;
                struct in6_addr v6;
        } ta_ip;
        uint32_t                ta_scope;
};

/* A stream's options. */
struct tcp_opt {
        int             to_reuseaddr;
        int             to_keepalive;
        int             to_keepidle;    /* seconds */
        int             to_keepintvl;   /* seconds */
        int             to_keepcnt;
        int             to_linger;      /* SO_LINGER's l_onoff */
        int             to_lingertime;  /* and its l_linger */
        int             to_nodelay;
        uint32_t        to_sndbuf;
        uint32_t        to_rcvbuf;
};

static const struct tcp_opt tcp_defopt = {
        .to_keepidle = TCP_KEEPIDLE_DEF,
        .to_keepintvl = TCP_KEEPINTVL_DEF,
        .to_keepcnt = TCP_KEEPCNT_DEF,
        .to_sndbuf = TCP_SNDBUF,
        .to_rcvbuf = TCP_RCVBUF,
};

/* An upper stream. */
struct tcp_up {
        struct tcp_up   *tu_next;
        queue_t         *tu_rq;
        struct tcp_stack *tu_stack;
        uint32_t        tu_id;          /* the ACCEPTOR_id */
        int             tu_priv;
        struct tcb      *tu_tcb;        /* NULL: unbound */
        struct tcp_opt  tu_opt;
};

struct tcb {
        struct tcb      *tc_next;
        struct tcp_stack *tc_stack;
        struct tcp_up   *tc_up;         /* NULL: a child, or an orphan */
        struct tcb      *tc_listener;   /* a child: whose */
        struct tcb      *tc_children;   /* a listener's, by tc_sibling */
        struct tcb      *tc_sibling;
        int             tc_nchildren;
        int             tc_backlog;
        t_scalar_t      tc_seqno;       /* a child's, for T_CONN_IND */
        int             tc_indicated;   /* T_CONN_IND has gone up */
        int             tc_state;
        int             tc_wasconn;     /* has been used to connect */
        int             tc_flags;
        struct tcp_addr tc_laddr;       /* network order, as the ports */
        struct tcp_addr tc_faddr;
        in_port_t       tc_lport;
        in_port_t       tc_fport;

        uint32_t        tc_iss;
        uint32_t        tc_snd_una;
        uint32_t        tc_snd_nxt;
        uint32_t        tc_snd_max;
        uint32_t        tc_snd_wl1;
        uint32_t        tc_snd_wl2;
        uint32_t        tc_snd_wnd;
        uint32_t        tc_sndbase;     /* the sequence of tc_sndq's first */
        mblk_t          *tc_sndq;       /* unacknowledged and unsent data */
        size_t          tc_sndcc;
        int             tc_fin;         /* our FIN follows the data */
        int             tc_finacked;
        uint32_t        tc_cwnd;
        uint32_t        tc_ssthresh;
        uint32_t        tc_mss;         /* the peer's, or less for the path */
        int             tc_wsok;        /* both sides scale windows */
        uint8_t         tc_snd_wscale;  /* the peer's shift */
        uint8_t         tc_rcv_wscale;  /* ours */
        int             tc_dupacks;     /* duplicate ACKs in a row */
        int             tc_inrecovery;  /* fast recovery (RFC 6582) */
        uint32_t        tc_recover;     /* snd_max when it began */

        uint32_t        tc_irs;
        uint32_t        tc_rcv_nxt;
        uint32_t        tc_rcv_adv;     /* the window's right edge, as sent */
        mblk_t          *tc_rcvq;       /* for the stream, by b_next */
        mblk_t          *tc_rcvtail;
        size_t          tc_rcvcc;       /* the data bytes there */
        struct tcp_ooo  *tc_ooo;        /* out of order, by sequence */
        int             tc_nooo;
        size_t          tc_ooocc;       /* their bytes */
        int             tc_delack;      /* ticks till a held ACK goes */

        int             tc_rexmt;       /* ticks to retransmission; 0 off */
        int             tc_rxtshift;
        int             tc_rto;
        int             tc_rtt;         /* ticks+1 while timing; 0 not */
        uint32_t        tc_rtseq;
        int             tc_rttvalid;
        int             tc_srtt;        /* scaled by 8 */
        int             tc_rttvar;      /* scaled by 4 */
        int             tc_timer2;      /* TIME_WAIT, an orphan's FIN_WAIT_2 */
        int             tc_idle;        /* ticks since a segment came */
        int             tc_kprobes;     /* keep-alives unanswered */
        int             tc_softerr;     /* an ICMP error's, if it times out */
        struct tcp_opt  tc_opt;
#ifdef BELKA_NET_PROFILE
        uint64_t        tc_prof_window_start;
        int             tc_prof_peer_window;
#endif
};

/* A segment that came out of order, held until the gap before it fills. */
struct tcp_ooo {
        struct tcp_ooo  *to_next;
        uint32_t        to_seq;
        size_t          to_len;
        int             to_fin;
        mblk_t          *to_data;       /* NULL if to_len is 0 */
};

/* A segment that has arrived. */
struct tcp_seg {
        struct tcp_stack *ts_stack;
        struct tcp_addr ts_src;
        struct tcp_addr ts_dst;
        in_port_t       ts_sport;
        in_port_t       ts_dport;
        uint32_t        ts_seq;
        uint32_t        ts_ack;
        uint8_t         ts_flags;
        uint32_t        ts_win;
        uint32_t        ts_mss;         /* its option, or 0 */
        int             ts_wscale;      /* its window scale, or -1 */
        size_t          ts_len;         /* data bytes */
};

/* Each family's TCBs, timers and endpoints live in its module syncq. */
struct tcp_stack {
        int             st_family;
        struct tcp_up   *st_ups;
        struct tcb      *st_tcbs;
        queue_t         *st_lower;
        int             st_muxid;
        int64_t         st_timer;
        uint32_t        st_nextid;
        t_scalar_t      st_nextseq;
        uint16_t        st_nextport;
        uint8_t         st_isskey[SIPHASH_KEYLEN];
        int             st_isskeyed;
};

static struct tcp_stack tcp4 = { .st_family = AF_INET, .st_nextid = 1,
    .st_nextseq = 1, .st_nextport = TCP_PORT_FIRST };
static struct tcp_stack tcp6 = { .st_family = AF_INET6, .st_nextid = 1,
    .st_nextseq = 1, .st_nextport = TCP_PORT_FIRST };
static const struct tcp_addr tcp_unspec;

static int tcp_open(queue_t *, dev_t *, int, int, struct cred *);
static int tcp_close(queue_t *, int, struct cred *);
static int tcp_uwput(queue_t *, mblk_t *);
static int tcp_uwsrv(queue_t *);
static int tcp_ursrv(queue_t *);
static int tcp_lrput(queue_t *, mblk_t *);
static int tcp_lwput(queue_t *, mblk_t *);
static void tcp_output(struct tcb *);

static struct module_info tcp_minfo = {
        0x5443, "tcp", 0, INFPSZ, 65536, 16384
};
static struct qinit tcp_urinit = {
        NULL, tcp_ursrv, tcp_open, tcp_close, NULL, &tcp_minfo, NULL
};
static struct qinit tcp_uwinit = {
        tcp_uwput, tcp_uwsrv, NULL, NULL, NULL, &tcp_minfo, NULL
};
static struct qinit tcp_lrinit = {
        tcp_lrput, NULL, NULL, NULL, NULL, &tcp_minfo, NULL
};
static struct qinit tcp_lwinit = {
        tcp_lwput, NULL, NULL, NULL, NULL, &tcp_minfo, NULL
};

struct streamtab tcpinfo = {
        &tcp_urinit, &tcp_uwinit, &tcp_lrinit, &tcp_lwinit
};

static struct module_info tcp6_minfo = {
        0x5436, "tcp6", 0, INFPSZ, 65536, 16384
};
static struct qinit tcp6_urinit = {
        NULL, tcp_ursrv, tcp_open, tcp_close, NULL, &tcp6_minfo, NULL
};
static struct qinit tcp6_uwinit = {
        tcp_uwput, tcp_uwsrv, NULL, NULL, NULL, &tcp6_minfo, NULL
};
static struct qinit tcp6_lrinit = {
        tcp_lrput, NULL, NULL, NULL, NULL, &tcp6_minfo, NULL
};
static struct qinit tcp6_lwinit = {
        tcp_lwput, NULL, NULL, NULL, NULL, &tcp6_minfo, NULL
};
struct streamtab tcp6info = {
        &tcp6_urinit, &tcp6_uwinit, &tcp6_lrinit, &tcp6_lwinit
};

static size_t
tcp_addrsize(const struct tcp_stack *stack)
{
        return stack == &tcp6 ? sizeof(struct sockaddr_in6) :
            sizeof(struct sockaddr_in);
}

static uint32_t
tcp_maxmss(const struct tcp_stack *stack)
{
        return stack == &tcp6 ? TCP6_MSS : TCP_MSS;
}

/*
 * What a connection takes: an Ethernet's segment, or over loopback
 * (127/8, ::1) a 16 KB datagram's, a quarter of the default send buffer
 * so that ACKs still come every second segment.
 */
static uint32_t
tcp_connmss(const struct tcb *tc)
{
        if (tc->tc_stack == &tcp6) {
                const uint8_t *a = tc->tc_faddr.ta_ip.v6.s6_addr;

                for (int i = 0; i < 15; i++)
                        if (a[i] != 0)
                                return TCP6_MSS;
                return a[15] == 1 ? TCP_LOMSS : TCP6_MSS;
        }
        return (ntohl(tc->tc_faddr.ta_ip.v4) >> 24) == 127 ? TCP_LOMSS :
            TCP_MSS;
}

static uint32_t
tcp_defaultmss(const struct tcp_stack *stack)
{
        return stack == &tcp6 ? TCP6_MSS : TCP_DEFMSS;
}

static int
tcp_addr_equal(const struct tcp_stack *stack, const struct tcp_addr *a,
    const struct tcp_addr *b)
{
        if (stack == &tcp4)
                return a->ta_ip.v4 == b->ta_ip.v4;
        return a->ta_scope == b->ta_scope &&
            memcmp(&a->ta_ip.v6, &b->ta_ip.v6, sizeof(a->ta_ip.v6)) == 0;
}

static int
tcp_addr_any(const struct tcp_stack *stack, const struct tcp_addr *addr)
{
        return tcp_addr_equal(stack, addr, &tcp_unspec);
}

static int
tcp_broadcast(const struct tcp_stack *stack, const struct tcp_addr *addr)
{
        return stack == &tcp4 && addr->ta_ip.v4 == INADDR_BROADCAST;
}

/* --- TPI replies and indications. --- */

/* A reply block in mp itself when it can be, as UDP's udp_reply. */
static mblk_t *
tcp_reply(mblk_t *mp, size_t size, unsigned char type)
{
        mblk_t *rp;

        if (mp->b_datap->db_ref == 1 && MBLKSIZE(mp) >= size) {
                if (mp->b_cont != NULL) {
                        freemsg(mp->b_cont);
                        mp->b_cont = NULL;
                }
                rp = mp;
        } else {
                freemsg(mp);
                if ((rp = allocb(size, BPRI_HI)) == NULL)
                        return NULL;
        }
        rp->b_datap->db_type = type;
        rp->b_rptr = rp->b_datap->db_base;
        rp->b_wptr = rp->b_rptr + size;
        memset(rp->b_rptr, 0, size);
        return rp;
}

static void
tcp_errack(queue_t *q, mblk_t *mp, t_scalar_t prim, t_scalar_t tli,
    t_scalar_t unixerr)
{
        struct T_error_ack ea = { T_ERROR_ACK, prim, tli, unixerr };

        if ((mp = tcp_reply(mp, sizeof(ea), M_PCPROTO)) == NULL)
                return;
        memcpy(mp->b_rptr, &ea, sizeof(ea));
        qreply(q, mp);
}

static void
tcp_okack(queue_t *q, mblk_t *mp, t_scalar_t prim)
{
        struct T_ok_ack ok = { T_OK_ACK, prim };

        if ((mp = tcp_reply(mp, sizeof(ok), M_PCPROTO)) == NULL)
                return;
        memcpy(mp->b_rptr, &ok, sizeof(ok));
        qreply(q, mp);
}

static void
tcp_sin(const struct tcp_stack *stack, union inet_sockaddr *sin,
    const struct tcp_addr *addr, in_port_t port)
{
        memset(sin, 0, sizeof(*sin));
        if (stack == &tcp6) {
                sin->sin6.sin6_family = AF_INET6;
                sin->sin6.sin6_port = port;
                sin->sin6.sin6_addr = addr->ta_ip.v6;
                sin->sin6.sin6_scope_id = addr->ta_scope;
        } else {
                sin->sin.sin_family = AF_INET;
                sin->sin.sin_port = port;
                sin->sin.sin_addr.s_addr = addr->ta_ip.v4;
        }
}

/* An M_PROTO block with an optional TPI address after the primitive. */
static mblk_t *
tcp_ind(size_t size, const struct tcp_stack *stack, const struct tcp_addr *addr,
    in_port_t port)
{
        size_t total = size + (addr != NULL ? tcp_addrsize(stack) : 0);
        mblk_t *mp = allocb(total, BPRI_HI);

        if (mp == NULL)
                return NULL;
        DB_TYPE(mp) = M_PROTO;
        memset(mp->b_wptr, 0, total);
        if (addr != NULL) {
                union inet_sockaddr sin;

                tcp_sin(stack, &sin, addr, port);
                memcpy(mp->b_wptr + size, &sin, total - size);
        }
        mp->b_wptr += total;
        return mp;
}

static mblk_t *
tcp_discon_ind(int reason, t_scalar_t seqno)
{
        struct T_discon_ind di = { T_DISCON_IND, reason, seqno };
        mblk_t *mp = tcp_ind(sizeof(di), NULL, NULL, 0);

        if (mp != NULL)
                memcpy(mp->b_rptr, &di, sizeof(di));
        return mp;
}

/* --- Endpoints. --- */

static int
tcp_addr(const struct tcp_stack *stack, const mblk_t *mp, t_scalar_t len,
    t_scalar_t off, struct tcp_addr *addr, in_port_t *port)
{
        union inet_sockaddr sin;
        size_t have = MBLKL(mp), size = tcp_addrsize(stack);
        size_t min = stack == &tcp6 ? size :
            offsetof(struct sockaddr_in, sin_zero);

        memset(&sin, 0, sizeof(sin));
        if (len < (t_scalar_t)min || off < 0 || (size_t)off > have ||
            (size_t)len > have - (size_t)off)
                return TBADADDR;
        memcpy(&sin, mp->b_rptr + off, (size_t)len < size ? (size_t)len : size);
        if (sin.sin.sin_family != stack->st_family)
                return TBADADDR;
        *addr = tcp_unspec;
        if (stack == &tcp6) {
                const struct in6_addr *in6 = &sin.sin6.sin6_addr;
                uint32_t scope = sin.sin6.sin6_scope_id;

                if (in6_v4mapped(in6) || in6->s6_addr[0] == 0xff ||
                    scope > INT32_MAX || in6_linklocal(in6) != (scope != 0))
                        return TBADADDR;
                *port = sin.sin6.sin6_port;
                addr->ta_ip.v6 = *in6;
                addr->ta_scope = scope;
        } else {
                *port = sin.sin.sin_port;
                addr->ta_ip.v4 = sin.sin.sin_addr.s_addr;
        }
        return 0;
}

/*
 * An initial sequence number (RFC 6528): a clock that ticks every 4
 * microseconds, plus a keyed hash (SipHash-2-4, its key random at the
 * first use) of the connection's addresses and ports. Each connection's
 * numbers still rise with time, as RFC 9293 wants, but one connection's
 * tell nothing of another's.
 */
static uint32_t
tcp_newiss(const struct tcb *tc)
{
        struct tcp_stack *stack = tc->tc_stack;
        uint8_t id[44];
        size_t len;

        if (!stack->st_isskeyed) {
                rnd_get(stack->st_isskey, sizeof(stack->st_isskey));
                stack->st_isskeyed = 1;
        }
        if (stack == &tcp4) {
                memcpy(id, &tc->tc_laddr.ta_ip.v4, 4);
                memcpy(id + 4, &tc->tc_faddr.ta_ip.v4, 4);
                len = 8;
        } else {
                memcpy(id, &tc->tc_laddr.ta_ip.v6, 16);
                memcpy(id + 16, &tc->tc_faddr.ta_ip.v6, 16);
                memcpy(id + 32, &tc->tc_laddr.ta_scope, 4);
                memcpy(id + 36, &tc->tc_faddr.ta_scope, 4);
                len = 40;
        }
        memcpy(id + len, &tc->tc_lport, 2);
        memcpy(id + len + 2, &tc->tc_fport, 2);
        return (uint32_t)(gethrtime() / 4000) +
            (uint32_t)siphash24(stack->st_isskey, id, len + 4);
}

static struct tcb *
tcp_newtcb(struct tcp_stack *stack)
{
        struct tcb *tc = kmem_zalloc(sizeof(*tc), KM_NOSLEEP);

        if (tc == NULL)
                return NULL;
        tc->tc_stack = stack;
        tc->tc_rto = TCP_RTOINIT;
        tc->tc_mss = tcp_defaultmss(stack);
        tc->tc_opt = tcp_defopt;
        tc->tc_next = stack->st_tcbs;
        stack->st_tcbs = tc;
        return tc;
}

/* The initial window (RFC 5681 3.1): 4 segments, but no more than
 * 4380 bytes unless that is less than 2 segments. */
static uint32_t
tcp_iw(uint32_t mss)
{
        uint32_t w = 4 * mss, cap = 2 * mss > 4380 ? 2 * mss : 4380;

        return w < cap ? w : cap;
}

/* Fresh sequence state for a connection about to begin. */
static void
tcp_begin(struct tcb *tc)
{
        tc->tc_iss = tcp_newiss(tc);
        tc->tc_snd_una = tc->tc_snd_nxt = tc->tc_snd_max = tc->tc_iss;
        tc->tc_recover = tc->tc_iss;
        tc->tc_dupacks = tc->tc_inrecovery = 0;
        tc->tc_wsok = 0;
        tc->tc_snd_wscale = 0;
        tc->tc_rcv_wscale = TCP_RCVWSCALE;     /* offered; 0 if declined */
        tc->tc_sndbase = tc->tc_iss + 1;
        tc->tc_cwnd = tcp_iw(tc->tc_mss);
        tc->tc_ssthresh = TCP_RCVBUF;
        tc->tc_rto = TCP_RTOINIT;
        tc->tc_rxtshift = 0;
        tc->tc_rttvalid = 0;
        tc->tc_rtt = 0;
        tc->tc_fin = tc->tc_finacked = 0;
        tc->tc_wasconn = 1;
}

static void
tcp_flushq(mblk_t **headp)
{
        mblk_t *mp;

        while ((mp = *headp) != NULL) {
                *headp = mp->b_next;
                mp->b_next = NULL;
                freemsg(mp);
        }
}

/* Forget a connection's data and timers. */
static void
tcp_clear(struct tcb *tc)
{
        if (tc->tc_sndq != NULL)
                freemsg(tc->tc_sndq);
        tc->tc_sndq = NULL;
        tc->tc_sndcc = 0;
        tcp_flushq(&tc->tc_rcvq);
        tc->tc_rcvtail = NULL;
        tc->tc_rcvcc = 0;
        while (tc->tc_ooo != NULL) {
                struct tcp_ooo *o = tc->tc_ooo;

                tc->tc_ooo = o->to_next;
                if (o->to_data != NULL)
                        freemsg(o->to_data);
                kmem_free(o, sizeof(*o));
        }
        tc->tc_nooo = 0;
        tc->tc_ooocc = 0;
        tc->tc_rexmt = tc->tc_timer2 = tc->tc_rtt = tc->tc_delack = 0;
        tc->tc_flags = 0;
        tc->tc_softerr = 0;
}

static void
tcp_unchild(struct tcb *tc)
{
        struct tcb *l = tc->tc_listener, **link;

        if (l == NULL)
                return;
        for (link = &l->tc_children; *link != NULL;
            link = &(*link)->tc_sibling)
                if (*link == tc) {
                        *link = tc->tc_sibling;
                        l->tc_nchildren--;
                        break;
                }
        tc->tc_listener = NULL;
        tc->tc_sibling = NULL;
}

static void
tcp_free(struct tcb *tc)
{
        struct tcb **link;

        for (link = &tc->tc_stack->st_tcbs; *link != NULL; link = &(*link)->tc_next)
                if (*link == tc) {
                        *link = tc->tc_next;
                        break;
                }
        tcp_unchild(tc);
        tcp_clear(tc);
        if (tc->tc_up != NULL)
                tc->tc_up->tu_tcb = NULL;
        kmem_free(tc, sizeof(*tc));
}

/*
 * Whether binding addr:port (network order) would clash: with a
 * listener or a bound socket always, and with a connection, ended or
 * not (in TIME_WAIT, say), unless the binder has SO_REUSEADDR.
 */
static int
tcp_inuse(const struct tcp_stack *stack, const struct tcp_addr *addr,
    in_port_t port, int reuse)
{
        for (struct tcb *tc = stack->st_tcbs; tc != NULL; tc = tc->tc_next) {
                if (tc->tc_lport != port ||
                    (!tcp_addr_any(stack, &tc->tc_laddr) &&
                    !tcp_addr_any(stack, addr) &&
                    !tcp_addr_equal(stack, &tc->tc_laddr, addr)))
                        continue;
                if (tc->tc_state == TCPS_LISTEN ||
                    (tc->tc_state == TCPS_CLOSED && !tc->tc_wasconn) ||
                    !reuse)
                        return 1;
        }
        return 0;
}

static int
tcp_portfree(const struct tcp_stack *stack, in_port_t port)
{
        for (struct tcb *tc = stack->st_tcbs; tc != NULL; tc = tc->tc_next)
                if (tc->tc_lport == port)
                        return 0;
        return 1;
}

static struct tcp_up *
tcp_up_byid(const struct tcp_stack *stack, uint32_t id)
{
        for (struct tcp_up *tu = stack->st_ups; tu != NULL; tu = tu->tu_next)
                if (tu->tu_id == id)
                        return tu;
        return NULL;
}

/* --- Sending. --- */

/* Our window's shift in force: none unless both sides scale. */
static unsigned
tcp_rshift(const struct tcb *tc)
{
        return tc->tc_wsok ? tc->tc_rcv_wscale : 0;
}

static uint32_t
tcp_window(const struct tcb *tc)
{
        size_t buf = tc->tc_opt.to_rcvbuf;
        uint32_t win = tc->tc_rcvcc >= buf ? 0 :
            (uint32_t)(buf - tc->tc_rcvcc);

        /* A smaller SO_RCVBUF takes back no window already offered. */
        if (SEQ_GT(tc->tc_rcv_adv, tc->tc_rcv_nxt) &&
            tc->tc_rcv_adv - tc->tc_rcv_nxt > win)
                win = tc->tc_rcv_adv - tc->tc_rcv_nxt;
        /* No more than the header can say, at our scale. */
        if (win > (uint32_t)65535 << tcp_rshift(tc))
                win = (uint32_t)65535 << tcp_rshift(tc);
        return win;
}

/* The window field to send (unscaled on a SYN, as RFC 7323 says). */
static uint32_t
tcp_winfield(const struct tcb *tc, uint32_t win, int syn)
{
        uint32_t field = syn ? win : win >> tcp_rshift(tc);

        return field > 65535 ? 65535 : field;
}

/* The peer's window in a segment, in bytes. */
static uint32_t
tcp_sndwin(const struct tcb *tc, const struct tcp_seg *sg)
{
        if ((sg->ts_flags & TH_SYN) != 0 || !tc->tc_wsok)
                return sg->ts_win;
        return sg->ts_win << tc->tc_snd_wscale;
}

/*
 * A segment, by way of IP: data (freed) after the header, opt (optlen
 * bytes, a multiple of 4) among its options. With more than mss bytes
 * of data it is marked to be cut into segments of mss (TSO).
 */
static void
tcp_xmit_mss(struct tcp_stack *stack, const struct tcp_addr *src,
    const struct tcp_addr *dst, in_port_t sport, in_port_t dport,
    uint32_t seq, uint32_t ack, uint8_t flags, uint32_t win,
    const uint8_t *opt, size_t optlen, mblk_t *data, uint32_t mss)
{
        size_t hlen = stack == &tcp6 ? IP6_BASELEN : IP_MINHLEN;
        size_t hl = hlen + TCP_HLEN + optlen;
        uint8_t *th;
        mblk_t *hp;

        if (stack->st_lower == NULL || !canputnext(stack->st_lower) ||
            (hp = allocb(hl, BPRI_MED)) == NULL) {
                NP_INC(tcp_tx_resource_drops);
                freemsg(data);          /* retransmission's to mend */
                return;
        }
        NP_INC(tcp_tx_allocs);
        memset(hp->b_wptr, 0, hl);
        th = hp->b_wptr + hlen;
        memcpy(th, &sport, 2);
        memcpy(th + 2, &dport, 2);
        seq = htonl(seq);
        ack = htonl(ack);
        memcpy(th + 4, &seq, 4);
        memcpy(th + 8, &ack, 4);
        th[12] = (uint8_t)(((TCP_HLEN + optlen) / 4) << 4);
        th[13] = flags;
        if (win > 65535)
                win = 65535;
        th[14] = (uint8_t)(win >> 8);
        th[15] = (uint8_t)win;
        if (optlen > 0)
                memcpy(th + TCP_HLEN, opt, optlen);
        hp->b_wptr += hl;
        hp->b_cont = data;
        /* More than a segment: IP or the driver cuts it (TSO). */
        if (mss != 0 && msgdsize(data) > mss) {
                hp->b_offload = MSGO_TSO;
                hp->b_mss = (unsigned short)mss;
        }
        if (stack == &tcp6) {
                uint8_t *ip = hp->b_rptr;
                size_t len = TCP_HLEN + optlen + msgdsize(data);
                struct ip6_datagram info = {
                    .id_scope = dst->ta_scope != 0 ?
                    dst->ta_scope : src->ta_scope,
                    .id_offset = IP6_BASELEN };
                mblk_t *ctl;

                if ((src->ta_scope != 0 && src->ta_scope != info.id_scope) ||
                    (ctl = allocb(sizeof(info), BPRI_MED)) == NULL) {
                        freemsg(hp);
                        return;
                }
                NP_INC(tcp_tx_allocs);
                ip[0] = 0x60;
                ip[4] = len >> 8;
                ip[5] = len & 0xff;
                ip[6] = IPPROTO_TCP;
                memcpy(ip + 8, &src->ta_ip.v6, 16);
                memcpy(ip + 24, &dst->ta_ip.v6, 16);
                DB_TYPE(ctl) = M_CTL;
                memcpy(ctl->b_wptr, &info, sizeof(info));
                ctl->b_wptr += sizeof(info);
                ctl->b_cont = hp;
                hp = ctl;
        } else {
                struct ip *ip = (struct ip *)hp->b_rptr;

                ip->ip_vhl = 0x45;
                ip->ip_p = IPPROTO_TCP;
                ip->ip_off = htons(IP_DF);
                ip->ip_src = src->ta_ip.v4;
                ip->ip_dst = dst->ta_ip.v4;
        }
#ifdef BELKA_NET_PROFILE
        if (net_profile_enabled) {
                if (data != NULL)
                        NP_INC(tcp_tx_data);
                else if (flags == TH_ACK)
                        NP_INC(tcp_tx_ack_only);
        }
#endif
        (void)putnext(stack->st_lower, hp);
}

static void
tcp_xmit(struct tcp_stack *stack, const struct tcp_addr *src,
    const struct tcp_addr *dst, in_port_t sport, in_port_t dport,
    uint32_t seq, uint32_t ack, uint8_t flags, uint32_t win,
    const uint8_t *opt, size_t optlen, mblk_t *data)
{
        tcp_xmit_mss(stack, src, dst, sport, dport, seq, ack, flags, win,
            opt, optlen, data, 0);
}

/*
 * The most data one segment of tc's carries: its MSS, or as TSO, half
 * the send buffer up to TCP_TSO_MAX, in whole segments. Not over
 * loopback, whose segments are large already, nor for a retransmission
 * of one segment.
 */
static uint32_t
tcp_sendseg(const struct tcb *tc)
{
        uint32_t mss = tc->tc_mss, max = tc->tc_opt.to_sndbuf / 2;

        if ((tc->tc_flags & TF_ONESEG) != 0 || mss >= TCP_LOMSS)
                return mss;
        if (max > TCP_TSO_MAX)
                max = TCP_TSO_MAX;
        max -= max % mss;
        return max > mss ? max : mss;
}

/* len bytes of tc's send queue from off, in a new segment payload. */
static mblk_t *
tcp_segment_data(const struct tcb *tc, size_t off, size_t len)
{
        mblk_t *bp = tc->tc_sndq;
        mblk_t *mp;
        size_t done = 0;

        while (bp != NULL && off >= MBLKL(bp)) {
                off -= MBLKL(bp);
                bp = bp->b_cont;
        }
        if (bp == NULL)
                return NULL;
        /*
         * IPv4 changes only the separate header block. Share a single
         * payload block with independent read/write pointers, so ACK
         * trimming and freeing either message cannot affect the other.
         * IPv6 currently pulls up the whole datagram during output.
         */
        if (tc->tc_stack == &tcp4 && len <= MBLKL(bp) - off &&
            (mp = dupb(bp)) != NULL) {
                mp->b_rptr += off;
                mp->b_wptr = mp->b_rptr + len;
                mp->b_band = 0;
                mp->b_flag = 0;
                NP_INC(tcp_tx_allocs);
                return mp;
        }

        mp = allocb(len, BPRI_MED);
        if (mp == NULL)
                return NULL;
        for (; bp != NULL && done < len; bp = bp->b_cont) {
                size_t n = MBLKL(bp) - off;

                if (n > len - done)
                        n = len - done;
                memcpy(mp->b_wptr + done, bp->b_rptr + off, n);
                done += n;
                off = 0;
        }
        mp->b_wptr += done;
        NP_INC(tcp_tx_allocs);
        NP_ADD(tcp_tx_copy_bytes, done);
        return mp;
}

/* A segment of tc's: seq, flags, data; with tc's ACK and window. */
static void
tcp_send(struct tcb *tc, uint32_t seq, uint8_t flags, mblk_t *data)
{
        int syn = (flags & TH_SYN) != 0;
        uint32_t field = tcp_winfield(tc, tcp_window(tc), syn);
        uint32_t win = syn ? field : field << tcp_rshift(tc);
        uint8_t opt[8];
        size_t optlen = 0;

        if (syn) {
                uint32_t mss = tcp_connmss(tc);

                opt[0] = 2;             /* MSS */
                opt[1] = 4;
                opt[2] = (uint8_t)(mss >> 8);
                opt[3] = (uint8_t)mss;
                optlen = 4;
                /* Window scale: offered first, or answering the offer. */
                if (tc->tc_state == TCPS_SYN_SENT || tc->tc_wsok) {
                        opt[4] = 1;     /* NOP */
                        opt[5] = 3;
                        opt[6] = 3;
                        opt[7] = tc->tc_rcv_wscale;
                        optlen = 8;
                }
        }
        if ((flags & TH_ACK) != 0 && win > 0 &&
            SEQ_GT(tc->tc_rcv_nxt + win, tc->tc_rcv_adv))
                tc->tc_rcv_adv = tc->tc_rcv_nxt + win;
        tcp_xmit_mss(tc->tc_stack, &tc->tc_laddr, &tc->tc_faddr, tc->tc_lport,
            tc->tc_fport, seq, (flags & TH_ACK) != 0 ? tc->tc_rcv_nxt : 0, flags, field,
            opt, optlen, data, tc->tc_mss);
        if ((flags & TH_ACK) != 0) {
                /* Whatever ACK was owed, or held, has gone with this. */
                tc->tc_flags &= ~(TF_ACKNOW | TF_DELACK);
                tc->tc_delack = 0;
        }
}

/* Send what tc may: its SYN, data and FIN, or an ACK it owes. */
static void
tcp_output_segments(struct tcb *tc)
{
        if (tc->tc_state == TCPS_SYN_SENT || tc->tc_state == TCPS_SYN_RCVD) {
                if (tc->tc_snd_nxt == tc->tc_iss) {
                        tcp_send(tc, tc->tc_iss, tc->tc_state ==
                            TCPS_SYN_SENT ? TH_SYN : TH_SYN | TH_ACK, NULL);
                        tc->tc_snd_nxt = tc->tc_iss + 1;
                        if (SEQ_GT(tc->tc_snd_nxt, tc->tc_snd_max))
                                tc->tc_snd_max = tc->tc_snd_nxt;
                        if (tc->tc_rtt == 0) {
                                tc->tc_rtt = 1;
                                tc->tc_rtseq = tc->tc_iss;
                        }
                        if (tc->tc_rexmt == 0)
                                tc->tc_rexmt = tc->tc_rto;
                } else if ((tc->tc_flags & TF_ACKNOW) != 0 &&
                    tc->tc_state == TCPS_SYN_RCVD) {
                        /* The peer's SYN again: our SYN-ACK again. */
                        tcp_send(tc, tc->tc_iss, tc->tc_snd_una ==
                            tc->tc_iss ? TH_SYN | TH_ACK : TH_ACK, NULL);
                }
                return;
        }
        if (!TCPS_SYNCED(tc->tc_state))
                return;
        for (;;) {
                uint32_t off = tc->tc_snd_nxt - tc->tc_sndbase;
                uint32_t win = tc->tc_snd_wnd < tc->tc_cwnd ?
                    tc->tc_snd_wnd : tc->tc_cwnd;
                uint32_t flight = tc->tc_snd_nxt - tc->tc_snd_una;
                size_t avail, len;
                uint8_t flags = TH_ACK;
                mblk_t *data = NULL;
                int fin;

                avail = off <= tc->tc_sndcc ? tc->tc_sndcc - off : 0;
                len = win > flight ? win - flight : 0;
                if (len == 0 && avail > 0 && (tc->tc_flags & TF_FORCE) != 0)
                        len = 1;
#ifdef BELKA_NET_PROFILE
                if (net_profile_enabled && len == 0 && avail > 0) {
                        int peer = tc->tc_snd_wnd <= tc->tc_cwnd;

                        if (peer)
                                NP_INC(tcp_peer_window_blocks);
                        else
                                NP_INC(tcp_cwnd_blocks);
                        if (tc->tc_prof_window_start == 0) {
                                tc->tc_prof_window_start = gethrtime();
                                tc->tc_prof_peer_window = peer;
                        }
                }
#endif
                if (len > avail)
                        len = avail;
                /*
                 * Whole segments in one go (TSO); a tail of less than a
                 * segment waits for the next turn, and Nagle's rule.
                 */
                if (len > tcp_sendseg(tc))
                        len = tcp_sendseg(tc);
                if (len > tc->tc_mss)
                        len -= len % tc->tc_mss;
                fin = tc->tc_fin && off <= tc->tc_sndcc &&
                    off + len == tc->tc_sndcc;
                /*
                 * Nagle's algorithm (RFC 896, RFC 1122 4.2.3.4): less than
                 * a segment, and all there is, waits while anything is
                 * unacknowledged, unless TCP_NODELAY or a FIN says not.
                 */
                if (len > 0 && len < tc->tc_mss && len == avail && !fin &&
                    flight > 0 && !tc->tc_opt.to_nodelay &&
                    (tc->tc_flags & (TF_FORCE | TF_ONESEG)) == 0) {
                        NP_INC(tcp_nagle_blocks);
                        len = 0;
                }
                if (len == 0 && !fin) {
                        if ((tc->tc_flags & TF_ACKNOW) != 0)
                                tcp_send(tc, tc->tc_snd_nxt, TH_ACK, NULL);
                        break;
                }
                if (len > 0) {
                        if ((data = tcp_segment_data(tc, off, len)) == NULL) {
                                NP_INC(tcp_tx_resource_drops);
                                break;
                        }
#ifdef BELKA_NET_PROFILE
                        if (net_profile_enabled) {
                                if (SEQ_LT(tc->tc_snd_nxt, tc->tc_snd_max)) {
                                        NP_INC(tcp_retransmit_data);
                                } else if (tc->tc_prof_window_start != 0 &&
                                    (tc->tc_flags & TF_FORCE) == 0) {
                                        uint64_t ns = gethrtime() -
                                            tc->tc_prof_window_start;

                                        if (tc->tc_prof_peer_window)
                                                NP_ADD(tcp_peer_window_wait_ns, ns);
                                        else
                                                NP_ADD(tcp_cwnd_wait_ns, ns);
                                        tc->tc_prof_window_start = 0;
                                }
                        }
#endif
                        flags |= TH_PSH;
                }
                if (fin)
                        flags |= TH_FIN;
                if (tc->tc_rtt == 0) {
                        tc->tc_rtt = 1;
                        tc->tc_rtseq = tc->tc_snd_nxt;
                }
                tcp_send(tc, tc->tc_snd_nxt, flags, data);
                tc->tc_flags &= ~TF_FORCE;
                tc->tc_snd_nxt += (uint32_t)len + (fin ? 1 : 0);
                if (SEQ_GT(tc->tc_snd_nxt, tc->tc_snd_max))
                        tc->tc_snd_max = tc->tc_snd_nxt;
                if (tc->tc_rexmt == 0)
                        tc->tc_rexmt = tc->tc_rto;
                if (fin || (tc->tc_flags & TF_ONESEG) != 0)
                        break;
        }
        /* Data waiting on a closed window: the timer probes it. */
        if (tc->tc_snd_wnd == 0 && tc->tc_rexmt == 0 &&
            tc->tc_snd_nxt - tc->tc_sndbase < tc->tc_sndcc)
                tc->tc_rexmt = tc->tc_rto;
}

static void
tcp_output(struct tcb *tc)
{
        uint64_t start = NP_START(tcp_output);

        tcp_output_segments(tc);
        NP_END(tcp_output, start);
}

/*
 * The first unacknowledged segment again, at once (fast retransmit,
 * and a partial ACK in fast recovery), whatever the windows say: what
 * else is in flight stays so. Not timed (Karn).
 */
static void
tcp_rexmit1(struct tcb *tc)
{
        uint32_t nxt = tc->tc_snd_nxt, cwnd = tc->tc_cwnd;

        tc->tc_snd_nxt = tc->tc_snd_una;
        tc->tc_cwnd = tc->tc_mss;
        tc->tc_flags |= TF_ONESEG;
        tc->tc_rtt = 0;
        tcp_output(tc);
        tc->tc_rtt = 0;
        tc->tc_flags &= ~TF_ONESEG;
        tc->tc_cwnd = cwnd;
        if (SEQ_GT(nxt, tc->tc_snd_nxt))
                tc->tc_snd_nxt = nxt;
}

/* A reset for a segment no connection takes (RFC 9293 3.10.7.1). */
static void
tcp_reset_reply(const struct tcp_seg *sg)
{
        if ((sg->ts_flags & TH_RST) != 0 || tcp_broadcast(sg->ts_stack, &sg->ts_dst))
                return;
        if ((sg->ts_flags & TH_ACK) != 0)
                tcp_xmit(sg->ts_stack, &sg->ts_dst, &sg->ts_src, sg->ts_dport,
                    sg->ts_sport, sg->ts_ack, 0, TH_RST, 0, NULL, 0, NULL);
        else
                tcp_xmit(sg->ts_stack, &sg->ts_dst, &sg->ts_src, sg->ts_dport,
                    sg->ts_sport, 0, sg->ts_seq + (uint32_t)sg->ts_len +
                    ((sg->ts_flags & TH_SYN) != 0) +
                    ((sg->ts_flags & TH_FIN) != 0), TH_RST | TH_ACK, 0, NULL,
                    0, NULL);
}

/* --- To the stream. --- */

static void
tcp_rcvappend(struct tcb *tc, mblk_t *mp)
{
        mp->b_next = NULL;
        if (tc->tc_rcvtail == NULL)
                tc->tc_rcvq = mp;
        else
                tc->tc_rcvtail->b_next = mp;
        tc->tc_rcvtail = mp;
        if (DB_TYPE(mp) == M_DATA)
                tc->tc_rcvcc += msgdsize(mp);
}

/* Pass the stream what it will take, and open the window again. */
static void
tcp_push(struct tcb *tc)
{
        queue_t *rq = tc->tc_up != NULL ? tc->tc_up->tu_rq : NULL;
        mblk_t *mp;
        uint32_t edge;

        if (rq == NULL)
                return;
        while ((mp = tc->tc_rcvq) != NULL && canputnext(rq)) {
                tc->tc_rcvq = mp->b_next;
                if (tc->tc_rcvq == NULL)
                        tc->tc_rcvtail = NULL;
                mp->b_next = NULL;
                if (DB_TYPE(mp) == M_DATA)
                        tc->tc_rcvcc -= msgdsize(mp);
                (void)putnext(rq, mp);
        }
        /* A window update, once it has grown by two segments. */
        edge = tc->tc_rcv_nxt + tcp_window(tc);
        if (TCPS_SYNCED(tc->tc_state) && tc->tc_state != TCPS_TIME_WAIT &&
            SEQ_GEQ(edge, tc->tc_rcv_adv + 2 * tcp_connmss(tc))) {
                tc->tc_flags |= TF_ACKNOW;
                tcp_output(tc);
        }
}

/* Everything to the stream now, flow control or not (it is ending). */
static void
tcp_pushall(struct tcb *tc)
{
        queue_t *rq = tc->tc_up != NULL ? tc->tc_up->tu_rq : NULL;
        mblk_t *mp;

        while ((mp = tc->tc_rcvq) != NULL) {
                tc->tc_rcvq = mp->b_next;
                mp->b_next = NULL;
                if (rq != NULL)
                        (void)putnext(rq, mp);
                else
                        freemsg(mp);
        }
        tc->tc_rcvtail = NULL;
        tc->tc_rcvcc = 0;
}

/*
 * The connection is over, with error (to the stream, a T_DISCON_IND).
 * rst: tell the peer. An attached tcb stays, closed, bound to its port;
 * a child or an orphan is freed.
 */
static void
tcp_drop(struct tcb *tc, int error, int rst)
{
        if (rst && (TCPS_SYNCED(tc->tc_state) ||
            tc->tc_state == TCPS_SYN_RCVD) && tc->tc_state != TCPS_TIME_WAIT)
                tcp_xmit(tc->tc_stack, &tc->tc_laddr, &tc->tc_faddr, tc->tc_lport,
                    tc->tc_fport, tc->tc_snd_nxt, tc->tc_rcv_nxt,
                    TH_RST | TH_ACK, 0, NULL, 0, NULL);
        if (tc->tc_listener != NULL) {
                struct tcb *l = tc->tc_listener;
                mblk_t *mp;

                if (tc->tc_indicated && l->tc_up != NULL &&
                    (mp = tcp_discon_ind(error, tc->tc_seqno)) != NULL)
                        (void)putnext(l->tc_up->tu_rq, mp);
                tcp_free(tc);
                return;
        }
        if (tc->tc_up == NULL) {
                tcp_free(tc);
                return;
        }
        {
                mblk_t *mp = tcp_discon_ind(error, -1);

                if (mp != NULL)
                        tcp_rcvappend(tc, mp);
        }
        tcp_pushall(tc);
        tcp_clear(tc);
        tc->tc_state = TCPS_CLOSED;
}

/* A child is established: tell its listener's stream. 0: it is gone. */
static int
tcp_indicate(struct tcb *tc)
{
        struct tcb *l = tc->tc_listener;
        struct T_conn_ind ci;
        mblk_t *mp;

        if (l->tc_up == NULL || (mp = tcp_ind(sizeof(ci), tc->tc_stack,
            &tc->tc_faddr, tc->tc_fport)) == NULL) {
                tcp_drop(tc, ECONNABORTED, 1);
                return 0;
        }
        memset(&ci, 0, sizeof(ci));
        ci.PRIM_type = T_CONN_IND;
        ci.SRC_length = tcp_addrsize(tc->tc_stack);
        ci.SRC_offset = sizeof(ci);
        ci.SEQ_number = tc->tc_seqno;
        memcpy(mp->b_rptr, &ci, sizeof(ci));
        tc->tc_indicated = 1;
        (void)putnext(l->tc_up->tu_rq, mp);
        return 1;
}

/* An active open is established: T_CONN_CON, ahead of any data. */
static void
tcp_connected(struct tcb *tc)
{
        struct T_conn_con cc;
        mblk_t *mp = tcp_ind(sizeof(cc), tc->tc_stack, &tc->tc_faddr,
            tc->tc_fport);

        if (mp == NULL)
                return;
        memset(&cc, 0, sizeof(cc));
        cc.PRIM_type = T_CONN_CON;
        cc.RES_length = tcp_addrsize(tc->tc_stack);
        cc.RES_offset = sizeof(cc);
        memcpy(mp->b_rptr, &cc, sizeof(cc));
        tcp_rcvappend(tc, mp);
}

/* --- Arriving segments. --- */

/* The round trip just measured (RFC 6298), in ticks. */
static void
tcp_rttupdate(struct tcb *tc)
{
        int m = tc->tc_rtt - 1;

        if (!tc->tc_rttvalid) {
                tc->tc_srtt = m << 3;
                tc->tc_rttvar = m << 1;
                tc->tc_rttvalid = 1;
        } else {
                int delta = m - (tc->tc_srtt >> 3);

                tc->tc_srtt += delta;
                if (delta < 0)
                        delta = -delta;
                tc->tc_rttvar += delta - (tc->tc_rttvar >> 2);
        }
        tc->tc_rto = (tc->tc_srtt >> 3) + tc->tc_rttvar;
        if (tc->tc_rto < TCP_RTOMIN)
                tc->tc_rto = TCP_RTOMIN;
        if (tc->tc_rto > TCP_RTOMAX)
                tc->tc_rto = TCP_RTOMAX;
        tc->tc_rtt = 0;
}

/* Take the first n bytes off tc's send queue. */
static void
tcp_sndtrim(struct tcb *tc, size_t n)
{
        tc->tc_sndcc -= n;
        tc->tc_sndbase += (uint32_t)n;
        while (n > 0 && tc->tc_sndq != NULL) {
                mblk_t *bp = tc->tc_sndq;
                size_t have = MBLKL(bp);

                if (have > n) {
                        bp->b_rptr += n;
                        break;
                }
                n -= have;
                tc->tc_sndq = bp->b_cont;
                freeb(bp);
        }
        while (tc->tc_sndq != NULL && MBLKL(tc->tc_sndq) == 0) {
                mblk_t *bp = tc->tc_sndq;

                tc->tc_sndq = bp->b_cont;
                freeb(bp);
        }
}

/* An acceptable ACK of new data (or of our SYN or FIN). */
static void
tcp_newack(struct tcb *tc, uint32_t ack)
{
        uint32_t acked = ack - tc->tc_snd_una;
        size_t data = 0;

        tc->tc_softerr = 0;             /* the way is open after all */
        tc->tc_dupacks = 0;
        if (tc->tc_rtt != 0 && SEQ_GT(ack, tc->tc_rtseq))
                tcp_rttupdate(tc);
        if (SEQ_GT(ack, tc->tc_sndbase)) {
                size_t n = ack - tc->tc_sndbase;

                if (n > tc->tc_sndcc) {
                        n = tc->tc_sndcc;
                        if (tc->tc_fin)
                                tc->tc_finacked = 1;
                }
                tcp_sndtrim(tc, n);
                data = n;
        }
        tc->tc_snd_una = ack;
        if (SEQ_LT(tc->tc_snd_nxt, ack))
                tc->tc_snd_nxt = ack;
        if (tc->tc_inrecovery && SEQ_LT(ack, tc->tc_recover)) {
                /*
                 * A partial ACK (RFC 6582 3.2): the next hole is lost too.
                 * Resend it; deflate the window by what was acknowledged,
                 * and give back a segment for the one resent.
                 */
                tcp_rexmit1(tc);
                tc->tc_cwnd = tc->tc_cwnd > acked ? tc->tc_cwnd - acked : 0;
                if (acked >= tc->tc_mss)
                        tc->tc_cwnd += tc->tc_mss;
        } else if (tc->tc_inrecovery) {
                /* A full ACK: recovery is over (RFC 6582 3.2, step 3). */
                uint32_t flight = tc->tc_snd_max - tc->tc_snd_una;

                tc->tc_cwnd = flight + tc->tc_mss < tc->tc_ssthresh ?
                    flight + tc->tc_mss : tc->tc_ssthresh;
                tc->tc_inrecovery = 0;
        } else if (data == 0) {
                ;       /* our SYN or FIN alone: no growth (RFC 5681 3.1) */
        } else if (tc->tc_cwnd < tc->tc_ssthresh) {
                tc->tc_cwnd += tc->tc_mss;      /* slow start */
        } else {
                tc->tc_cwnd += tc->tc_mss * tc->tc_mss / tc->tc_cwnd + 1;
        }
        if (tc->tc_cwnd > 4 * TCP_MAXSNDBUF)
                tc->tc_cwnd = 4 * TCP_MAXSNDBUF;
        tc->tc_rxtshift = 0;
        tc->tc_rexmt = tc->tc_snd_una == tc->tc_snd_max ? 0 : tc->tc_rto;
        /* Room for what the stream waits to send. */
        if (tc->tc_up != NULL && WR(tc->tc_up->tu_rq)->q_first != NULL)
                qenable(WR(tc->tc_up->tu_rq));
}

/*
 * A duplicate ACK (RFC 5681 2): the third in a row means a segment was
 * lost, and is resent at once (fast retransmit); recovery (RFC 6582)
 * then lets a segment more out for each further one, as each says one
 * of ours has left the network.
 */
static void
tcp_dupack(struct tcb *tc)
{
        uint32_t flight = tc->tc_snd_max - tc->tc_snd_una;

        if (tc->tc_inrecovery) {
                tc->tc_cwnd += tc->tc_mss;
                return;                 /* tcp_output follows */
        }
        if (++tc->tc_dupacks != 3 || !SEQ_GT(tc->tc_snd_una, tc->tc_recover))
                return;
        tc->tc_ssthresh = flight / 2 > 2 * tc->tc_mss ? flight / 2 :
            2 * tc->tc_mss;
        tc->tc_recover = tc->tc_snd_max;
        tc->tc_inrecovery = 1;
        tcp_rexmit1(tc);
        tc->tc_cwnd = tc->tc_ssthresh + 3 * tc->tc_mss;
}

/* A SYN for a listener: a child, in SYN_RCVD, answering it. */
static void
tcp_listen_input(struct tcb *l, const struct tcp_seg *sg)
{
        struct tcb *tc;

        if ((sg->ts_flags & TH_RST) != 0)
                return;
        if ((sg->ts_flags & TH_ACK) != 0) {
                tcp_reset_reply(sg);
                return;
        }
        if ((sg->ts_flags & TH_SYN) == 0 || tcp_broadcast(sg->ts_stack, &sg->ts_dst) ||
            l->tc_nchildren >= l->tc_backlog ||
            (tc = tcp_newtcb(l->tc_stack)) == NULL)
                return;                 /* the peer will try again */
        tc->tc_opt = l->tc_opt;
        tc->tc_laddr = sg->ts_dst;
        tc->tc_lport = sg->ts_dport;
        tc->tc_faddr = sg->ts_src;
        tc->tc_fport = sg->ts_sport;
        if (sg->ts_mss != 0) {
                uint32_t mss = tcp_connmss(tc);

                tc->tc_mss = sg->ts_mss < mss ? sg->ts_mss : mss;
        }
        tcp_begin(tc);
        if (sg->ts_wscale >= 0) {
                tc->tc_wsok = 1;        /* offered: ours goes back */
                tc->tc_snd_wscale = (uint8_t)sg->ts_wscale;
        } else {
                tc->tc_rcv_wscale = 0;
        }
        tc->tc_state = TCPS_SYN_RCVD;
        tc->tc_irs = sg->ts_seq;
        tc->tc_rcv_nxt = tc->tc_rcv_adv = sg->ts_seq + 1;
        tc->tc_snd_wnd = sg->ts_win;
        tc->tc_snd_wl1 = sg->ts_seq;
        tc->tc_listener = l;
        tc->tc_seqno = tc->tc_stack->st_nextseq;
        tc->tc_stack->st_nextseq = tc->tc_seqno == INT32_MAX ?
            1 : tc->tc_seqno + 1;
        tc->tc_sibling = l->tc_children;
        l->tc_children = tc;
        l->tc_nchildren++;
        tcp_output(tc);
}

static void
tcp_synsent_input(struct tcb *tc, const struct tcp_seg *sg)
{
        int ackok = (sg->ts_flags & TH_ACK) != 0 &&
            SEQ_GT(sg->ts_ack, tc->tc_iss) &&
            SEQ_LEQ(sg->ts_ack, tc->tc_snd_max);

        if ((sg->ts_flags & TH_ACK) != 0 && !ackok) {
                tcp_reset_reply(sg);
                return;
        }
        if ((sg->ts_flags & TH_RST) != 0) {
                if (ackok)
                        tcp_drop(tc, ECONNREFUSED, 0);
                return;
        }
        if ((sg->ts_flags & TH_SYN) == 0)
                return;
        tc->tc_irs = sg->ts_seq;
        tc->tc_rcv_nxt = tc->tc_rcv_adv = sg->ts_seq + 1;
        if (sg->ts_mss != 0) {
                uint32_t mss = tcp_connmss(tc);

                tc->tc_mss = sg->ts_mss < mss ? sg->ts_mss : mss;
        }
        tc->tc_cwnd = tcp_iw(tc->tc_mss);
        /* Our offer of a window scale taken, or not (RFC 7323 2.2). */
        if (sg->ts_wscale >= 0) {
                tc->tc_wsok = 1;
                tc->tc_snd_wscale = (uint8_t)sg->ts_wscale;
        } else {
                tc->tc_wsok = 0;
                tc->tc_rcv_wscale = 0;
        }
        tc->tc_laddr = sg->ts_dst;      /* the source IP chose for us */
        tc->tc_snd_wnd = sg->ts_win;
        tc->tc_snd_wl1 = sg->ts_seq;
        tc->tc_snd_wl2 = sg->ts_ack;
        tc->tc_flags |= TF_ACKNOW;
        if (!ackok) {
                /* Each side's SYN crossed the other's. */
                tc->tc_state = TCPS_SYN_RCVD;
                tc->tc_snd_nxt = tc->tc_iss;
                tc->tc_rexmt = 0;
                tcp_output(tc);
                return;
        }
        tcp_newack(tc, sg->ts_ack);
        tc->tc_state = tc->tc_fin ? TCPS_FIN_WAIT_1 : TCPS_ESTABLISHED;
        tcp_connected(tc);
        tcp_push(tc);
        tcp_output(tc);
}

/* Whether the segment falls in the receive window (RFC 9293 3.10.7.4). */
static int
tcp_acceptable(const struct tcb *tc, const struct tcp_seg *sg)
{
        uint32_t wnd = tcp_window(tc);
        size_t seglen = sg->ts_len + ((sg->ts_flags & TH_SYN) != 0) +
            ((sg->ts_flags & TH_FIN) != 0);
        uint32_t seq = sg->ts_seq, nxt = tc->tc_rcv_nxt;

        if (seglen == 0)
                return wnd == 0 ? seq == nxt :
                    SEQ_GEQ(seq, nxt) && SEQ_LT(seq, nxt + wnd);
        if (wnd == 0)
                return 0;
        return (SEQ_GEQ(seq, nxt) && SEQ_LT(seq, nxt + wnd)) ||
            (SEQ_GEQ(seq + (uint32_t)seglen - 1, nxt) &&
            SEQ_LT(seq + (uint32_t)seglen - 1, nxt + wnd));
}

/* The connection has ended (an attached tcb closes; others go). */
static void
tcp_closed(struct tcb *tc)
{
        if (tc->tc_up == NULL && tc->tc_listener == NULL) {
                tcp_free(tc);
                return;
        }
        tc->tc_rexmt = tc->tc_timer2 = 0;
        tc->tc_state = TCPS_CLOSED;
}

static void
tcp_timewait(struct tcb *tc)
{
        tc->tc_state = TCPS_TIME_WAIT;
        tc->tc_rexmt = 0;
        tc->tc_timer2 = TCP_2MSL;
}

static void
tcp_ordrel_ind(struct tcb *tc)
{
        struct T_ordrel_ind oi = { T_ORDREL_IND };
        mblk_t *mp = tcp_ind(sizeof(oi), NULL, NULL, 0);

        if (mp != NULL) {
                memcpy(mp->b_rptr, &oi, sizeof(oi));
                tcp_rcvappend(tc, mp);
        }
}

/* Whether the connection takes data now (the peer has not finished). */
static int
tcp_takesdata(const struct tcb *tc)
{
        return tc->tc_state == TCPS_ESTABLISHED ||
            tc->tc_state == TCPS_FIN_WAIT_1 || tc->tc_state == TCPS_FIN_WAIT_2;
}

/* len bytes in order, data (freed): to the stream, or for an orphan none. */
static void
tcp_rcvtake(struct tcb *tc, mblk_t *data, size_t len)
{
        tc->tc_rcv_nxt += (uint32_t)len;
        if (data == NULL)
                return;
        if (tc->tc_up != NULL || tc->tc_listener != NULL)
                tcp_rcvappend(tc, data);
        else
                freemsg(data);  /* an orphan has no reader: let it go */
}

/*
 * A segment past rcv_nxt, held in sequence order: up to TCP_MAXOOO of
 * them, and no more of them in all than the window. data is taken.
 */
static void
tcp_ooo_add(struct tcb *tc, uint32_t seq, size_t len, int fin, mblk_t *data)
{
        uint32_t edge = tc->tc_rcv_nxt + tcp_window(tc);
        struct tcp_ooo *o, **link;

        if (len > 0 && SEQ_GT(seq + (uint32_t)len, edge)) {
                size_t over = (seq + (uint32_t)len) - edge;

                if (over >= len)
                        goto drop;
                (void)adjmsg(data, -(ssize_t)over);
                len -= over;
                fin = 0;
        }
        if (tc->tc_nooo >= TCP_MAXOOO || tc->tc_ooocc + len > tcp_window(tc) ||
            (o = kmem_zalloc(sizeof(*o), KM_NOSLEEP)) == NULL)
                goto drop;
        o->to_seq = seq;
        o->to_len = len;
        o->to_fin = fin;
        o->to_data = len > 0 ? data : NULL;
        if (len == 0 && data != NULL)
                freemsg(data);
        for (link = &tc->tc_ooo; *link != NULL &&
            SEQ_LEQ((*link)->to_seq, seq); link = &(*link)->to_next)
                continue;
        o->to_next = *link;
        *link = o;
        tc->tc_nooo++;
        tc->tc_ooocc += len;
        return;
drop:
        if (data != NULL)
                freemsg(data);
}

/*
 * What is held and now in order, after the gap filled, to the stream,
 * its overlap with what came already trimmed. 1 if a held FIN is now
 * in order too.
 */
static int
tcp_ooo_drain(struct tcb *tc)
{
        struct tcp_ooo *o;

        while ((o = tc->tc_ooo) != NULL && SEQ_LEQ(o->to_seq, tc->tc_rcv_nxt)) {
                uint32_t end = o->to_seq + (uint32_t)o->to_len;
                int fin;

                tc->tc_ooo = o->to_next;
                tc->tc_nooo--;
                tc->tc_ooocc -= o->to_len;
                if (SEQ_GT(end, tc->tc_rcv_nxt)) {
                        uint32_t skip = tc->tc_rcv_nxt - o->to_seq;

                        if (skip > 0)
                                (void)adjmsg(o->to_data, (ssize_t)skip);
                        tcp_rcvtake(tc, o->to_data, o->to_len - skip);
                        o->to_data = NULL;
                }
                fin = o->to_fin && end == tc->tc_rcv_nxt;
                if (o->to_data != NULL)
                        freemsg(o->to_data);
                kmem_free(o, sizeof(*o));
                if (fin)
                        return 1;
        }
        return 0;
}

/*
 * An ACK for data in order, held a little (RFC 1122 4.2.3.2, RFC 5681
 * 4.2): sent with the next segment of ours, at the second segment that
 * comes, or after TCP_DELACK ticks, whichever is first.
 */
static void
tcp_delack(struct tcb *tc)
{
        if ((tc->tc_flags & TF_DELACK) != 0) {
                tc->tc_flags |= TF_ACKNOW;
        } else {
                tc->tc_flags |= TF_DELACK;
                tc->tc_delack = TCP_DELACK;
        }
}

/* A segment for a synchronized connection, or one in SYN_RCVD. */
static void
tcp_conn_input(struct tcb *tc, struct tcp_seg *sg, mblk_t *data)
{
        int fin = (sg->ts_flags & TH_FIN) != 0;

        if (!tcp_acceptable(tc, sg)) {
                if ((sg->ts_flags & TH_RST) == 0) {
                        tc->tc_flags |= TF_ACKNOW;
                        tcp_output(tc);
                }
                goto drop;
        }
        if ((sg->ts_flags & TH_RST) != 0) {
                if (tc->tc_state == TCPS_SYN_RCVD && tc->tc_listener == NULL)
                        tcp_drop(tc, ECONNREFUSED, 0);
                else if (tc->tc_state == TCPS_CLOSING ||
                    tc->tc_state == TCPS_LAST_ACK ||
                    tc->tc_state == TCPS_TIME_WAIT)
                        tcp_closed(tc);
                else
                        tcp_drop(tc, ECONNRESET, 0);
                goto drop;
        }
        if ((sg->ts_flags & TH_SYN) != 0) {
                /* A SYN in the window: answer with an ACK (RFC 5961). */
                tc->tc_flags |= TF_ACKNOW;
                tcp_output(tc);
                goto drop;
        }
        if ((sg->ts_flags & TH_ACK) == 0)
                goto drop;

        if (tc->tc_state == TCPS_SYN_RCVD) {
                if (SEQ_LEQ(sg->ts_ack, tc->tc_snd_una) ||
                    SEQ_GT(sg->ts_ack, tc->tc_snd_max)) {
                        tcp_reset_reply(sg);
                        goto drop;
                }
                tc->tc_state = tc->tc_fin ? TCPS_FIN_WAIT_1 :
                    TCPS_ESTABLISHED;
                tc->tc_snd_wnd = tcp_sndwin(tc, sg);
                tc->tc_snd_wl1 = sg->ts_seq;
                tc->tc_snd_wl2 = sg->ts_ack;
                if (tc->tc_listener != NULL) {
                        if (!tcp_indicate(tc))
                                goto drop;      /* and tc with it */
                } else {
                        tcp_connected(tc);
                }
        }
        if (SEQ_GT(sg->ts_ack, tc->tc_snd_max)) {
                tc->tc_flags |= TF_ACKNOW;
                tcp_output(tc);
                goto drop;
        }
        if (SEQ_GT(sg->ts_ack, tc->tc_snd_una))
                tcp_newack(tc, sg->ts_ack);
        else if (sg->ts_ack == tc->tc_snd_una && sg->ts_len == 0 && !fin &&
            tc->tc_snd_max != tc->tc_snd_una &&
            tcp_sndwin(tc, sg) == tc->tc_snd_wnd)
                tcp_dupack(tc);
        if (SEQ_LT(tc->tc_snd_wl1, sg->ts_seq) ||
            (tc->tc_snd_wl1 == sg->ts_seq &&
            SEQ_LEQ(tc->tc_snd_wl2, sg->ts_ack))) {
                tc->tc_snd_wnd = tcp_sndwin(tc, sg);
                tc->tc_snd_wl1 = sg->ts_seq;
                tc->tc_snd_wl2 = sg->ts_ack;
        }
        if (tc->tc_snd_wnd == 0)
                tc->tc_rxtshift = 0;    /* a closed window: still alive */
        if (tc->tc_finacked) {
                switch (tc->tc_state) {
                case TCPS_FIN_WAIT_1:
                        tc->tc_state = TCPS_FIN_WAIT_2;
                        if (tc->tc_up == NULL)
                                tc->tc_timer2 = TCP_FW2ORPHAN;
                        break;
                case TCPS_CLOSING:
                        tcp_timewait(tc);
                        break;
                case TCPS_LAST_ACK:
                        tcp_closed(tc);
                        goto drop;
                case TCPS_TIME_WAIT:
                        tc->tc_timer2 = TCP_2MSL;
                        break;
                }
        }

        /* The data and the FIN, in order only. */
        if (SEQ_LT(sg->ts_seq, tc->tc_rcv_nxt)) {
                uint32_t d = tc->tc_rcv_nxt - sg->ts_seq;

                if (d > sg->ts_len) {
                        fin = 0;        /* even the FIN was had before */
                        d = (uint32_t)sg->ts_len;
                }
                if (d > 0 && data != NULL)
                        (void)adjmsg(data, (ssize_t)d);
                sg->ts_len -= d;
                sg->ts_seq += d;
        }
        if (sg->ts_len > tcp_window(tc)) {
                size_t over = sg->ts_len - tcp_window(tc);

                if (data != NULL)
                        (void)adjmsg(data, -(ssize_t)over);
                sg->ts_len -= over;
                fin = 0;
        }
        if (sg->ts_seq != tc->tc_rcv_nxt) {
                /*
                 * Out of order: held until the gap before it fills, and an
                 * ACK at once says what we want (a duplicate, which tells
                 * the peer of the gap).
                 */
                if (sg->ts_len > 0 || fin) {
                        tc->tc_flags |= TF_ACKNOW;
                        if (tcp_takesdata(tc)) {
                                tcp_ooo_add(tc, sg->ts_seq, sg->ts_len, fin,
                                    data);
                                data = NULL;
                        }
                }
                sg->ts_len = 0;
                fin = 0;
        }
        if (sg->ts_len > 0 && tcp_takesdata(tc)) {
                tcp_rcvtake(tc, data, sg->ts_len);
                data = NULL;
                if (tc->tc_ooo != NULL) {
                        /* A gap filling: what was held follows; ACK now. */
                        if (tcp_ooo_drain(tc))
                                fin = 1;
                        tc->tc_flags |= TF_ACKNOW;
                } else if (sg->ts_len >= 2 * tcp_connmss(tc)) {
                        /* Two segments' worth, merged by the driver. */
                        tc->tc_flags |= TF_ACKNOW;
                } else {
                        tcp_delack(tc);
                }
        }
        if (fin && tc->tc_state != TCPS_SYN_RCVD) {
                tc->tc_rcv_nxt++;
                tc->tc_flags |= TF_ACKNOW;
                switch (tc->tc_state) {
                case TCPS_ESTABLISHED:
                        tc->tc_state = TCPS_CLOSE_WAIT;
                        tcp_ordrel_ind(tc);
                        break;
                case TCPS_FIN_WAIT_1:
                        tcp_ordrel_ind(tc);
                        if (tc->tc_finacked)
                                tcp_timewait(tc);
                        else
                                tc->tc_state = TCPS_CLOSING;
                        break;
                case TCPS_FIN_WAIT_2:
                        tcp_ordrel_ind(tc);
                        tcp_timewait(tc);
                        break;
                case TCPS_TIME_WAIT:
                        tc->tc_timer2 = TCP_2MSL;
                        break;
                default:
                        break;
                }
        }
        tcp_push(tc);
        tcp_output(tc);
drop:
        if (data != NULL)
                freemsg(data);
}

/* A segment from IP, its IP header first. Frees mp. */
static void
tcp_input_segment(mblk_t *mp, struct tcp_stack *stack, size_t hlen,
    uint32_t scope)
{
        struct tcp_seg sg;
        struct tcb *tc, *best = NULL;
        size_t len = msgdsize(mp), off;
        uint8_t *th;
        uint32_t v;

        if (stack == &tcp4) {
                if (!pullupmsg(mp, IP_MINHLEN))
                        goto drop;
                hlen = IP_HLEN((struct ip *)mp->b_rptr);
                if (hlen < IP_MINHLEN)
                        goto drop;
        } else if (hlen < IP6_BASELEN) {
                goto drop;
        }
        if (hlen > len || len - hlen < TCP_HLEN ||
            !pullupmsg(mp, (ssize_t)(hlen + TCP_HLEN)))
                goto drop;
        th = mp->b_rptr + hlen;
        off = (size_t)(th[12] >> 4) * 4;
        if (off < TCP_HLEN || off > len - hlen ||
            (off > TCP_HLEN && !pullupmsg(mp, (ssize_t)(hlen + off))))
                goto drop;
        th = mp->b_rptr + hlen;
        memset(&sg, 0, sizeof(sg));
        sg.ts_stack = stack;
        if (stack == &tcp4) {
                const struct ip *ip = (const struct ip *)mp->b_rptr;

                sg.ts_src.ta_ip.v4 = ip->ip_src;
                sg.ts_dst.ta_ip.v4 = ip->ip_dst;
                if (((mp->b_offload & (MSGO_CKVALID | MSGO_CKPART)) == 0 &&
                    in_fold(in_sum(mp, hlen, len - hlen, in_pseudo(ip->ip_src,
                    ip->ip_dst, IPPROTO_TCP, len - hlen))) != 0) ||
                    ip->ip_dst == INADDR_BROADCAST ||
                    ip->ip_src == INADDR_ANY || ip->ip_src == INADDR_BROADCAST)
                        goto drop;
        } else {
                /* IP6 trimmed the packet and verified its TCP checksum. */
                memcpy(&sg.ts_src.ta_ip.v6, mp->b_rptr + 8, 16);
                memcpy(&sg.ts_dst.ta_ip.v6, mp->b_rptr + 24, 16);
                if (tcp_addr_any(stack, &sg.ts_src) ||
                    sg.ts_src.ta_ip.v6.s6_addr[0] == 0xff ||
                    sg.ts_dst.ta_ip.v6.s6_addr[0] == 0xff)
                        goto drop;
                if (in6_linklocal(&sg.ts_src.ta_ip.v6))
                        sg.ts_src.ta_scope = scope;
                if (in6_linklocal(&sg.ts_dst.ta_ip.v6))
                        sg.ts_dst.ta_scope = scope;
        }
        memcpy(&sg.ts_sport, th, 2);
        memcpy(&sg.ts_dport, th + 2, 2);
        memcpy(&v, th + 4, 4);
        sg.ts_seq = ntohl(v);
        memcpy(&v, th + 8, 4);
        sg.ts_ack = ntohl(v);
        sg.ts_flags = th[13];
        sg.ts_win = (uint32_t)th[14] << 8 | th[15];
        sg.ts_len = len - hlen - off;
#ifdef BELKA_NET_PROFILE
        if (net_profile_enabled) {
                if (sg.ts_len != 0)
                        NP_INC(tcp_rx_data);
                else if (sg.ts_flags == TH_ACK)
                        NP_INC(tcp_rx_ack_only);
        }
#endif
        sg.ts_wscale = -1;
        /* The options: MSS and the window scale, and only on a SYN. */
        if ((sg.ts_flags & TH_SYN) != 0) {
                for (size_t i = TCP_HLEN; i < off;) {
                        uint8_t kind = th[i];

                        if (kind == 0)
                                break;
                        if (kind == 1) {
                                i++;
                                continue;
                        }
                        if (i + 1 >= off || th[i + 1] < 2 ||
                            i + th[i + 1] > off)
                                break;
                        if (kind == 2 && th[i + 1] == 4)
                                sg.ts_mss = (uint32_t)th[i + 2] << 8 |
                                    th[i + 3];
                        if (kind == 3 && th[i + 1] == 3)
                                sg.ts_wscale = th[i + 2] > TCP_MAXWSCALE ?
                                    TCP_MAXWSCALE : th[i + 2];
                        i += th[i + 1];
                }
                if (sg.ts_mss != 0 && sg.ts_mss < 64)
                        sg.ts_mss = 64;
        }
        mp->b_rptr += hlen + off;

        /* The connection; else a listener. */
        for (tc = stack->st_tcbs; tc != NULL; tc = tc->tc_next) {
                if (tc->tc_lport != sg.ts_dport)
                        continue;
                if (tc->tc_state > TCPS_LISTEN &&
                    tc->tc_fport == sg.ts_sport &&
                    tcp_addr_equal(stack, &tc->tc_faddr, &sg.ts_src) &&
                    (tcp_addr_equal(stack, &tc->tc_laddr, &sg.ts_dst) ||
                    tcp_addr_any(stack, &tc->tc_laddr)))
                        break;
                if (tc->tc_state == TCPS_LISTEN &&
                    (tcp_addr_equal(stack, &tc->tc_laddr, &sg.ts_dst) ||
                    (tcp_addr_any(stack, &tc->tc_laddr) && best == NULL)))
                        best = tc;
        }
        if (tc == NULL)
                tc = best;
        if (tc == NULL) {
                tcp_reset_reply(&sg);
                goto drop;
        }
        tc->tc_idle = tc->tc_kprobes = 0;      /* the peer is there */
        switch (tc->tc_state) {
        case TCPS_LISTEN:
                tcp_listen_input(tc, &sg);
                break;
        case TCPS_SYN_SENT:
                tcp_synsent_input(tc, &sg);
                break;
        default:
                if (sg.ts_len == 0) {
                        freemsg(mp);
                        mp = NULL;
                }
                tcp_conn_input(tc, &sg, mp);
                return;
        }
drop:
        if (mp != NULL)
                freemsg(mp);
}

static void
tcp_input(mblk_t *mp, struct tcp_stack *stack, size_t hlen, uint32_t scope)
{
        uint64_t start = NP_START(tcp_input);

        tcp_input_segment(mp, stack, hlen, scope);
        NP_END(tcp_input, start);
}

/* --- The timer. --- */

static void
tcp_timeout(struct tcb *tc)
{
        int limit = TCPS_SYNCED(tc->tc_state) ? TCP_MAXRXT : TCP_MAXSYNRXT;
        uint32_t flight = tc->tc_snd_max - tc->tc_snd_una;

        NP_INC(tcp_rto);
        if (++tc->tc_rxtshift > limit) {
                tcp_drop(tc, tc->tc_softerr != 0 ? tc->tc_softerr :
                    ETIMEDOUT, 1);
                return;
        }
        tc->tc_rto *= 2;
        if (tc->tc_rto > TCP_RTOMAX)
                tc->tc_rto = TCP_RTOMAX;
        tc->tc_ssthresh = flight / 2 > 2 * tc->tc_mss ? flight / 2 :
            2 * tc->tc_mss;
        tc->tc_cwnd = tc->tc_mss;
        tc->tc_snd_nxt = tc->tc_snd_una;
        tc->tc_rtt = 0;                 /* no timing a retransmission */
        tc->tc_inrecovery = 0;          /* a timeout ends recovery */
        tc->tc_dupacks = 0;
        tc->tc_recover = tc->tc_snd_max;
        if (tc->tc_snd_wnd == 0 && TCPS_SYNCED(tc->tc_state))
                tc->tc_flags |= TF_FORCE;
        tcp_output(tc);
}

/*
 * SO_KEEPALIVE: once a connection with nothing in flight has been idle
 * for to_keepidle seconds, a probe every to_keepintvl seconds, a
 * segment just before the window that the peer must answer with an ACK;
 * to_keepcnt of them unanswered, and it is dropped.
 */
static void
tcp_keepalive(struct tcb *tc)
{
        const struct tcp_opt *o = &tc->tc_opt;

        if (!o->to_keepalive || (tc->tc_state != TCPS_ESTABLISHED &&
            tc->tc_state != TCPS_CLOSE_WAIT) ||
            tc->tc_snd_una != tc->tc_snd_max)
                return;
        if (++tc->tc_idle < (o->to_keepidle + tc->tc_kprobes *
            o->to_keepintvl) * 10)
                return;
        if (tc->tc_kprobes >= o->to_keepcnt) {
                tcp_drop(tc, ETIMEDOUT, 1);
                return;
        }
        tc->tc_kprobes++;
        tcp_xmit(tc->tc_stack, &tc->tc_laddr, &tc->tc_faddr, tc->tc_lport,
            tc->tc_fport, tc->tc_snd_una - 1, tc->tc_rcv_nxt, TH_ACK,
            tcp_winfield(tc, tcp_window(tc), 0), NULL, 0, NULL);
}

static void
tcp_tick(void *arg)
{
        struct tcp_stack *stack = arg;
        struct tcb *tc, *next;

        for (tc = stack->st_tcbs; tc != NULL; tc = next) {
                next = tc->tc_next;
                if (tc->tc_rtt != 0)
                        tc->tc_rtt++;
                if (tc->tc_delack != 0 && --tc->tc_delack == 0 &&
                    (tc->tc_flags & TF_DELACK) != 0) {
                        tc->tc_flags |= TF_ACKNOW;     /* held long enough */
                        tcp_output(tc);
                }
                if (tc->tc_rexmt != 0 && --tc->tc_rexmt == 0) {
                        tcp_timeout(tc);
                } else if (tc->tc_timer2 != 0 && --tc->tc_timer2 == 0) {
                        /* TIME_WAIT is over, or an orphan's patience. */
                        tcp_closed(tc);
                } else {
                        tcp_keepalive(tc);
                }
        }
        stack->st_timer = stack->st_lower != NULL ?
            qtimeout(RD(stack->st_lower), tcp_tick, stack, TCP_TICK) : 0;
}

/* --- Requests from the stream. --- */

static int
tcp_tpistate(const struct tcp_up *tu)
{
        const struct tcb *tc = tu->tu_tcb;

        if (tc == NULL)
                return TS_UNBND;
        switch (tc->tc_state) {
        case TCPS_SYN_SENT:
                return TS_WCON_CREQ;
        case TCPS_SYN_RCVD:
        case TCPS_ESTABLISHED:
                return TS_DATA_XFER;
        case TCPS_FIN_WAIT_1:
        case TCPS_FIN_WAIT_2:
                return TS_WIND_ORDREL;
        case TCPS_CLOSE_WAIT:
                return TS_WREQ_ORDREL;
        default:
                return TS_IDLE;
        }
}

static void
tcp_infoack(const struct tcp_up *tu, struct T_info_ack *ia)
{
        memset(ia, 0, sizeof(*ia));
        ia->PRIM_type = T_INFO_ACK;
        ia->TSDU_size = 0;              /* a byte stream */
        ia->ETSDU_size = T_INVALID;
        ia->CDATA_size = T_INVALID;
        ia->DDATA_size = T_INVALID;
        ia->ADDR_size = (t_scalar_t)tcp_addrsize(tu->tu_stack);
        ia->OPT_size = TCP_REPLYSZ;
        ia->TIDU_size = (t_scalar_t)tcp_maxmss(tu->tu_stack);
        ia->SERV_type = T_COTS_ORD;
        ia->CURRENT_state = tcp_tpistate(tu);
        ia->PROVIDER_flag = 0;
}

static void
tcp_bind(queue_t *q, mblk_t *mp)
{
        struct tcp_up *tu = q->q_ptr;
        struct T_bind_req br;
        struct T_bind_ack ba;
        struct tcp_stack *stack = tu->tu_stack;
        struct tcp_addr addr = tcp_unspec;
        in_port_t port = 0;
        union inet_sockaddr sin;
        size_t size = tcp_addrsize(stack);
        struct tcb *tc;
        int error;

        if (MBLKL(mp) < sizeof(br)) {
                tcp_errack(q, mp, T_BIND_REQ, TSYSERR, EINVAL);
                return;
        }
        memcpy(&br, mp->b_rptr, sizeof(br));
        if (tu->tu_tcb != NULL) {
                tcp_errack(q, mp, T_BIND_REQ, TOUTSTATE, 0);
                return;
        }
        if (br.ADDR_length != 0 && (error = tcp_addr(stack, mp,
            br.ADDR_length, br.ADDR_offset, &addr, &port)) != 0) {
                tcp_errack(q, mp, T_BIND_REQ, error, 0);
                return;
        }
        if (port == 0) {
                int span = TCP_PORT_LAST - TCP_PORT_FIRST + 1;

                for (int i = 0; i < span && port == 0; i++) {
                        in_port_t p = htons(stack->st_nextport);

                        stack->st_nextport = stack->st_nextport == TCP_PORT_LAST ?
                            TCP_PORT_FIRST : stack->st_nextport + 1;
                        if (tcp_portfree(stack, p))
                                port = p;
                }
                if (port == 0) {
                        tcp_errack(q, mp, T_BIND_REQ, TNOADDR, 0);
                        return;
                }
        } else if (ntohs(port) < 1024 && !tu->tu_priv) {
                tcp_errack(q, mp, T_BIND_REQ, TACCES, 0);
                return;
        } else if (tcp_inuse(stack, &addr, port,
            tu->tu_opt.to_reuseaddr)) {
                tcp_errack(q, mp, T_BIND_REQ, TADDRBUSY, 0);
                return;
        }
        if ((tc = tcp_newtcb(stack)) == NULL) {
                tcp_errack(q, mp, T_BIND_REQ, TSYSERR, ENOMEM);
                return;
        }
        tc->tc_laddr = addr;
        tc->tc_lport = port;
        tc->tc_up = tu;
        tc->tc_opt = tu->tu_opt;
        tu->tu_tcb = tc;
        if (br.CONIND_number > 0) {
                tc->tc_state = TCPS_LISTEN;
                tc->tc_backlog = br.CONIND_number > TCP_BACKLOG ?
                    TCP_BACKLOG : (int)br.CONIND_number;
        }
        memset(&ba, 0, sizeof(ba));
        ba.PRIM_type = T_BIND_ACK;
        ba.ADDR_length = size;
        ba.ADDR_offset = sizeof(ba);
        ba.CONIND_number = (t_uscalar_t)tc->tc_backlog;
        if ((mp = tcp_reply(mp, sizeof(ba) + size, M_PCPROTO)) == NULL)
                return;
        tcp_sin(stack, &sin, &tc->tc_laddr, tc->tc_lport);
        memcpy(mp->b_rptr, &ba, sizeof(ba));
        memcpy(mp->b_rptr + sizeof(ba), &sin, size);
        qreply(q, mp);
}

/* A listener goes: its children with it. */
static void
tcp_unlisten(struct tcb *l)
{
        while (l->tc_children != NULL)
                tcp_drop(l->tc_children, ECONNABORTED, 1);
}

static void
tcp_connect(queue_t *q, mblk_t *mp)
{
        struct tcp_up *tu = q->q_ptr;
        struct tcb *tc = tu->tu_tcb;
        struct T_conn_req cr;
        struct tcp_stack *stack = tu->tu_stack;
        struct tcp_addr addr;
        in_port_t port;

        if (MBLKL(mp) < sizeof(cr)) {
                tcp_errack(q, mp, T_CONN_REQ, TSYSERR, EINVAL);
                return;
        }
        memcpy(&cr, mp->b_rptr, sizeof(cr));
        if (tc == NULL || tc->tc_state != TCPS_CLOSED) {
                tcp_errack(q, mp, T_CONN_REQ, TOUTSTATE, 0);
                return;
        }
        if (tcp_addr(stack, mp, cr.DEST_length, cr.DEST_offset, &addr, &port)
            != 0 || port == 0 || tcp_addr_any(stack, &addr) ||
            tcp_broadcast(stack, &addr) ||
            (addr.ta_scope != 0 && tc->tc_laddr.ta_scope != 0 &&
            addr.ta_scope != tc->tc_laddr.ta_scope)) {
                tcp_errack(q, mp, T_CONN_REQ, TBADADDR, 0);
                return;
        }
        for (struct tcb *o = stack->st_tcbs; o != NULL; o = o->tc_next)
                if (o != tc && o->tc_state > TCPS_LISTEN &&
                    o->tc_lport == tc->tc_lport &&
                    o->tc_fport == port &&
                    tcp_addr_equal(stack, &o->tc_faddr, &addr) &&
                    (tcp_addr_equal(stack, &o->tc_laddr, &tc->tc_laddr) ||
                    tcp_addr_any(stack, &o->tc_laddr) ||
                    tcp_addr_any(stack, &tc->tc_laddr))) {
                        tcp_errack(q, mp, T_CONN_REQ, TADDRBUSY, 0);
                        return;
                }
        tcp_clear(tc);
        tc->tc_faddr = addr;
        tc->tc_fport = port;
        tc->tc_mss = tcp_defaultmss(stack);
        tcp_begin(tc);
        tc->tc_state = TCPS_SYN_SENT;
        tcp_okack(q, mp, T_CONN_REQ);
        tcp_output(tc);
}

/* T_CONN_RES: a listener's child to the acceptor stream. */
static void
tcp_accept(queue_t *q, mblk_t *mp)
{
        struct tcp_up *tu = q->q_ptr, *acc;
        struct tcb *l = tu->tu_tcb, *tc;
        struct T_conn_res cr;

        if (MBLKL(mp) < sizeof(cr)) {
                tcp_errack(q, mp, T_CONN_RES, TSYSERR, EINVAL);
                return;
        }
        memcpy(&cr, mp->b_rptr, sizeof(cr));
        if (l == NULL || l->tc_state != TCPS_LISTEN) {
                tcp_errack(q, mp, T_CONN_RES, TOUTSTATE, 0);
                return;
        }
        for (tc = l->tc_children; tc != NULL; tc = tc->tc_sibling)
                if (tc->tc_indicated && tc->tc_seqno == cr.SEQ_number)
                        break;
        if (tc == NULL) {
                tcp_errack(q, mp, T_CONN_RES, TBADSEQ, 0);
                return;
        }
        acc = tcp_up_byid(tu->tu_stack, cr.ACCEPTOR_id);
        if (acc == NULL || acc == tu || acc->tu_tcb != NULL) {
                tcp_errack(q, mp, T_CONN_RES, TBADF, 0);
                return;
        }
        tcp_unchild(tc);
        tc->tc_up = acc;
        acc->tu_tcb = tc;
        acc->tu_opt = tc->tc_opt;       /* the listener's */
        tcp_okack(q, mp, T_CONN_RES);
        qenable(acc->tu_rq);            /* what arrived before, up */
}

static void
tcp_discon(queue_t *q, mblk_t *mp)
{
        struct tcp_up *tu = q->q_ptr;
        struct tcb *tc = tu->tu_tcb;
        struct T_discon_req dr;

        if (MBLKL(mp) < sizeof(dr)) {
                tcp_errack(q, mp, T_DISCON_REQ, TSYSERR, EINVAL);
                return;
        }
        memcpy(&dr, mp->b_rptr, sizeof(dr));
        if (tc != NULL && tc->tc_state == TCPS_LISTEN) {
                struct tcb *c;

                for (c = tc->tc_children; c != NULL; c = c->tc_sibling)
                        if (c->tc_indicated && c->tc_seqno == dr.SEQ_number)
                                break;
                if (c == NULL) {
                        tcp_errack(q, mp, T_DISCON_REQ, TBADSEQ, 0);
                        return;
                }
                c->tc_indicated = 0;    /* no T_DISCON_IND for it */
                tcp_drop(c, ECONNABORTED, 1);
                tcp_okack(q, mp, T_DISCON_REQ);
                return;
        }
        if (tc == NULL || tc->tc_state == TCPS_CLOSED) {
                tcp_errack(q, mp, T_DISCON_REQ, TOUTSTATE, 0);
                return;
        }
        /* An abort: a reset to the peer, and nothing kept. */
        if (tc->tc_state != TCPS_SYN_SENT && tc->tc_state != TCPS_TIME_WAIT)
                tcp_xmit(tc->tc_stack, &tc->tc_laddr, &tc->tc_faddr, tc->tc_lport,
                    tc->tc_fport, tc->tc_snd_nxt, tc->tc_rcv_nxt,
                    TH_RST | TH_ACK, 0, NULL, 0, NULL);
        tcp_clear(tc);
        tc->tc_state = TCPS_CLOSED;
        flushq(WR(q), FLUSHDATA);
        tcp_okack(q, mp, T_DISCON_REQ);
}

static void
tcp_addrack(queue_t *q, mblk_t *mp)
{
        struct tcp_up *tu = q->q_ptr;
        struct tcb *tc = tu->tu_tcb;
        struct T_addr_ack aa;
        union inet_sockaddr loc, rem;
        size_t size = tcp_addrsize(tu->tu_stack);
        int conn = tc != NULL && tc->tc_state > TCPS_LISTEN;

        memset(&aa, 0, sizeof(aa));
        aa.PRIM_type = T_ADDR_ACK;
        if (tc != NULL) {
                aa.LOCADDR_length = size;
                aa.LOCADDR_offset = sizeof(aa);
                tcp_sin(tu->tu_stack, &loc, &tc->tc_laddr, tc->tc_lport);
        }
        if (conn) {
                aa.REMADDR_length = size;
                aa.REMADDR_offset = sizeof(aa) + size;
                tcp_sin(tu->tu_stack, &rem, &tc->tc_faddr, tc->tc_fport);
        }
        if ((mp = tcp_reply(mp, sizeof(aa) + 2 * size, M_PCPROTO)) ==
            NULL)
                return;
        mp->b_wptr = mp->b_rptr + sizeof(aa) + (tc != NULL ? size :
            0) + (conn ? size : 0);
        memcpy(mp->b_rptr, &aa, sizeof(aa));
        if (tc != NULL)
                memcpy(mp->b_rptr + sizeof(aa), &loc, size);
        if (conn)
                memcpy(mp->b_rptr + sizeof(aa) + size, &rem,
                    size);
        qreply(q, mp);
}

/* One option of a stream's (tpi_optfn). */
static int
tcp_optfn(void *arg, int mgmt, int level, int name, const void *val,
    size_t len, void *out, size_t *outlen)
{
        struct tcp_up *tu = arg;
        struct tcp_opt *o = &tu->tu_opt;
        int set = mgmt == T_NEGOTIATE, v = 0;

        if (level == SOL_SOCKET && name == SO_LINGER) {
                struct linger l;

                if (set) {
                        if (len < sizeof(l))
                                return T_FAILURE;
                        memcpy(&l, val, sizeof(l));
                        if (l.l_linger < 0)
                                return T_FAILURE;
                        o->to_linger = l.l_onoff != 0;
                        o->to_lingertime = l.l_linger;
                }
                l.l_onoff = o->to_linger;
                l.l_linger = o->to_lingertime;
                memcpy(out, &l, sizeof(l));
                *outlen = sizeof(l);
                goto done;
        }
        if (set && tpi_optint(val, len, &v) != 0)
                return T_FAILURE;
        if (level == SOL_SOCKET) {
                switch (name) {
                case SO_REUSEADDR:
                        if (set)
                                o->to_reuseaddr = v != 0;
                        v = o->to_reuseaddr;
                        break;
                case SO_KEEPALIVE:
                        if (set)
                                o->to_keepalive = v != 0;
                        v = o->to_keepalive;
                        break;
                case SO_SNDBUF:
                        if (set)
                                o->to_sndbuf = v < TCP_MINBUF ? TCP_MINBUF :
                                    v > TCP_MAXSNDBUF ? TCP_MAXSNDBUF :
                                    (uint32_t)v;
                        v = (int)o->to_sndbuf;
                        break;
                case SO_RCVBUF:
                        if (set)
                                o->to_rcvbuf = v < TCP_MINBUF ? TCP_MINBUF :
                                    v > TCP_MAXRCVBUF ? TCP_MAXRCVBUF :
                                    (uint32_t)v;
                        v = (int)o->to_rcvbuf;
                        break;
                default:
                        return T_NOTSUPPORT;
                }
        } else if (level == IPPROTO_TCP) {
                switch (name) {
                case TCP_NODELAY:
                        if (set)
                                o->to_nodelay = v != 0;
                        v = o->to_nodelay;
                        break;
                case TCP_MAXSEG:
                        /* The peer's, once it has said; read only. */
                        if (set)
                                return T_READONLY;
                        v = tu->tu_tcb != NULL &&
                            TCPS_SYNCED(tu->tu_tcb->tc_state) ?
                            (int)tu->tu_tcb->tc_mss :
                            (int)tcp_defaultmss(tu->tu_stack);
                        break;
                case TCP_KEEPIDLE:
                case TCP_KEEPINTVL:
                case TCP_KEEPCNT: {
                        int *p = name == TCP_KEEPIDLE ? &o->to_keepidle :
                            name == TCP_KEEPINTVL ? &o->to_keepintvl :
                            &o->to_keepcnt;

                        if (set) {
                                if (v < 1 || v > (name == TCP_KEEPCNT ? 127 :
                                    TCP_KEEPMAX))
                                        return T_FAILURE;
                                *p = v;
                        }
                        v = *p;
                        break;
                }
                default:
                        return T_NOTSUPPORT;
                }
        } else if (tu->tu_stack == &tcp6 && level == IPPROTO_IPV6 &&
            name == IPV6_V6ONLY) {
                if (set && v == 0)
                        return T_FAILURE;
                v = 1;
        } else {
                return T_NOTSUPPORT;
        }
        tpi_optout(v, out, outlen);
done:
        if (set && tu->tu_tcb != NULL) {
                tu->tu_tcb->tc_opt = *o;
                if (WR(tu->tu_rq)->q_first != NULL)
                        qenable(WR(tu->tu_rq)); /* a bigger SO_SNDBUF */
        }
        return T_SUCCESS;
}

static void
tcp_tpi(queue_t *q, mblk_t *mp)
{
        struct tcp_up *tu = q->q_ptr;
        t_scalar_t prim;

        memcpy(&prim, mp->b_rptr, sizeof(prim));
        switch (prim) {
        case T_INFO_REQ: {
                struct T_info_ack ia;

                tcp_infoack(tu, &ia);
                if ((mp = tcp_reply(mp, sizeof(ia), M_PCPROTO)) != NULL) {
                        memcpy(mp->b_rptr, &ia, sizeof(ia));
                        qreply(q, mp);
                }
                return;
        }
        case T_CAPABILITY_REQ: {
                struct T_capability_req cq;
                struct T_capability_ack ca;

                memset(&cq, 0, sizeof(cq));
                memcpy(&cq, mp->b_rptr, MBLKL(mp) < sizeof(cq) ?
                    MBLKL(mp) : sizeof(cq));
                memset(&ca, 0, sizeof(ca));
                ca.PRIM_type = T_CAPABILITY_ACK;
                ca.CAP_bits1 = cq.CAP_bits1 & (TC1_INFO | TC1_ACCEPTOR_ID);
                if ((ca.CAP_bits1 & TC1_INFO) != 0)
                        tcp_infoack(tu, &ca.INFO_ack);
                if ((ca.CAP_bits1 & TC1_ACCEPTOR_ID) != 0)
                        ca.ACCEPTOR_id = tu->tu_id;
                if ((mp = tcp_reply(mp, sizeof(ca), M_PCPROTO)) != NULL) {
                        memcpy(mp->b_rptr, &ca, sizeof(ca));
                        qreply(q, mp);
                }
                return;
        }
        case T_ADDR_REQ:
                tcp_addrack(q, mp);
                return;
        case T_BIND_REQ:
                tcp_bind(q, mp);
                return;
        case T_UNBIND_REQ: {
                struct tcb *tc = tu->tu_tcb;

                if (tc == NULL || (tc->tc_state != TCPS_CLOSED &&
                    tc->tc_state != TCPS_LISTEN)) {
                        tcp_errack(q, mp, prim, TOUTSTATE, 0);
                        return;
                }
                if (tc->tc_state == TCPS_LISTEN)
                        tcp_unlisten(tc);
                tcp_free(tc);
                tcp_okack(q, mp, prim);
                return;
        }
        case T_CONN_REQ:
                tcp_connect(q, mp);
                return;
        case T_CONN_RES:
                tcp_accept(q, mp);
                return;
        case T_DISCON_REQ:
                tcp_discon(q, mp);
                return;
        case T_OPTMGMT_REQ:
                tpi_optmgmt(q, mp, tcp_optfn, tu);
                return;
        default:
                tcp_errack(q, mp, prim, TNOTSUPPORT, 0);
                return;
        }
}

/* Data for the connection (freed if it cannot take any). */
static void
tcp_senddata(struct tcb *tc, mblk_t *mp)
{
        size_t n = msgdsize(mp);

        if (tc == NULL || tc->tc_fin || n == 0 ||
            (tc->tc_state != TCPS_SYN_SENT && tc->tc_state != TCPS_SYN_RCVD &&
            tc->tc_state != TCPS_ESTABLISHED &&
            tc->tc_state != TCPS_CLOSE_WAIT)) {
                freemsg(mp);
                return;
        }
        for (mblk_t *bp = mp; bp != NULL; bp = bp->b_cont)
                bp->b_datap->db_type = M_DATA;
        if (tc->tc_sndq == NULL)
                tc->tc_sndq = mp;
        else
                linkb(tc->tc_sndq, mp);
        tc->tc_sndcc += n;
        tcp_output(tc);
}

/* T_ORDREL_REQ: our FIN, after the data. */
static void
tcp_ordrel(struct tcb *tc)
{
        if (tc == NULL || tc->tc_fin)
                return;
        switch (tc->tc_state) {
        case TCPS_SYN_SENT:
        case TCPS_SYN_RCVD:
                tc->tc_fin = 1;         /* sent once established */
                return;
        case TCPS_ESTABLISHED:
                tc->tc_state = TCPS_FIN_WAIT_1;
                break;
        case TCPS_CLOSE_WAIT:
                tc->tc_state = TCPS_LAST_ACK;
                break;
        default:
                return;
        }
        tc->tc_fin = 1;
        tcp_output(tc);
}

static int
tcp_isdata(const mblk_t *mp)
{
        t_scalar_t prim;

        if (DB_TYPE(mp) == M_DATA)
                return 1;
        if (DB_TYPE(mp) != M_PROTO || MBLKL(mp) < sizeof(prim))
                return 0;
        memcpy(&prim, mp->b_rptr, sizeof(prim));
        return prim == T_DATA_REQ;
}

static int
tcp_isordrel(const mblk_t *mp)
{
        t_scalar_t prim;

        if (DB_TYPE(mp) != M_PROTO || MBLKL(mp) < sizeof(prim))
                return 0;
        memcpy(&prim, mp->b_rptr, sizeof(prim));
        return prim == T_ORDREL_REQ;
}

/* Data or T_ORDREL_REQ, in order, from the write queue or its put. */
static void
tcp_wdo(queue_t *q, mblk_t *mp)
{
        struct tcp_up *tu = q->q_ptr;

        if (tcp_isordrel(mp)) {
                freemsg(mp);
                tcp_ordrel(tu->tu_tcb);
                return;
        }
        if (DB_TYPE(mp) != M_DATA) {    /* T_DATA_REQ: its data */
                mblk_t *dp = mp->b_cont;

                mp->b_cont = NULL;
                freeb(mp);
                if ((mp = dp) == NULL)
                        return;
        }
        tcp_senddata(tu->tu_tcb, mp);
}

static int
tcp_room(const struct tcp_up *tu)
{
        return tu->tu_tcb == NULL ||
            tu->tu_tcb->tc_sndcc < tu->tu_tcb->tc_opt.to_sndbuf;
}

/* --- The streams. --- */

static int
tcp_open(queue_t *q, dev_t *devp __unused, int flag __unused, int sflag,
    struct cred *cr)
{
        struct tcp_up *tu;
        struct tcp_stack *stack = q->q_qinfo == &tcp6_urinit ? &tcp6 : &tcp4;

        if (sflag != CLONEOPEN)
                return ENXIO;
        tu = kmem_zalloc(sizeof(*tu), KM_SLEEP);
        tu->tu_stack = stack;
        tu->tu_rq = q;
        tu->tu_priv = CRED_ISROOT(cr);
        tu->tu_opt = tcp_defopt;
        tu->tu_id = stack->st_nextid++;
        if (stack->st_nextid == 0)
                stack->st_nextid = 1;
        tu->tu_next = stack->st_ups;
        stack->st_ups = tu;
        q->q_ptr = WR(q)->q_ptr = tu;
        return 0;
}

/*
 * Whether data the reader never took is waiting at the stream head
 * above rq: at the last close the head is still linked and its syncq
 * is claimed with ours, so its queue holds still while we look.
 */
static int
tcp_unread(queue_t *rq)
{
        for (mblk_t *mp = rq->q_next != NULL ? rq->q_next->q_first : NULL;
            mp != NULL; mp = mp->b_next)
                if (DB_TYPE(mp) == M_DATA)
                        return 1;
        return 0;
}

/*
 * The stream's last close. What it wrote goes on; a connection ends
 * as a close of a socket ends it, with a FIN, or a reset if data it
 * never read was waiting (or SO_LINGER says to linger 0 seconds), and
 * finishes as an orphan. A longer linger is not waited for.
 */
static int
tcp_close(queue_t *q, int flag __unused, struct cred *cr __unused)
{
        struct tcp_up *tu = q->q_ptr, **link;
        struct tcb *tc;
        mblk_t *mp;

        while ((mp = getq(WR(q))) != NULL)
                tcp_wdo(WR(q), mp);
        for (link = &tu->tu_stack->st_ups; *link != NULL; link = &(*link)->tu_next)
                if (*link == tu) {
                        *link = tu->tu_next;
                        break;
                }
        if ((tc = tu->tu_tcb) != NULL) {
                tc->tc_up = NULL;
                tu->tu_tcb = NULL;
                /* SO_LINGER with no time to linger: an abort, a reset. */
                if (tc->tc_opt.to_linger && tc->tc_opt.to_lingertime == 0 &&
                    tc->tc_state > TCPS_LISTEN) {
                        tcp_drop(tc, ECONNRESET, 1);    /* and freed */
                        tc = NULL;
                }
        }
        if (tc != NULL) {
                switch (tc->tc_state) {
                case TCPS_LISTEN:
                        tcp_unlisten(tc);
                        tcp_free(tc);
                        break;
                case TCPS_CLOSED:
                case TCPS_SYN_SENT:
                        tcp_free(tc);
                        break;
                case TCPS_SYN_RCVD:
                case TCPS_ESTABLISHED:
                case TCPS_CLOSE_WAIT:
                        if (tc->tc_rcvcc > 0 || tcp_unread(q)) {
                                tcp_drop(tc, ECONNRESET, 1);
                                break;
                        }
                        tcp_flushq(&tc->tc_rcvq);
                        tc->tc_rcvtail = NULL;
                        tcp_ordrel(tc);
                        break;
                default:
                        tcp_flushq(&tc->tc_rcvq);
                        tc->tc_rcvtail = NULL;
                        tc->tc_rcvcc = 0;
                        if (tc->tc_state == TCPS_FIN_WAIT_2)
                                tc->tc_timer2 = TCP_FW2ORPHAN;
                        break;
                }
        }
        kmem_free(tu, sizeof(*tu));
        q->q_ptr = WR(q)->q_ptr = NULL;
        return 0;
}

/* The IP stream has gone: every connection with it. */
static void
tcp_netdown(struct tcp_stack *stack)
{
        struct tcb *tc, *next;

        if (stack->st_timer != 0)
                quntimeout(RD(stack->st_lower), stack->st_timer);
        stack->st_timer = 0;
        stack->st_lower = NULL;
        /* Each drop frees no tcb but its own (a child, or an orphan). */
        for (tc = stack->st_tcbs; tc != NULL; tc = next) {
                next = tc->tc_next;
                if (tc->tc_state > TCPS_LISTEN)
                        tcp_drop(tc, ENETDOWN, 0);
        }
}

static void
tcp_bindproto(struct tcp_stack *stack)
{
        struct iocblk *ioc;
        int32_t proto = IPPROTO_TCP;
        mblk_t *mp, *dp;

        if ((mp = allocb(sizeof(*ioc), BPRI_HI)) == NULL)
                return;
        if ((dp = allocb(sizeof(proto), BPRI_HI)) == NULL) {
                freeb(mp);
                return;
        }
        mp->b_datap->db_type = M_IOCTL;
        ioc = (struct iocblk *)mp->b_wptr;
        memset(ioc, 0, sizeof(*ioc));
        ioc->ioc_cmd = stack == &tcp6 ? IP6_BINDPROTO : IP_BINDPROTO;
        ioc->ioc_cr = kcred;
        ioc->ioc_count = sizeof(proto);
        mp->b_wptr += sizeof(*ioc);
        memcpy(dp->b_wptr, &proto, sizeof(proto));
        dp->b_wptr += sizeof(proto);
        mp->b_cont = dp;
        (void)putnext(stack->st_lower, mp);
}

static void
tcp_ioctl(queue_t *q, mblk_t *mp)
{
        struct iocblk *ioc = (struct iocblk *)mp->b_rptr;
        struct tcp_up *tu = q->q_ptr;
        struct tcp_stack *stack = tu->tu_stack;
        struct linkblk *lb = NULL;
        int error = 0;

        if (ioc->ioc_count != TRANSPARENT && mp->b_cont != NULL &&
            pullupmsg(mp->b_cont, -1) && MBLKL(mp->b_cont) >= sizeof(*lb))
                lb = (struct linkblk *)mp->b_cont->b_rptr;
        switch (ioc->ioc_cmd) {
        case I_LINK:
        case I_PLINK:
                if (lb == NULL)
                        error = EINVAL;
                else if (ioc->ioc_cr == NULL || !CRED_ISROOT(ioc->ioc_cr))
                        error = EPERM;
                else if (stack->st_lower != NULL)
                        error = EBUSY;          /* one IP stream */
                if (error != 0)
                        break;
                stack->st_lower = lb->l_qbot;
                stack->st_muxid = lb->l_index;
                tcp_bindproto(stack);
                stack->st_timer = qtimeout(RD(stack->st_lower), tcp_tick, stack, TCP_TICK);
                break;
        case I_UNLINK:
        case I_PUNLINK:
                if (lb == NULL)
                        error = EINVAL;
                else if (stack->st_lower != NULL && lb->l_index == stack->st_muxid)
                        tcp_netdown(stack);
                break;
        default:
                error = EINVAL;
                break;
        }
        if (error != 0) {
                miocnak(q, mp, 0, error);
                return;
        }
        if (mp->b_cont != NULL) {
                freemsg(mp->b_cont);
                mp->b_cont = NULL;
        }
        miocack(q, mp, 0, 0);
}

static int
tcp_uwput(queue_t *q, mblk_t *mp)
{
        struct tcp_up *tu = q->q_ptr;

        switch (DB_TYPE(mp)) {
        case M_DATA:
        case M_PROTO:
        case M_PCPROTO:
                if (DB_TYPE(mp) != M_DATA && MBLKL(mp) < sizeof(t_scalar_t)) {
                        freemsg(mp);
                        return 0;
                }
                if (tcp_isdata(mp) || tcp_isordrel(mp)) {
                        /* In order, and as the send queue has room. */
                        if (q->q_first != NULL || !tcp_room(tu))
                                (void)putq(q, mp);
                        else
                                tcp_wdo(q, mp);
                        return 0;
                }
                tcp_tpi(q, mp);
                return 0;
        case M_IOCTL:
                tcp_ioctl(q, mp);
                return 0;
        case M_FLUSH:
                if ((*mp->b_rptr & FLUSHW) != 0)
                        flushq(q, FLUSHDATA);
                if ((*mp->b_rptr & FLUSHR) != 0) {
                        *mp->b_rptr &= ~FLUSHW;
                        qreply(q, mp);
                } else {
                        freemsg(mp);
                }
                return 0;
        default:
                freemsg(mp);
                return 0;
        }
}

static int
tcp_uwsrv(queue_t *q)
{
        struct tcp_up *tu = q->q_ptr;
        mblk_t *mp;

        while ((mp = getq(q)) != NULL) {
                if (tcp_isdata(mp) && !tcp_room(tu)) {
                        (void)putbq(q, mp);
                        break;
                }
                tcp_wdo(q, mp);
        }
        return 0;
}

/* The stream has room again: what waited goes up. */
static int
tcp_ursrv(queue_t *q)
{
        struct tcp_up *tu = q->q_ptr;

        if (tu != NULL && tu->tu_tcb != NULL)
                tcp_push(tu->tu_tcb);
        return 0;
}

/*
 * An ICMP error from IP (IPCTL_ICMPERR) about a segment of ours: taken
 * only if the segment is one of a connection's still unacknowledged, its
 * sequence number from SND.UNA up to SND.MAX, which someone off the path
 * cannot know (RFC 5927 4.1). Port or protocol unreachable while the
 * connection is being made refuses it, as a reset would; every other
 * error, and those once it is made, is soft (RFC 1122 4.2.3.9, RFC 5927
 * 4.2): kept, and reported instead of ETIMEDOUT if the connection times
 * out before anything is acknowledged. A need-frag is passed over: TCP's
 * segments may be fragmented. Frees mp.
 */
/*
 * "Fragmentation needed" for a segment of ours (RFC 1191): the path
 * takes datagrams of mtu bytes, or, from a router that does not say
 * (mtu 0), the next plateau below the quoted datagram's length. Smaller
 * segments from now on, and what is in flight sent again in them; not
 * a sign of congestion, so the window stays.
 */
static void
tcp_pmtu(struct tcb *tc, uint32_t mtu, uint32_t qlen)
{
        static const uint16_t plateau[] = { 32000, 17914, 8166, 4352, 2002,
            1492, 1006, 508, 296 };
        uint32_t mss;

        if (mtu == 0) {
                mtu = TCP_MINPMTU;
                for (size_t i = 0; i < sizeof(plateau) / sizeof(plateau[0]);
                    i++)
                        if (plateau[i] < qlen) {
                                mtu = plateau[i];
                                break;
                        }
        }
        if (mtu < TCP_MINPMTU)
                mtu = TCP_MINPMTU;
        mss = mtu - IP_MINHLEN - TCP_HLEN;
        if (mss >= tc->tc_mss)
                return;
        tc->tc_mss = mss;
        if (TCPS_SYNCED(tc->tc_state) && tc->tc_snd_una != tc->tc_snd_max) {
                tc->tc_snd_nxt = tc->tc_snd_una;
                tc->tc_rtt = 0;         /* no timing a retransmission */
                tcp_output(tc);
        }
}

static void
tcp_icmp(mblk_t *mp)
{
        struct ip_ctl ic;
        mblk_t *dp = mp->b_cont;
        const struct ip *ip;
        const uint8_t *th;
        in_port_t sport, dport;
        uint32_t seq;
        unsigned type, code;

        if (MBLKL(mp) < sizeof(ic) || dp == NULL ||
            !pullupmsg(dp, -1) || MBLKL(dp) < IP_MINHLEN)
                goto drop;
        memcpy(&ic, mp->b_rptr, sizeof(ic));
        ip = (const struct ip *)dp->b_rptr;
        if (ic.ic_cmd != IPCTL_ICMPERR || ip->ip_p != IPPROTO_TCP ||
            MBLKL(dp) < (size_t)IP_HLEN(ip) + 8)
                goto drop;
        type = ic.ic_arg >> 8;
        code = ic.ic_arg & 0xff;
        th = dp->b_rptr + IP_HLEN(ip);
        memcpy(&sport, th, 2);
        memcpy(&dport, th + 2, 2);
        seq = (uint32_t)th[4] << 24 | (uint32_t)th[5] << 16 |
            (uint32_t)th[6] << 8 | th[7];
        for (struct tcb *tc = tcp4.st_tcbs; tc != NULL; tc = tc->tc_next) {
                if (tc->tc_state <= TCPS_LISTEN ||
                    tc->tc_lport != sport || tc->tc_fport != dport ||
                    tc->tc_faddr.ta_ip.v4 != ip->ip_dst ||
                    (tc->tc_laddr.ta_ip.v4 != INADDR_ANY &&
                    tc->tc_laddr.ta_ip.v4 != ip->ip_src))
                        continue;
                if (SEQ_LT(seq, tc->tc_snd_una) ||
                    SEQ_GEQ(seq, tc->tc_snd_max))
                        break;          /* not one in flight: forged */
                if (type == ICMP_UNREACH && code == ICMP_UNREACH_NEEDFRAG) {
                        tcp_pmtu(tc, ntohl(ic.ic_info) & 0xffff,
                            ntohs(ip->ip_len));
                        break;
                }
                if (type == ICMP_UNREACH &&
                    (code == ICMP_UNREACH_PORT ||
                    code == ICMP_UNREACH_PROTOCOL)) {
                        if (tc->tc_state == TCPS_SYN_SENT) {
                                tcp_drop(tc, ECONNREFUSED, 0);
                                break;
                        }
                        tc->tc_softerr = ECONNREFUSED;
                } else if (type == ICMP_UNREACH && code == 0) {
                        tc->tc_softerr = ENETUNREACH;
                } else {
                        tc->tc_softerr = EHOSTUNREACH;
                }
                break;
        }
drop:
        freemsg(mp);
}

/* A short ICMPv6 quote still includes the ports and sequence number. */
static void
tcp6_icmp(mblk_t *mp, const struct ip6_datagram *info)
{
        struct tcp_addr src = tcp_unspec, dst = tcp_unspec;
        size_t off = info->id_offset, len = msgdsize(mp);
        in_port_t sport, dport;
        const uint8_t *th;
        uint32_t seq;

        if (off < IP6_BASELEN || off > len || len - off < 8 ||
            !pullupmsg(mp, off + 8))
                goto out;
        memcpy(&src.ta_ip.v6, mp->b_rptr + 8, 16);
        memcpy(&dst.ta_ip.v6, mp->b_rptr + 24, 16);
        if (in6_linklocal(&src.ta_ip.v6))
                src.ta_scope = info->id_scope;
        if (in6_linklocal(&dst.ta_ip.v6))
                dst.ta_scope = info->id_scope;
        th = mp->b_rptr + off;
        memcpy(&sport, th, 2);
        memcpy(&dport, th + 2, 2);
        memcpy(&seq, th + 4, 4);
        seq = ntohl(seq);

        for (struct tcb *tc = tcp6.st_tcbs; tc != NULL; tc = tc->tc_next) {
                if (tc->tc_state <= TCPS_LISTEN || tc->tc_lport != sport ||
                    tc->tc_fport != dport ||
                    !tcp_addr_equal(&tcp6, &tc->tc_faddr, &dst) ||
                    (!tcp_addr_any(&tcp6, &tc->tc_laddr) &&
                    !tcp_addr_equal(&tcp6, &tc->tc_laddr, &src)) ||
                    SEQ_LT(seq, tc->tc_snd_una) || SEQ_GEQ(seq, tc->tc_snd_max))
                        continue;
                if (tc->tc_state == TCPS_SYN_SENT &&
                    (info->id_error == ECONNREFUSED || info->id_error == EACCES))
                        tcp_drop(tc, info->id_error, 0);
                else
                        tc->tc_softerr = info->id_error;
                break;
        }
out:
        freemsg(mp);
}

static int
tcp_lrput(queue_t *q, mblk_t *mp)
{
        struct tcp_stack *stack = q->q_qinfo == &tcp6_lrinit ? &tcp6 : &tcp4;

        switch (DB_TYPE(mp)) {
        case M_DATA:
                if (stack == &tcp4 && WR(q) == stack->st_lower)
                        tcp_input(mp, stack, 0, 0);
                else
                        freemsg(mp);
                return 0;
        case M_CTL:
                if (WR(q) != stack->st_lower) {
                        freemsg(mp);
                } else if (stack == &tcp4) {
                        tcp_icmp(mp);
                } else if (MBLKL(mp) == sizeof(struct ip6_datagram) &&
                    mp->b_cont != NULL) {
                        struct ip6_datagram info;
                        mblk_t *dp = mp->b_cont;

                        memcpy(&info, mp->b_rptr, sizeof(info));
                        freeb(mp);
                        if (info.id_error > 0)
                                tcp6_icmp(dp, &info);
                        else if (info.id_error == 0)
                                tcp_input(dp, stack, info.id_offset, info.id_scope);
                        else
                                freemsg(dp);
                } else {
                        freemsg(mp);
                }
                return 0;
        case M_IOCNAK:
                printf("tcp: IP refused protocol %d\n", IPPROTO_TCP);
                freemsg(mp);
                return 0;
        case M_FLUSH:
                if ((*mp->b_rptr & FLUSHW) != 0) {
                        *mp->b_rptr &= ~FLUSHR;
                        qreply(q, mp);
                } else {
                        freemsg(mp);
                }
                return 0;
        default:
                freemsg(mp);
                return 0;
        }
}

static int
tcp_lwput(queue_t *q, mblk_t *mp)
{
        (void)putnext(q, mp);
        return 0;
}
