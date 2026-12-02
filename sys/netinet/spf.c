/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#include <machine/atomic.h>
#include <sys/errno.h>
#include <sys/spinlock.h>
#include <sys/systm.h>

#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip6_ext.h>
#include <netinet/spf_var.h>
#include <netinet/spf_rules.h>

struct spf_policy {
        struct spf_config       sp_config;
        unsigned int            sp_refs;
        volatile uint64_t       sp_fallback;
        volatile uint64_t       sp_matches[SPF_MAX_RULES];
};

struct spf_packet {
        const uint8_t   *pk_src;
        const uint8_t   *pk_dst;
        uint8_t         pk_l4[4];
        unsigned int    pk_have;
        unsigned int    pk_family;
        unsigned int    pk_proto;
        int             pk_fragment;
};

static struct spinlock spf_lock = SPINLOCK_INITIALIZER("spf");
/*
 * One active slot, at most one retired reader per IP family, and a slot
 * for the next load. Readers never run allocation or reclamation code.
 */
static struct spf_policy spf_slots[4];
static struct spf_policy *spf_active;
static volatile uint32_t spf_enabled;

static struct spf_policy *
spf_hold(void)
{
        struct spf_policy *p;
        int s;

        if (atomic_load_32(&spf_enabled) == 0)
                return NULL;
        s = spin_lock(&spf_lock);
        p = spf_active;
        if (p != NULL)
                p->sp_refs++;
        spin_unlock(&spf_lock, s);
        return p;
}

static void
spf_release(struct spf_policy *p)
{
        int s = spin_lock(&spf_lock);

        p->sp_refs--;
        spin_unlock(&spf_lock, s);
}

int
spf_replace(const struct spf_config *cfg)
{
        struct spf_policy *p = NULL, *old;
        int s;

        if (cfg->sc_version != SPF_VERSION || cfg->sc_count > SPF_MAX_RULES ||
            cfg->sc_default > SPF_BLOCK || cfg->sc_pad != 0 ||
            (cfg->sc_default == SPF_DISABLED && cfg->sc_count != 0))
                return EINVAL;
        for (unsigned int i = 0; i < cfg->sc_count; i++)
                if (!spf_rule_valid(&cfg->sc_rules[i]))
                        return EINVAL;
        if (cfg->sc_default != SPF_DISABLED) {
                s = spin_lock(&spf_lock);
                for (size_t i = 0; i < sizeof(spf_slots) / sizeof(*spf_slots);
                    i++) {
                        if (spf_slots[i].sp_refs == 0) {
                                p = &spf_slots[i];
                                p->sp_refs = 1;
                                break;
                        }
                }
                spin_unlock(&spf_lock, s);
                if (p == NULL)
                        return EBUSY;
                p->sp_config.sc_default = cfg->sc_default;
                p->sp_config.sc_count = cfg->sc_count;
                p->sp_fallback = 0;
                for (unsigned int i = 0; i < cfg->sc_count; i++) {
                        p->sp_config.sc_rules[i] = cfg->sc_rules[i];
                        p->sp_matches[i] = 0;
                }
        }
        s = spin_lock(&spf_lock);
        old = spf_active;
        spf_active = p;
        atomic_store_32(&spf_enabled, p != NULL);
        if (old != NULL)
                old->sp_refs--;
        spin_unlock(&spf_lock, s);
        return 0;
}

void
spf_status(struct spf_status *status)
{
        struct spf_policy *p = spf_hold();

        memset(status, 0, sizeof(*status));
        status->ss_version = SPF_VERSION;
        if (p == NULL)
                return;
        status->ss_count = p->sp_config.sc_count;
        status->ss_default = p->sp_config.sc_default;
        status->ss_fallback = atomic_load_64(&p->sp_fallback);
        for (unsigned int i = 0; i < status->ss_count; i++)
                status->ss_matches[i] = atomic_load_64(&p->sp_matches[i]);
        spf_release(p);
}

static int
spf_prefix(const uint8_t *addr, const uint8_t *prefix, unsigned int bits)
{
        unsigned int bytes = bits / 8, tail = bits % 8;

        return memcmp(addr, prefix, bytes) == 0 && (tail == 0 ||
            ((addr[bytes] ^ prefix[bytes]) >> (8 - tail)) == 0);
}

/* Match the few transport bytes needed by the policy across STREAMS blocks. */
static void
spf_read_l4(struct spf_packet *pk, const mblk_t *mp, size_t off, size_t end)
{
        size_t need = 0;

        if (pk->pk_fragment)
                return;
        if (pk->pk_proto == IPPROTO_TCP || pk->pk_proto == IPPROTO_UDP)
                need = sizeof(pk->pk_l4);
        else if ((pk->pk_family == 4 && pk->pk_proto == IPPROTO_ICMP) ||
            (pk->pk_family == 6 && pk->pk_proto == IP6_NH_ICMP))
                need = 1;
        if (off > end || need > end - off)
                return;
        while (need != 0 && mp != NULL) {
                size_t len = MBLKL(mp);

                if (off >= len) {
                        off -= len;
                } else {
                        len -= off;
                        if (len > need)
                                len = need;
                        memcpy(pk->pk_l4 + pk->pk_have, mp->b_rptr + off, len);
                        pk->pk_have += len;
                        need -= len;
                        off = 0;
                }
                mp = mp->b_cont;
        }
}

