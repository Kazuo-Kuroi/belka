/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#include <sys/param.h>
#include <sys/systm.h>

#include <netinet/in.h>
#include <netinet/ip_var.h>
#include <netinet/spf_state.h>

#define SPF_UDP_TIME    (60 * HZ)
#define SPF_SYN_TIME    (30 * HZ)
#define SPF_OPEN_TIME   (24 * 60 * 60 * HZ)
#define SPF_HALF_TIME   (15 * 60 * HZ)
#define SPF_FIN_TIME    (120 * HZ)
#define SPF_TCP_MIN     20
#define SPF_TCP_MAX     60
#define SPF_UDP_LEN     8
#define SPF_FIN         0x01
#define SPF_SYN         0x02
#define SPF_RST         0x04
#define SPF_ACK         0x10
#define SPF_TCP_CTL     (SPF_FIN | SPF_SYN | SPF_RST | SPF_ACK)
#define SPF_NO_SCALE    0xff

enum spf_tcp_phase { SPF_SYN_SENT, SPF_SYN_REPLIED, SPF_ESTABLISHED };

int
spf_flow_half_open(const struct spf_flow *f)
{
        return f->sf_key.sk_proto == IPPROTO_TCP && f->sf_phase != SPF_ESTABLISHED;
}

/*
 * Both directions hash to the same set. Ports and link IDs participate
 * in the keyed hash along with the addresses. With no expired entry in
 * the set, the slot offered for a new flow is its half-open TCP entry
 * nearest expiry, if it has one: a flood of opening SYNs then competes
 * only with other unfinished handshakes, never with established flows.
 */
struct spf_flow *
spf_flow_find(struct spf_flows *table, const uint8_t *secret,
    const struct spf_key *key, uint64_t now, struct spf_flow **free_slot,
    int *reverse)
{
        uint64_t h = siphash24(secret, &key->sk_end[0], sizeof(key->sk_end[0])) ^
            siphash24(secret, &key->sk_end[1], sizeof(key->sk_end[1]));
        struct spf_flow *set =
            table->st_bucket[(h ^ key->sk_proto) % table->st_sets];
        struct spf_flow *victim = NULL;

        *free_slot = NULL;
        for (unsigned int i = 0; i < SPF_FLOW_WAYS; i++) {
                struct spf_flow *f = &set[i];

                if (f->sf_until <= now) {
                        if (*free_slot == NULL)
                                *free_slot = f;
                        continue;
                }
                if (table->st_evict && spf_flow_half_open(f) &&
                    (victim == NULL || f->sf_until < victim->sf_until))
                        victim = f;
                if (f->sf_key.sk_proto != key->sk_proto)
                        continue;
                for (unsigned int j = 0; j < 2; j++)
                        if (memcmp(&key->sk_end[0], &f->sf_key.sk_end[j],
                            sizeof(key->sk_end[0])) == 0 &&
                            memcmp(&key->sk_end[1], &f->sf_key.sk_end[j ^ 1],
                            sizeof(key->sk_end[1])) == 0) {
                                *reverse = j;
                                return f;
                        }
        }
        if (*free_slot == NULL)
                *free_slot = victim;
        return NULL;
}

int
spf_read_bytes(const mblk_t *mp, size_t off, void *buf, size_t need)
{
        uint8_t *dst = buf;

        for (; mp != NULL && need != 0; mp = mp->b_cont) {
                size_t len = MBLKL(mp);

                if (off >= len) {
                        off -= len;
                        continue;
                }
                len -= off;
                if (len > need)
                        len = need;
                memcpy(dst, mp->b_rptr + off, len);
                dst += len;
                need -= len;
                off = 0;
        }
        return need == 0;
}

static uint16_t
spf_get16(const uint8_t *p)
{
        return (uint16_t)(p[0] << 8 | p[1]);
}

static uint32_t
spf_get32(const uint8_t *p)
{
        return (uint32_t)spf_get16(p) << 16 | spf_get16(p + 2);
}

static int
spf_tcp_options(struct spf_segment *seg, const uint8_t *opt, size_t len)
{
        while (len != 0 && opt[0] != 0) {
                size_t skip = opt[0] == 1 ? 1 : len >= 2 ? opt[1] : 0;

                if (skip == 0 || skip > len || (opt[0] != 1 && skip < 2))
                        return 0;
                if (opt[0] == 3 && (seg->sg_flags & SPF_SYN) != 0) {
                        if (skip != 3 || seg->sg_scale != SPF_NO_SCALE)
                                return 0;
                        seg->sg_scale = opt[2] > 14 ? 14 : opt[2];
                }
                opt += skip;
                len -= skip;
        }
        return 1;
}

/*
 * Validate a segment's lengths, and its checksum when it can open, end,
 * or reset a state: a flow's first packet (f is NULL), a TCP segment
 * before the handshake is done, and any carrying SYN, FIN, or RST. The
 * other segments of a known flow only refresh its timer and move its
 * sequence edges within the bounds spf_flow_step() enforces, so the
 * bulk of the traffic is not summed here as well as by TCP or UDP. The
 * checksum guards against corruption only: a sender that means harm
 * computes a valid one.
 */
