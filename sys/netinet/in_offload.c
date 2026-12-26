/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-25
 * SPDX-License-Identifier: MIT
 */

/*
 * Checksum finishing and TCP segmentation in software, for datagrams
 * that leave by a driver without the offload IP left them for, or that
 * are fragmented. A partial checksum field holds the folded
 * pseudo-header sum; summing the transport header and data with it in
 * place, and complementing, gives the checksum. A segment cut from a
 * large one copies the IP and TCP headers and shares the data blocks
 * (dupb); each piece but the last loses FIN and PSH, and each but the
 * first CWR, as a device cutting it would do.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/stream.h>
#include <sys/systm.h>

#include <netinet/in.h>
#include <netinet/in_offload.h>
#include <netinet/ip.h>
#include <netinet/ip_var.h>

#define TH_FIN  0x01
#define TH_PSH  0x08
#define TH_CWR  0x80

uint16_t
in_partial(uint32_t sum)
{
        while ((sum >> 16) != 0)
                sum = (sum & 0xffff) + (sum >> 16);
        return (uint16_t)sum;
}

int
in_cksum_finish(mblk_t *mp, size_t off, uint8_t proto)
{
        size_t field = off + (proto == IPPROTO_UDP ? 6 : 16);
        size_t len = msgdsize(mp);
        uint16_t sum;

        if (len < field + 2 || !pullupmsg(mp, (ssize_t)(field + 2)))
                return -1;
        sum = in_fold(in_sum(mp, off, len - off, 0));
        if (sum == 0 && proto == IPPROTO_UDP)
                sum = 0xffff;
        mp->b_rptr[field] = (uint8_t)(sum >> 8);
        mp->b_rptr[field + 1] = (uint8_t)sum;
        mp->b_offload &= (unsigned short)~MSGO_CKPART;
        return 0;
}

/* len bytes of mp from byte off, sharing its blocks; NULL if none. */
static mblk_t *
in_dupslice(mblk_t *mp, size_t off, size_t len)
{
        mblk_t *head = NULL, **tail = &head;

        for (; mp != NULL && len > 0; mp = mp->b_cont) {
                size_t n = MBLKL(mp);
                mblk_t *bp;

                if (off >= n) {
                        off -= n;
                        continue;
                }
                if ((bp = dupb(mp)) == NULL) {
                        freemsg(head);
                        return NULL;
                }
                bp->b_offload = bp->b_mss = 0;
                bp->b_rptr += off;
                n -= off;
                off = 0;
                if (n > len)
                        n = len;
                bp->b_wptr = bp->b_rptr + n;
                len -= n;
                *tail = bp;
                tail = &bp->b_cont;
        }
        return head;
}

mblk_t *
in_segment(mblk_t *mp, size_t iphl, int v6, int partial)
{
        mblk_t *list = NULL, **tail = &list;
        size_t mss = mp->b_mss, thl, data, hl;
        uint8_t hdr[60 + 60];
        uint32_t seq;
        uint16_t id;

        if (mss == 0 || !pullupmsg(mp, (ssize_t)(iphl + 20)))
                goto fail;
        thl = (size_t)(mp->b_rptr[iphl + 12] >> 4) * 4;
        hl = iphl + thl;
        if (thl < 20 || hl > sizeof(hdr) || msgdsize(mp) < hl ||
            !pullupmsg(mp, (ssize_t)hl))
                goto fail;
        memcpy(hdr, mp->b_rptr, hl);
        data = msgdsize(mp) - hl;
        seq = (uint32_t)hdr[iphl + 4] << 24 | (uint32_t)hdr[iphl + 5] << 16 |
            (uint32_t)hdr[iphl + 6] << 8 | hdr[iphl + 7];
        id = (uint16_t)(hdr[4] << 8 | hdr[5]);
        for (size_t off = 0; off < data; off += mss) {
                size_t n = data - off < mss ? data - off : mss;
                int first = off == 0, last = off + n == data;
                uint32_t s = seq + (uint32_t)off, pseudo;
                uint16_t p;
                uint8_t *ip, *th;
                mblk_t *hp;

                if ((hp = allocb(hl, BPRI_MED)) == NULL ||
                    (hp->b_cont = in_dupslice(mp, hl + off, n)) == NULL) {
                        if (hp != NULL)
                                freeb(hp);
                        goto fail;
                }
                memcpy(hp->b_wptr, hdr, hl);
                hp->b_wptr += hl;
                ip = hp->b_rptr;
                th = ip + iphl;
                if (v6) {
                        ip[4] = (uint8_t)((thl + n) >> 8);
                        ip[5] = (uint8_t)(thl + n);
                } else {
                        struct ip *ip4 = (struct ip *)ip;
                        uint16_t this = (uint16_t)(id + off / mss);

                        ip4->ip_len = htons((uint16_t)(hl + n));
                        ip[4] = (uint8_t)(this >> 8);
                        ip[5] = (uint8_t)this;
                        ip4->ip_sum = 0;
                        ip4->ip_sum = htons(in_cksum(hp, iphl));
                }
                th[4] = (uint8_t)(s >> 24);
                th[5] = (uint8_t)(s >> 16);
                th[6] = (uint8_t)(s >> 8);
                th[7] = (uint8_t)s;
                if (!last)
                        th[13] &= (uint8_t)~(TH_FIN | TH_PSH);
                if (!first)
                        th[13] &= (uint8_t)~TH_CWR;
                if (v6)
                        pseudo = in_sum(hp, 8, 32,
                            (uint32_t)(thl + n) + IPPROTO_TCP);
                else
                        pseudo = in_pseudo(((struct ip *)ip)->ip_src,
                            ((struct ip *)ip)->ip_dst, IPPROTO_TCP, thl + n);
                p = in_partial(pseudo);
                th[16] = (uint8_t)(p >> 8);
                th[17] = (uint8_t)p;
                hp->b_offload = MSGO_CKPART;
                if (!partial)
                        (void)in_cksum_finish(hp, iphl, IPPROTO_TCP);
                *tail = hp;
                tail = &hp->b_next;
        }
        freemsg(mp);
        return list;
fail:
        while (list != NULL) {
                mblk_t *next = list->b_next;

                list->b_next = NULL;
                freemsg(list);
                list = next;
        }
        freemsg(mp);
        return NULL;
}
