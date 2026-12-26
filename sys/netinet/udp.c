/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-23
 * SPDX-License-Identifier: MIT
 */

/*
 * UDP (RFC 768) as a multiplexing STREAMS driver, /dev/udp, and a
 * connectionless TPI provider (<sys/tihdr.h>) to its upper streams:
 * sockets (kern/sock_tpi.c) and programs by putmsg and getmsg. One
 * lower stream, an IP stream linked by I_PLINK, which UDP binds to
 * protocol 17; datagrams for us come up from it with their IP header,
 * and ours go down with one, for IP to finish (the source, if left
 * unset, and the checksum, which covers it). Every queue of UDP's is in
 * one syncq (SQLVL_MODULE), which guards the endpoints. Options come by
 * T_OPTMGMT_REQ: SO_REUSEADDR, SO_BROADCAST, SO_RCVBUF (the stream
 * head's high-water mark), and SO_SNDBUF, which is only kept. See
 * doc/design/decisions.md, "UDP and sockets over TPI" and "Socket
 * options, and connecting without waiting".
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/ipconf.h>
#include <sys/kmem.h>
#include <sys/socket.h>
#include <sys/stream.h>
#include <sys/stropts.h>
#include <sys/systm.h>
#include <sys/tihdr.h>

#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_var.h>
#include <netinet/ip6_ext.h>
#include <netinet/ip6_var.h>

#define UDP_HLEN        8
#define UDP_MAXDGRAM    (65535 - IP_MINHLEN - UDP_HLEN)
#define UDP6_MAXDGRAM   (65535 - UDP_HLEN)
#define UDP_PORT_FIRST  49152   /* the ephemeral ports, host order */
#define UDP_PORT_LAST   65535
#define UDP_REPLYSZ     64      /* replies fit in a block this big */
#define UDP_SNDBUF      65536
#define UDP_RCVBUF      65536   /* the stream head's high-water mark */
#define UDP_MINBUF      2048
#define UDP_MAXBUF      262144

struct udp_stack;

struct udp_ep {
        struct udp_ep   *ue_next;
        queue_t         *ue_rq;
        struct udp_stack *ue_stack;
        int             ue_state;       /* TS_UNBND, TS_IDLE */
        int             ue_conn;        /* ue_peer is in use */
        int             ue_priv;        /* may bind below 1024 */
        union inet_sockaddr ue_local;
        union inet_sockaddr ue_peer;
        int             ue_reuse;       /* SO_REUSEADDR */
        int             ue_broadcast;   /* SO_BROADCAST */
        uint32_t        ue_sndbuf;      /* SO_SNDBUF: kept, and reported */
        uint32_t        ue_rcvbuf;      /* SO_RCVBUF */
};

/* Each family has its own module syncq and port space. */
struct udp_stack {
        int             us_family;
        struct udp_ep   *us_eps;
        queue_t         *us_lower;
        int             us_muxid;
        uint16_t        us_nextport;
};

static struct udp_stack udp4 = { .us_family = AF_INET,
    .us_nextport = UDP_PORT_FIRST };
static struct udp_stack udp6 = { .us_family = AF_INET6,
    .us_nextport = UDP_PORT_FIRST };

static int udp_open(queue_t *, dev_t *, int, int, struct cred *);
static int udp_close(queue_t *, int, struct cred *);
static int udp_uwput(queue_t *, mblk_t *);
static int udp_lrput(queue_t *, mblk_t *);
static int udp_lwput(queue_t *, mblk_t *);

static struct module_info udp_minfo = {
        0x5544, "udp", 0, INFPSZ, 65536, 8192
};
static struct qinit udp_urinit = {
        NULL, NULL, udp_open, udp_close, NULL, &udp_minfo, NULL
};
static struct qinit udp_uwinit = {
        udp_uwput, NULL, NULL, NULL, NULL, &udp_minfo, NULL
};
static struct qinit udp_lrinit = {
        udp_lrput, NULL, NULL, NULL, NULL, &udp_minfo, NULL
};
static struct qinit udp_lwinit = {
        udp_lwput, NULL, NULL, NULL, NULL, &udp_minfo, NULL
};

struct streamtab udpinfo = {
        &udp_urinit, &udp_uwinit, &udp_lrinit, &udp_lwinit
};

static struct module_info udp6_minfo = {
        0x5546, "udp6", 0, INFPSZ, 65536, 8192
};
static struct qinit udp6_urinit = {
        NULL, NULL, udp_open, udp_close, NULL, &udp6_minfo, NULL
};
static struct qinit udp6_uwinit = {
        udp_uwput, NULL, NULL, NULL, NULL, &udp6_minfo, NULL
};
static struct qinit udp6_lrinit = {
        udp_lrput, NULL, NULL, NULL, NULL, &udp6_minfo, NULL
};
static struct qinit udp6_lwinit = {
        udp_lwput, NULL, NULL, NULL, NULL, &udp6_minfo, NULL
};
struct streamtab udp6info = {
        &udp6_urinit, &udp6_uwinit, &udp6_lrinit, &udp6_lwinit
};