int
spf_segment_read(const mblk_t *mp, size_t off, size_t end, unsigned int af,
    uint8_t proto, const struct spf_flow *f, struct spf_segment *seg)
{
        uint8_t header[SPF_TCP_MAX];
        size_t min = proto == IPPROTO_TCP ? SPF_TCP_MIN : SPF_UDP_LEN;
        size_t len, hlen;
        uint32_t sum;

        if (off > end || end - off < min ||
            !spf_read_bytes(mp, off, header, min))
                return 0;
        len = end - off;
        if (proto == IPPROTO_UDP) {
                hlen = spf_get16(header + 4);
                if (hlen < SPF_UDP_LEN || hlen > len ||
                    (af == 6 && hlen != len))
                        return 0;
                len = hlen;
                if (spf_get16(header + 6) == 0)
                        return af == 4;
        } else {
                hlen = (size_t)(header[12] >> 4) * 4;
                if (hlen < SPF_TCP_MIN || hlen > len)
                        return 0;
                seg->sg_seq = spf_get32(header + 4);
                seg->sg_ack = spf_get32(header + 8);
                seg->sg_flags = header[13] & SPF_TCP_CTL;
                seg->sg_window = spf_get16(header + 14);
                seg->sg_data = (uint32_t)(len - hlen);
                seg->sg_scale = SPF_NO_SCALE;
                if (hlen > SPF_TCP_MIN &&
                    (!spf_read_bytes(mp, off + SPF_TCP_MIN,
                    header + SPF_TCP_MIN, hlen - SPF_TCP_MIN) ||
                    !spf_tcp_options(seg, header + SPF_TCP_MIN,
                    hlen - SPF_TCP_MIN)))
                        return 0;
        }
        if (f != NULL && (proto == IPPROTO_UDP ||
            (f->sf_phase == SPF_ESTABLISHED &&
            (seg->sg_flags & (SPF_SYN | SPF_FIN | SPF_RST)) == 0)))
                return 1;
        /* Ours with the checksum still to finish, or a driver checked it. */
        if ((mp->b_offload & (MSGO_CKPART | MSGO_CKVALID)) != 0)
                return 1;
        sum = in_sum(mp, af == 4 ? 12 : 8, af == 4 ? 8 : 32,
            (uint32_t)len + proto);
        return in_fold(in_sum(mp, off, len, sum)) == 0;
}

static int
spf_seq_lt(uint32_t a, uint32_t b)
{
        return (a - b) > INT32_MAX;
}

static void
spf_syn(struct spf_peer *p, const struct spf_segment *s)
{
        p->sp_isn = s->sg_seq;
        p->sp_sent = s->sg_seq + 1;
        p->sp_ack = s->sg_seq;
        p->sp_scale = s->sg_scale;
}

static void
spf_window(struct spf_peer *p, uint32_t ack, uint32_t win)
{
        if (spf_seq_lt(p->sp_ack, ack))
                p->sp_ack = ack;
        if (spf_seq_lt(p->sp_edge, ack + win))
                p->sp_edge = ack + win;
        if (p->sp_maxwin < win)
                p->sp_maxwin = win;
}

int
spf_flow_start(struct spf_flow *f, const struct spf_key *key,
    const struct spf_segment *s, uint64_t now)
{
        if (key->sk_proto == IPPROTO_TCP &&
            (s->sg_flags != SPF_SYN || s->sg_data != 0))
                return 0;
        memset(f, 0, sizeof(*f));
        f->sf_key = *key;
        if (key->sk_proto == IPPROTO_UDP) {
                f->sf_until = now + SPF_UDP_TIME;
        } else {
                spf_syn(&f->sf_peer[0], s);
                f->sf_peer[1].sp_maxwin = s->sg_window;
                f->sf_phase = SPF_SYN_SENT;
                f->sf_until = now + SPF_SYN_TIME;
        }
        return 1;
}

/* SYN and SYN/ACK retransmissions keep the initial sequence space. */
static int
spf_handshake(struct spf_flow *f, const struct spf_segment *s, int rev,
    uint64_t now)
{
        struct spf_peer *first = &f->sf_peer[0], *reply = &f->sf_peer[1];

        if (!rev && s->sg_flags == SPF_SYN && s->sg_data == 0 &&
            s->sg_seq == first->sp_isn)
                return s->sg_scale == first->sp_scale;
        if (!rev && f->sf_phase == SPF_SYN_REPLIED &&
            (s->sg_flags == SPF_RST || s->sg_flags == (SPF_RST | SPF_ACK)) &&
            s->sg_seq == first->sp_sent && s->sg_data == 0 &&
            ((s->sg_flags & SPF_ACK) == 0 || s->sg_ack == reply->sp_sent)) {
                f->sf_until = now;
                return 1;
        }
        if (rev && s->sg_flags == (SPF_RST | SPF_ACK) &&
            s->sg_ack == first->sp_sent && s->sg_data == 0) {
                f->sf_until = now;
                return 1;
        }
        if (!rev || s->sg_flags != (SPF_SYN | SPF_ACK) || s->sg_data != 0 ||
            s->sg_ack != first->sp_sent)
                return 0;
        if (f->sf_phase == SPF_SYN_REPLIED)
                return s->sg_seq == reply->sp_isn &&
                    s->sg_scale == reply->sp_scale;

        spf_syn(reply, s);
        first->sp_ack = s->sg_ack;
        first->sp_edge = s->sg_ack + s->sg_window;
        first->sp_maxwin = s->sg_window;
        reply->sp_edge = reply->sp_sent + reply->sp_maxwin;
        f->sf_phase = SPF_SYN_REPLIED;
        return 1;
}