static int
spf_match(const struct spf_rule *r, const struct spf_packet *pk,
    unsigned int dir, unsigned int link)
{
        unsigned int flags = r->sr_flags;

        if ((r->sr_direction != 0 && r->sr_direction != dir) ||
            (r->sr_link != 0 && r->sr_link != link) ||
            (r->sr_family != 0 && r->sr_family != pk->pk_family) ||
            (r->sr_proto != SPF_ANY_PROTO && r->sr_proto != pk->pk_proto))
                return 0;
        if ((flags & SPF_FRAGMENT) != 0 && !pk->pk_fragment)
                return 0;
        if ((flags & (SPF_SPORT | SPF_DPORT)) != 0 && pk->pk_have != 4)
                return 0;
        if ((flags & SPF_SPORT) != 0 &&
            r->sr_sport != (pk->pk_l4[0] << 8 | pk->pk_l4[1]))
                return 0;
        if ((flags & SPF_DPORT) != 0 &&
            r->sr_dport != (pk->pk_l4[2] << 8 | pk->pk_l4[3]))
                return 0;
        if ((flags & SPF_ICMP_TYPE) != 0 &&
            (pk->pk_have != 1 || r->sr_icmp_type != pk->pk_l4[0]))
                return 0;
        return spf_prefix(pk->pk_src, r->sr_src, r->sr_srcbits) &&
            spf_prefix(pk->pk_dst, r->sr_dst, r->sr_dstbits);
}

static int
spf_eval(struct spf_policy *p, const struct spf_packet *pk, unsigned int dir,
    unsigned int link)
{
        const struct spf_config *cfg = &p->sp_config;
        const struct spf_rule *match = NULL;

        for (unsigned int i = 0; i < cfg->sc_count; i++) {
                const struct spf_rule *r = &cfg->sc_rules[i];

                /* A transport policy cannot classify an unassembled fragment. */
                if (pk->pk_fragment && r->sr_action == SPF_PASS &&
                    (r->sr_flags & SPF_FRAGMENT) == 0)
                        continue;
                if (spf_match(r, pk, dir, link)) {
                        match = r;
                        if ((r->sr_flags & SPF_QUICK) != 0)
                                break;
                }
        }
        if (match == NULL) {
                atomic_add_64(&p->sp_fallback, 1);
                return !pk->pk_fragment && cfg->sc_default == SPF_PASS;
        }
        atomic_add_64(&p->sp_matches[match - cfg->sc_rules], 1);
        return match->sr_action == SPF_PASS;
}

static int
spf_eval_path(struct spf_policy *p, const struct spf_packet *pk,
    unsigned int dir, unsigned int link)
{
        int pass = spf_eval(p, pk, dir, link);

        if (pass && dir == SPF_OUT && link == SPF_LOOPBACK)
                pass = spf_eval(p, pk, SPF_IN, link);
        spf_release(p);
        return pass;
}

/* The stack supplies a validated, contiguous IPv4 header. */
int
spf_ip4(const mblk_t *mp, unsigned int dir, unsigned int link)
{
        struct spf_policy *p = spf_hold();
        const struct ip *ip = (const void *)mp->b_rptr;
        struct spf_packet pk = {
                .pk_src = (const void *)&ip->ip_src,
                .pk_dst = (const void *)&ip->ip_dst,
                .pk_family = 4,
                .pk_proto = ip->ip_p,
                .pk_fragment = (ntohs(ip->ip_off) & (IP_MF | IP_OFFMASK)) != 0
        };

        if (p == NULL)
                return 1;
        spf_read_l4(&pk, mp, IP_HLEN(ip), ntohs(ip->ip_len));
        return spf_eval_path(p, &pk, dir, link);
}

/* The stack supplies the upper header offset after walking extensions. */
int
spf_ip6(const mblk_t *mp, unsigned int dir, unsigned int link, size_t off,
    size_t end, uint8_t proto)
{
        struct spf_policy *p = spf_hold();
        struct spf_packet pk = {
                .pk_src = mp->b_rptr + 8,
                .pk_dst = mp->b_rptr + 24,
                .pk_family = 6,
                .pk_proto = proto
        };

        if (p == NULL)
                return 1;
        spf_read_l4(&pk, mp, off, end);
        return spf_eval_path(p, &pk, dir, link);
}