static size_t
udp_addrsize(const struct udp_stack *stack)
{
        return stack == &udp6 ? sizeof(struct sockaddr_in6) :
            sizeof(struct sockaddr_in);
}

static size_t
udp_maxdgram(const struct udp_stack *stack)
{
        return stack == &udp6 ? UDP6_MAXDGRAM : UDP_MAXDGRAM;
}

static int
udp_any(const union inet_sockaddr *addr)
{
        return addr->sin.sin_family == AF_INET6 ?
            in6_unspecified(&addr->sin6.sin6_addr) :
            addr->sin.sin_addr.s_addr == INADDR_ANY;
}

static int
udp_sameaddr(const union inet_sockaddr *a, const union inet_sockaddr *b)
{
        if (a->sin.sin_family == AF_INET6)
                return a->sin6.sin6_scope_id == b->sin6.sin6_scope_id &&
                    memcmp(&a->sin6.sin6_addr, &b->sin6.sin6_addr, 16) == 0;
        return a->sin.sin_addr.s_addr == b->sin.sin_addr.s_addr;
}

/* --- TPI replies. --- */

/*
 * A block of size bytes of type for a reply to mp: mp's own when it
 * can be (the socket layer sends requests in blocks big enough), else
 * a new one, mp freed. NULL, mp freed, if there is none.
 */
static mblk_t *
udp_reply(mblk_t *mp, size_t size, unsigned char type)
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
udp_errack(queue_t *q, mblk_t *mp, t_scalar_t prim, t_scalar_t tli,
    t_scalar_t unixerr)
{
        struct T_error_ack ea = { T_ERROR_ACK, prim, tli, unixerr };

        if ((mp = udp_reply(mp, sizeof(ea), M_PCPROTO)) == NULL)
                return;
        memcpy(mp->b_rptr, &ea, sizeof(ea));
        qreply(q, mp);
}

static void
udp_okack(queue_t *q, mblk_t *mp, t_scalar_t prim)
{
        struct T_ok_ack ok = { T_OK_ACK, prim };

        if ((mp = udp_reply(mp, sizeof(ok), M_PCPROTO)) == NULL)
                return;
        memcpy(mp->b_rptr, &ok, sizeof(ok));
        qreply(q, mp);
}

/* Read a family's wire-format TPI address from the request. */
static int
udp_addr(const struct udp_stack *stack, const mblk_t *mp, t_scalar_t len,
    t_scalar_t off, union inet_sockaddr *addr)
{
        size_t have = MBLKL(mp), size = udp_addrsize(stack);
        size_t min = stack == &udp6 ? size :
            offsetof(struct sockaddr_in, sin_zero);

        memset(addr, 0, sizeof(*addr));
        if (len < (t_scalar_t)min || off < 0 || (size_t)off > have ||
            (size_t)len > have - (size_t)off)
                return TBADADDR;
        memcpy(addr, mp->b_rptr + off, (size_t)len < size ? (size_t)len : size);
        if (addr->sin.sin_family != stack->us_family)
                return TBADADDR;
        if (stack == &udp6) {
                const struct in6_addr *in6 = &addr->sin6.sin6_addr;

                if (in6_v4mapped(in6) || in6->s6_addr[0] == 0xff ||
                    addr->sin6.sin6_scope_id > INT32_MAX ||
                    in6_linklocal(in6) != (addr->sin6.sin6_scope_id != 0))
                        return TBADADDR;
                addr->sin6.sin6_flowinfo = 0;
        } else {
                memset(addr->sin.sin_zero, 0, sizeof(addr->sin.sin_zero));
        }
        return 0;
}

/* A wildcard conflicts with any address in the same family's port space. */
static int
udp_inuse(const struct udp_stack *stack, const union inet_sockaddr *addr,
    in_port_t port, int reuse)
{
        for (struct udp_ep *ue = stack->us_eps; ue != NULL; ue = ue->ue_next)
                if (ue->ue_state == TS_IDLE && ue->ue_local.sin.sin_port == port &&
                    !(reuse && ue->ue_reuse) &&
                    (udp_any(&ue->ue_local) || udp_any(addr) ||
                    udp_sameaddr(&ue->ue_local, addr)))
                        return 1;
        return 0;
}