static int
spf_tcp_data(struct spf_flow *f, const struct spf_segment *s, int rev,
    uint64_t now)
{
        struct spf_peer *sender = &f->sf_peer[rev], *peer = &f->sf_peer[rev ^ 1];
        uint32_t end = s->sg_seq + s->sg_data + ((s->sg_flags & SPF_FIN) != 0);
        uint32_t win = s->sg_window;
        uint32_t slack = sender->sp_maxwin == 0 ? 1 : sender->sp_maxwin;
        uint32_t ackslack = peer->sp_maxwin == 0 ? 1 : peer->sp_maxwin;
        uint32_t edge = sender->sp_edge;
        int final_ack = f->sf_phase == SPF_SYN_REPLIED;

        if (final_ack && (rev || s->sg_ack != peer->sp_sent ||
            s->sg_seq != sender->sp_sent))
                return 0;
        /*
         * The receiver takes a reset only at the next sequence number it
         * expects. The filter sees that number only to within the sender's
         * unacknowledged data, so it accepts a reset anywhere from the
         * last acknowledgment to the end of what was sent, and an ACK on
         * it within the same span of the receiver's own data.
         */
        if ((s->sg_flags & SPF_RST) != 0) {
                if (final_ack || (s->sg_flags & (SPF_FIN | SPF_SYN)) != 0 ||
                    s->sg_data != 0 ||
                    s->sg_seq - sender->sp_ack >
                    sender->sp_sent - sender->sp_ack ||
                    ((s->sg_flags & SPF_ACK) != 0 &&
                    s->sg_ack - peer->sp_ack > peer->sp_sent - peer->sp_ack))
                        return 0;
                f->sf_until = now;
                return 1;
        }
        if ((s->sg_flags & (SPF_SYN | SPF_ACK)) != SPF_ACK ||
            s->sg_ack - (peer->sp_ack - ackslack) >
            peer->sp_sent - (peer->sp_ack - ackslack))
                return 0;
        /* A zero-window sender may send a one-byte probe. */
        if (edge == sender->sp_ack && s->sg_data == 1 &&
            (s->sg_flags & SPF_FIN) == 0)
                edge++;
        if (s->sg_seq - (sender->sp_ack - slack) >
            edge - (sender->sp_ack - slack) ||
            end - (sender->sp_ack - slack) > edge - (sender->sp_ack - slack) ||
            (sender->sp_closed && spf_seq_lt(sender->sp_fin, end)))
                return 0;
        if ((s->sg_flags & SPF_FIN) != 0) {
                if (sender->sp_closed ? end != sender->sp_fin :
                    spf_seq_lt(end, sender->sp_sent))
                        return 0;
                sender->sp_closed = 1;
                sender->sp_fin = end;
        }
        if (spf_seq_lt(sender->sp_sent, end))
                sender->sp_sent = end;
        if (sender->sp_scale != SPF_NO_SCALE && peer->sp_scale != SPF_NO_SCALE)
                win <<= sender->sp_scale;
        spf_window(peer, s->sg_ack, win);
        f->sf_phase = SPF_ESTABLISHED;
        if (sender->sp_closed && peer->sp_closed)
                f->sf_until = now + SPF_FIN_TIME;
        else if (sender->sp_closed || peer->sp_closed)
                f->sf_until = now + SPF_HALF_TIME;
        else
                f->sf_until = now + SPF_OPEN_TIME;
        return 1;
}

/* The caller applies this copy only after every hook on the path passes. */
int
spf_flow_step(struct spf_flow *f, const struct spf_segment *s, int rev,
    uint64_t now)
{
        if (f->sf_key.sk_proto == IPPROTO_UDP) {
                f->sf_until = now + SPF_UDP_TIME;
                return 1;
        }
        if (f->sf_phase == SPF_SYN_SENT ||
            (f->sf_phase == SPF_SYN_REPLIED &&
            (s->sg_flags & (SPF_SYN | SPF_RST)) != 0))
                return spf_handshake(f, s, rev, now);
        /* The handshake's last ACK may have been lost after this hook. */
        if (f->sf_phase == SPF_ESTABLISHED && rev &&
            s->sg_flags == (SPF_SYN | SPF_ACK) && s->sg_data == 0)
                return s->sg_seq == f->sf_peer[1].sp_isn &&
                    s->sg_scale == f->sf_peer[1].sp_scale &&
                    s->sg_ack == f->sf_peer[0].sp_isn + 1;
        return spf_tcp_data(f, s, rev, now);
}