static void
udp_bind(queue_t *q, mblk_t *mp)
{
        struct udp_ep *ue = q->q_ptr;
        struct T_bind_req br;
        struct T_bind_ack ba;
        union inet_sockaddr sin;
        struct udp_stack *stack = ue->ue_stack;
        size_t size = udp_addrsize(stack);
        int error;

        if (MBLKL(mp) < sizeof(br)) {
                udp_errack(q, mp, T_BIND_REQ, TSYSERR, EINVAL);
                return;
        }
        memcpy(&br, mp->b_rptr, sizeof(br));
        if (ue->ue_state != TS_UNBND) {
                udp_errack(q, mp, T_BIND_REQ, TOUTSTATE, 0);
                return;
        }
        if (br.ADDR_length == 0) {
                memset(&sin, 0, sizeof(sin));
                sin.sin.sin_family = stack->us_family;
        } else if ((error = udp_addr(stack, mp, br.ADDR_length, br.ADDR_offset,
            &sin)) != 0) {
                udp_errack(q, mp, T_BIND_REQ, error, 0);
                return;
        }
        if (sin.sin.sin_port == 0) {
                /* An ephemeral port: the next free one, round the range. */
                int span = UDP_PORT_LAST - UDP_PORT_FIRST + 1;

                for (int i = 0; i < span && sin.sin.sin_port == 0; i++) {
                        in_port_t p = htons(stack->us_nextport);

                        stack->us_nextport = stack->us_nextport == UDP_PORT_LAST ?
                            UDP_PORT_FIRST : stack->us_nextport + 1;
                        if (!udp_inuse(stack, &sin, p, 0))
                                sin.sin.sin_port = p;
                }
                if (sin.sin.sin_port == 0) {
                        udp_errack(q, mp, T_BIND_REQ, TNOADDR, 0);
                        return;
                }
        } else if (ntohs(sin.sin.sin_port) < 1024 && !ue->ue_priv) {
                udp_errack(q, mp, T_BIND_REQ, TACCES, 0);
                return;
        } else if (udp_inuse(stack, &sin, sin.sin.sin_port,
            ue->ue_reuse)) {
                udp_errack(q, mp, T_BIND_REQ, TADDRBUSY, 0);
                return;
        }
        memset(&ba, 0, sizeof(ba));
        ba.PRIM_type = T_BIND_ACK;
        ba.ADDR_length = size;
        ba.ADDR_offset = sizeof(ba);
        if ((mp = udp_reply(mp, sizeof(ba) + size, M_PCPROTO)) ==
            NULL)
                return;
        ue->ue_local = sin;
        ue->ue_state = TS_IDLE;
        ue->ue_conn = 0;
        memcpy(mp->b_rptr, &ba, sizeof(ba));
        memcpy(mp->b_rptr + sizeof(ba), &sin, size);
        qreply(q, mp);
}

static void
udp_info(queue_t *q, mblk_t *mp)
{
        struct udp_ep *ue = q->q_ptr;
        struct T_info_ack ia;

        memset(&ia, 0, sizeof(ia));
        ia.PRIM_type = T_INFO_ACK;
        ia.TSDU_size = udp_maxdgram(ue->ue_stack);
        ia.ETSDU_size = T_INVALID;
        ia.CDATA_size = T_INVALID;
        ia.DDATA_size = T_INVALID;
        ia.ADDR_size = udp_addrsize(ue->ue_stack);
        ia.OPT_size = UDP_REPLYSZ;
        ia.TIDU_size = ia.TSDU_size;
        ia.SERV_type = T_CLTS;
        ia.CURRENT_state = ue->ue_state;
        ia.PROVIDER_flag = SENDZERO;
        if ((mp = udp_reply(mp, sizeof(ia), M_PCPROTO)) == NULL)
                return;
        memcpy(mp->b_rptr, &ia, sizeof(ia));
        qreply(q, mp);
}

/*
 * T_CONN_REQ, connectionless: it names the peer, which write's data
 * goes to and which alone may send to us. T_OK_ACK is the only answer
 * (there is no T_CONN_CON).
 */
static void
udp_connect(queue_t *q, mblk_t *mp)
{
        struct udp_ep *ue = q->q_ptr;
        struct T_conn_req cr;
        union inet_sockaddr sin;
        int error;

        if (MBLKL(mp) < sizeof(cr)) {
                udp_errack(q, mp, T_CONN_REQ, TSYSERR, EINVAL);
                return;
        }
        memcpy(&cr, mp->b_rptr, sizeof(cr));
        if (ue->ue_state != TS_IDLE) {
                udp_errack(q, mp, T_CONN_REQ, TOUTSTATE, 0);
                return;
        }
        if ((error = udp_addr(ue->ue_stack, mp, cr.DEST_length, cr.DEST_offset,
            &sin)) != 0 || sin.sin.sin_port == 0 ||
            udp_any(&sin)) {
                udp_errack(q, mp, T_CONN_REQ, TBADADDR, 0);
                return;
        }
        if (ue->ue_stack == &udp4 &&
            sin.sin.sin_addr.s_addr == INADDR_BROADCAST && !ue->ue_broadcast) {
                udp_errack(q, mp, T_CONN_REQ, TACCES, 0);
                return;
        }
        ue->ue_peer = sin;
        ue->ue_conn = 1;
        udp_okack(q, mp, T_CONN_REQ);
}

/* --- Datagrams. --- */

/* Send the UDP header and data on the family's IP stream. */
static void
udp_output(struct udp_ep *ue, const union inet_sockaddr *dst, mblk_t *data)
{
        struct udp_stack *stack = ue->ue_stack;
        size_t len = data != NULL ? msgdsize(data) : 0;
        size_t hlen = stack == &udp6 ? IP6_BASELEN : IP_MINHLEN;
        uint8_t *uh;
        mblk_t *hp, *ctl;

        if (stack->us_lower == NULL || len > udp_maxdgram(stack) ||
            !canputnext(stack->us_lower) ||
            (hp = allocb(hlen + UDP_HLEN, BPRI_MED)) == NULL) {
                freemsg(data);
                return;
        }
        memset(hp->b_wptr, 0, hlen + UDP_HLEN);
        uh = hp->b_wptr + hlen;
        memcpy(uh, &ue->ue_local.sin.sin_port, 2);
        memcpy(uh + 2, &dst->sin.sin_port, 2);
        uh[4] = (uint8_t)((UDP_HLEN + len) >> 8);
        uh[5] = (uint8_t)(UDP_HLEN + len);
        hp->b_wptr += hlen + UDP_HLEN;
        hp->b_cont = data;
        if (stack == &udp6) {
                uint8_t *ip = hp->b_rptr;
                struct ip6_datagram info = {
                    .id_scope = dst->sin6.sin6_scope_id,
                    .id_offset = IP6_BASELEN };
                uint32_t local_scope = ue->ue_local.sin6.sin6_scope_id;

                if (info.id_scope == 0)
                        info.id_scope = local_scope;
                if ((local_scope != 0 && local_scope != info.id_scope) ||
                    (ctl = allocb(sizeof(info), BPRI_MED)) == NULL) {
                        freemsg(hp);
                        return;
                }
                ip[0] = 0x60;
                ip[4] = uh[4];
                ip[5] = uh[5];
                ip[6] = IPPROTO_UDP;
                memcpy(ip + 8, &ue->ue_local.sin6.sin6_addr, 16);
                memcpy(ip + 24, &dst->sin6.sin6_addr, 16);
                DB_TYPE(ctl) = M_CTL;
                memcpy(ctl->b_wptr, &info, sizeof(info));
                ctl->b_wptr += sizeof(info);
                ctl->b_cont = hp;
                hp = ctl;
        } else {
                struct ip *ip = (struct ip *)hp->b_rptr;

                ip->ip_vhl = 0x45;
                ip->ip_p = IPPROTO_UDP;
                ip->ip_src = ue->ue_local.sin.sin_addr.s_addr;
                ip->ip_dst = dst->sin.sin_addr.s_addr;
        }
        (void)putnext(stack->us_lower, hp);
}

static void
udp_unitdata(queue_t *q, mblk_t *mp)
{
        struct udp_ep *ue = q->q_ptr;
        struct T_unitdata_req ur;
        union inet_sockaddr sin;
        mblk_t *data;

        if (MBLKL(mp) < sizeof(ur) || ue->ue_state != TS_IDLE) {
                freemsg(mp);
                return;
        }
        memcpy(&ur, mp->b_rptr, sizeof(ur));
        /* A broadcast only with SO_BROADCAST (the socket says EACCES). */
        if (udp_addr(ue->ue_stack, mp, ur.DEST_length, ur.DEST_offset, &sin) != 0 ||
            sin.sin.sin_port == 0 || (ue->ue_stack == &udp4 &&
            sin.sin.sin_addr.s_addr == INADDR_BROADCAST &&
            !ue->ue_broadcast)) {
                freemsg(mp);
                return;
        }
        data = mp->b_cont;
        mp->b_cont = NULL;
        freeb(mp);
        udp_output(ue, &sin, data);
}

/* The stream head's high-water mark: what SO_RCVBUF says. */
static void
udp_sethiwat(struct udp_ep *ue)
{
        struct stroptions *so;
        mblk_t *mp;

        if ((mp = allocb(sizeof(*so), BPRI_MED)) == NULL)
                return;
        mp->b_datap->db_type = M_SETOPTS;
        so = (struct stroptions *)mp->b_wptr;
        memset(so, 0, sizeof(*so));
        so->so_flags = SO_HIWAT;
        so->so_hiwat = ue->ue_rcvbuf;
        mp->b_wptr += sizeof(*so);
        (void)putnext(ue->ue_rq, mp);
}

/* One option of an endpoint's (tpi_optfn). */
static int
udp_optfn(void *arg, int mgmt, int level, int name, const void *val,
    size_t len, void *out, size_t *outlen)
{
        struct udp_ep *ue = arg;
        int set = mgmt == T_NEGOTIATE, v = 0;

        if (ue->ue_stack == &udp6 && level == IPPROTO_IPV6 &&
            name == IPV6_V6ONLY) {
                if (set && (tpi_optint(val, len, &v) != 0 || v == 0))
                        return T_FAILURE;
                tpi_optout(1, out, outlen);
                return T_SUCCESS;
        }
        if (level != SOL_SOCKET)
                return T_NOTSUPPORT;
        if (set && tpi_optint(val, len, &v) != 0 && (name == SO_REUSEADDR ||
            name == SO_BROADCAST || name == SO_SNDBUF || name == SO_RCVBUF))
                return T_FAILURE;
        switch (name) {
        case SO_REUSEADDR:
                if (set)
                        ue->ue_reuse = v != 0;
                v = ue->ue_reuse;
                break;
        case SO_BROADCAST:
                if (set)
                        ue->ue_broadcast = v != 0;
                v = ue->ue_broadcast;
                break;
        case SO_SNDBUF:
        case SO_RCVBUF: {
                uint32_t *p = name == SO_SNDBUF ? &ue->ue_sndbuf :
                    &ue->ue_rcvbuf;

                if (set) {
                        *p = v < UDP_MINBUF ? UDP_MINBUF : v > UDP_MAXBUF ?
                            UDP_MAXBUF : (uint32_t)v;
                        if (name == SO_RCVBUF)
                                udp_sethiwat(ue);
                }
                v = (int)*p;
                break;
        }
        default:
                return T_NOTSUPPORT;
        }
        tpi_optout(v, out, outlen);
        return T_SUCCESS;
}

static void
udp_tpi(queue_t *q, mblk_t *mp)
{
        struct udp_ep *ue = q->q_ptr;
        t_scalar_t prim;

        if (MBLKL(mp) < sizeof(prim)) {
                freemsg(mp);
                return;
        }
        memcpy(&prim, mp->b_rptr, sizeof(prim));
        switch (prim) {
        case T_INFO_REQ:
                udp_info(q, mp);
                return;
        case T_BIND_REQ:
                udp_bind(q, mp);
                return;
        case T_UNBIND_REQ:
                if (ue->ue_state != TS_IDLE) {
                        udp_errack(q, mp, prim, TOUTSTATE, 0);
                        return;
                }
                ue->ue_state = TS_UNBND;
                ue->ue_conn = 0;
                udp_okack(q, mp, prim);
                return;
        case T_CONN_REQ:
                udp_connect(q, mp);
                return;
        case T_DISCON_REQ:
                if (!ue->ue_conn) {
                        udp_errack(q, mp, prim, TOUTSTATE, 0);
                        return;
                }
                ue->ue_conn = 0;
                udp_okack(q, mp, prim);
                return;
        case T_UNITDATA_REQ:
                udp_unitdata(q, mp);
                return;
        case T_OPTMGMT_REQ:
                tpi_optmgmt(q, mp, udp_optfn, ue);
                return;
        default:
                udp_errack(q, mp, prim, TNOTSUPPORT, 0);
                return;
        }
}

/* The most specific receiver wins, connected before a local binding. */
static void
udp_deliver(struct udp_stack *stack, const union inet_sockaddr *src,
    const union inet_sockaddr *dst, size_t hlen, mblk_t *mp, int bcast,
    struct ip6_datagram *info)
{
        struct udp_ep *best = NULL;
        struct T_unitdata_ind ind;
        size_t size = udp_addrsize(stack);
        int score = -1;

        for (struct udp_ep *ue = stack->us_eps; ue != NULL; ue = ue->ue_next) {
                int match;

                if (ue->ue_state != TS_IDLE ||
                    ue->ue_local.sin.sin_port != dst->sin.sin_port ||
                    (!udp_any(&ue->ue_local) && !udp_sameaddr(&ue->ue_local, dst)) ||
                    (ue->ue_conn && (!udp_sameaddr(&ue->ue_peer, src) ||
                    ue->ue_peer.sin.sin_port != src->sin.sin_port)))
                        continue;
                match = !udp_any(&ue->ue_local) + 2 * ue->ue_conn;
                if (match > score) {
                        score = match;
                        best = ue;
                }
        }
        if (best == NULL) {
                mblk_t *cp;
                struct ip_ctl ic = { IPCTL_UNREACH, ICMP_UNREACH_PORT, 0 };
                size_t ctlsz = info != NULL ? sizeof(*info) : sizeof(ic);

                if (bcast || stack->us_lower == NULL ||
                    (cp = allocb(ctlsz, BPRI_MED)) == NULL) {
                        freemsg(mp);
                        return;
                }
                DB_TYPE(cp) = M_CTL;
                if (info != NULL) {
                        info->id_error = IP6_PORT_UNREACH;
                        memcpy(cp->b_wptr, info, ctlsz);
                } else {
                        memcpy(cp->b_wptr, &ic, ctlsz);
                }
                cp->b_wptr += ctlsz;
                cp->b_cont = mp;
                (void)putnext(stack->us_lower, cp);
                return;
        }
        memset(&ind, 0, sizeof(ind));
        ind.PRIM_type = T_UNITDATA_IND;
        ind.SRC_length = size;
        ind.SRC_offset = sizeof(ind);
        mp->b_rptr += hlen + UDP_HLEN;

        for (struct udp_ep *ue = bcast ? stack->us_eps : best; ue != NULL;
            ue = bcast ? ue->ue_next : NULL) {
                mblk_t *imp, *dp;

                if (bcast && (ue->ue_state != TS_IDLE ||
                    ue->ue_local.sin.sin_port != dst->sin.sin_port ||
                    !udp_any(&ue->ue_local) || (ue->ue_conn &&
                    (!udp_sameaddr(&ue->ue_peer, src) ||
                    ue->ue_peer.sin.sin_port != src->sin.sin_port))))
                        continue;
                if (!canputnext(ue->ue_rq) ||
                    (imp = allocb(sizeof(ind) + size, BPRI_MED)) == NULL)
                        continue;
                if ((dp = dupmsg(mp)) == NULL) {
                        freeb(imp);
                        continue;
                }
                DB_TYPE(imp) = M_PROTO;
                memcpy(imp->b_wptr, &ind, sizeof(ind));
                memcpy(imp->b_wptr + sizeof(ind), src, size);
                imp->b_wptr += sizeof(ind) + size;
                imp->b_cont = dp;
                (void)putnext(ue->ue_rq, imp);
        }
        freemsg(mp);
}

/* A datagram from IPv4, its IP header first. */
static void
udp_input(mblk_t *mp)
{
        union inet_sockaddr src = { .sin.sin_family = AF_INET };
        union inet_sockaddr dst = { .sin.sin_family = AF_INET };
        size_t hlen, len, ulen;
        struct ip *ip;
        uint8_t *uh;

        if (!pullupmsg(mp, IP_MINHLEN))
                goto drop;
        ip = (struct ip *)mp->b_rptr;
        hlen = IP_HLEN(ip);
        len = msgdsize(mp);
        if (hlen < IP_MINHLEN || len < hlen + UDP_HLEN ||
            !pullupmsg(mp, (ssize_t)(hlen + UDP_HLEN)))
                goto drop;
        ip = (struct ip *)mp->b_rptr;
        uh = mp->b_rptr + hlen;
        ulen = (size_t)uh[4] << 8 | uh[5];
        if (ulen < UDP_HLEN || ulen > len - hlen)
                goto drop;
        if (ulen < len - hlen)
                (void)adjmsg(mp, -(ssize_t)(len - hlen - ulen));
        src.sin.sin_addr.s_addr = ip->ip_src;
        dst.sin.sin_addr.s_addr = ip->ip_dst;
        if ((uh[6] != 0 || uh[7] != 0) &&
            (mp->b_offload & (MSGO_CKVALID | MSGO_CKPART)) == 0 &&
            in_fold(in_sum(mp, hlen, ulen,
            in_pseudo(ip->ip_src, ip->ip_dst, IPPROTO_UDP, ulen))) != 0)
                goto drop;
        memcpy(&src.sin.sin_port, uh, 2);
        memcpy(&dst.sin.sin_port, uh + 2, 2);
        udp_deliver(&udp4, &src, &dst, hlen, mp,
            ip->ip_dst == INADDR_BROADCAST, NULL);
        return;
drop:
        freemsg(mp);
}

static void
udp_error(struct udp_stack *stack, const union inet_sockaddr *src,
    const union inet_sockaddr *dst, int error)
{
        size_t size = udp_addrsize(stack);

        for (struct udp_ep *ue = stack->us_eps; ue != NULL; ue = ue->ue_next) {
                struct T_uderror_ind ind;
                mblk_t *ep;

                if (ue->ue_state != TS_IDLE || !ue->ue_conn ||
                    ue->ue_local.sin.sin_port != src->sin.sin_port ||
                    ue->ue_peer.sin.sin_port != dst->sin.sin_port ||
                    !udp_sameaddr(&ue->ue_peer, dst) ||
                    (!udp_any(&ue->ue_local) &&
                    !udp_sameaddr(&ue->ue_local, src)))
                        continue;
                if (!canputnext(ue->ue_rq) || (ep = allocb(sizeof(ind) + size,
                    BPRI_MED)) == NULL)
                        break;
                memset(&ind, 0, sizeof(ind));
                ind.PRIM_type = T_UDERROR_IND;
                ind.DEST_length = size;
                ind.DEST_offset = sizeof(ind);
                ind.ERROR_type = error;
                DB_TYPE(ep) = M_PROTO;
                memcpy(ep->b_wptr, &ind, sizeof(ind));
                memcpy(ep->b_wptr + sizeof(ind), dst, size);
                ep->b_wptr += sizeof(ind) + size;
                (void)putnext(ue->ue_rq, ep);
                break;
        }
}

static void
udp6_input(mblk_t *mp)
{
        union inet_sockaddr src = { .sin6.sin6_family = AF_INET6 };
        union inet_sockaddr dst = { .sin6.sin6_family = AF_INET6 };
        struct ip6_datagram info;
        mblk_t *dp = mp->b_cont;
        const uint8_t *ip, *uh;
        size_t hlen, len;

        if (MBLKL(mp) != sizeof(info) || dp == NULL)
                goto drop;
        memcpy(&info, mp->b_rptr, sizeof(info));
        hlen = info.id_offset;
        len = msgdsize(dp);
        if (hlen < IP6_BASELEN || hlen > len || len - hlen < UDP_HLEN ||
            !pullupmsg(dp, hlen + UDP_HLEN))
                goto drop;
        ip = dp->b_rptr;
        uh = ip + hlen;
        memcpy(src.sin6.sin6_addr.s6_addr, ip + 8, 16);
        memcpy(dst.sin6.sin6_addr.s6_addr, ip + 24, 16);
        memcpy(&src.sin6.sin6_port, uh, 2);
        memcpy(&dst.sin6.sin6_port, uh + 2, 2);
        if (in6_linklocal(&src.sin6.sin6_addr))
                src.sin6.sin6_scope_id = info.id_scope;
        if (in6_linklocal(&dst.sin6.sin6_addr))
                dst.sin6.sin6_scope_id = info.id_scope;
        if (info.id_error != 0) {
                if (info.id_error > 0)
                        udp_error(&udp6, &src, &dst, info.id_error);
                goto drop;
        }
        freeb(mp);
        udp_deliver(&udp6, &src, &dst, hlen, dp, 0, &info);
        return;
drop:
        freemsg(mp);
}

/* --- The streams. --- */

static int
udp_open(queue_t *q, dev_t *devp __unused, int flag __unused, int sflag,
    struct cred *cr)
{
        struct udp_ep *ue;

        if (sflag != CLONEOPEN)
                return ENXIO;
        ue = kmem_zalloc(sizeof(*ue), KM_SLEEP);
        ue->ue_rq = q;
        ue->ue_state = TS_UNBND;
        ue->ue_priv = CRED_ISROOT(cr);
        ue->ue_sndbuf = UDP_SNDBUF;
        ue->ue_rcvbuf = UDP_RCVBUF;
        ue->ue_stack = q->q_qinfo == &udp6_urinit ? &udp6 : &udp4;
        ue->ue_next = ue->ue_stack->us_eps;
        ue->ue_stack->us_eps = ue;
        q->q_ptr = WR(q)->q_ptr = ue;
        udp_sethiwat(ue);
        return 0;
}

static int
udp_close(queue_t *q, int flag __unused, struct cred *cr __unused)
{
        struct udp_ep *ue = q->q_ptr, **link;

        for (link = &ue->ue_stack->us_eps; *link != NULL; link = &(*link)->ue_next)
                if (*link == ue) {
                        *link = ue->ue_next;
                        break;
                }
        kmem_free(ue, sizeof(*ue));
        q->q_ptr = WR(q)->q_ptr = NULL;
        return 0;
}

/* Ask the IP stream just linked for the datagrams of protocol 17. */
static void
udp_bindproto(struct udp_stack *stack)
{
        struct iocblk *ioc;
        int32_t proto = IPPROTO_UDP;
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
        ioc->ioc_cmd = stack == &udp6 ? IP6_BINDPROTO : IP_BINDPROTO;
        ioc->ioc_cr = kcred;
        ioc->ioc_count = sizeof(proto);
        mp->b_wptr += sizeof(*ioc);
        memcpy(dp->b_wptr, &proto, sizeof(proto));
        dp->b_wptr += sizeof(proto);
        mp->b_cont = dp;
        (void)putnext(stack->us_lower, mp);
}

static void
udp_ioctl(queue_t *q, mblk_t *mp)
{
        struct udp_ep *ue = q->q_ptr;
        struct udp_stack *stack = ue->ue_stack;
        struct iocblk *ioc = (struct iocblk *)mp->b_rptr;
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
                else if (stack->us_lower != NULL)
                        error = EBUSY;          /* one IP stream */
                if (error != 0)
                        break;
                stack->us_lower = lb->l_qbot;
                stack->us_muxid = lb->l_index;
                udp_bindproto(stack);
                break;
        case I_UNLINK:
        case I_PUNLINK:
                if (lb == NULL)
                        error = EINVAL;
                else if (stack->us_lower != NULL && lb->l_index == stack->us_muxid)
                        stack->us_lower = NULL;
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
udp_uwput(queue_t *q, mblk_t *mp)
{
        struct udp_ep *ue = q->q_ptr;

        switch (DB_TYPE(mp)) {
        case M_PROTO:
        case M_PCPROTO:
                udp_tpi(q, mp);
                return 0;
        case M_DATA:
                /* write(2): to the peer, if there is one. */
                if (ue->ue_state == TS_IDLE && ue->ue_conn)
                        udp_output(ue, &ue->ue_peer, mp);
                else
                        freemsg(mp);
                return 0;
        case M_IOCTL:
                udp_ioctl(q, mp);
                return 0;
        case M_FLUSH:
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

/*
 * An ICMP error from IP (IPCTL_ICMPERR) about a datagram of ours: to
 * the endpoint connected to where it went, as a T_UDERROR_IND, which the
 * socket's next call reports; an endpoint not connected hears nothing
 * (RFC 1122 4.1.3.3 leaves it to the application; the sockets of the
 * BSDs and others tell only a connected one). Port and protocol
 * unreachable are ECONNREFUSED; the other unreachables, EHOSTUNREACH
 * (ENETUNREACH for a network). Time exceeded and parameter problems
 * are passed over, as is a need-frag: UDP leaves fragmenting to IP.
 * Frees mp.
 */
static void
udp_icmp(mblk_t *mp)
{
        struct ip_ctl ic;
        mblk_t *dp = mp->b_cont;
        const struct ip *ip;
        const uint8_t *uh;
        union inet_sockaddr src = { .sin.sin_family = AF_INET };
        union inet_sockaddr dst = { .sin.sin_family = AF_INET };
        int error;

        if (MBLKL(mp) < sizeof(ic) || dp == NULL ||
            !pullupmsg(dp, -1) || MBLKL(dp) < IP_MINHLEN)
                goto drop;
        memcpy(&ic, mp->b_rptr, sizeof(ic));
        ip = (const struct ip *)dp->b_rptr;
        if (ic.ic_cmd != IPCTL_ICMPERR || ip->ip_p != IPPROTO_UDP ||
            MBLKL(dp) < (size_t)IP_HLEN(ip) + UDP_HLEN ||
            (ic.ic_arg >> 8) != ICMP_UNREACH)
                goto drop;
        switch (ic.ic_arg & 0xff) {
        case ICMP_UNREACH_PROTOCOL:
        case ICMP_UNREACH_PORT:
                error = ECONNREFUSED;
                break;
        case ICMP_UNREACH_NEEDFRAG:
                goto drop;
        case 0:                         /* the network */
                error = ENETUNREACH;
                break;
        default:
                error = EHOSTUNREACH;
                break;
        }
        uh = dp->b_rptr + IP_HLEN(ip);
        memcpy(&src.sin.sin_port, uh, 2);
        memcpy(&dst.sin.sin_port, uh + 2, 2);
        src.sin.sin_addr.s_addr = ip->ip_src;
        dst.sin.sin_addr.s_addr = ip->ip_dst;
        udp_error(&udp4, &src, &dst, error);
drop:
        freemsg(mp);
}

/* Up from the IP stream. */
static int
udp_lrput(queue_t *q, mblk_t *mp)
{
        struct udp_stack *stack = q->q_qinfo == &udp6_lrinit ? &udp6 : &udp4;

        switch (DB_TYPE(mp)) {
        case M_DATA:
                if (stack == &udp4 && WR(q) == stack->us_lower)
                        udp_input(mp);
                else
                        freemsg(mp);
                return 0;
        case M_CTL:
                if (WR(q) != stack->us_lower)
                        freemsg(mp);
                else if (stack == &udp6)
                        udp6_input(mp);
                else
                        udp_icmp(mp);
                return 0;
        case M_IOCNAK:
                printf("udp: IP refused protocol %d\n", IPPROTO_UDP);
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
                freemsg(mp);            /* the IOCACK, among others */
                return 0;
        }
}

static int
udp_lwput(queue_t *q, mblk_t *mp)
{
        (void)putnext(q, mp);
        return 0;
}
