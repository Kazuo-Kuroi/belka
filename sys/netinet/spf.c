/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#include <machine/atomic.h>
#include <machine/cpu.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/random.h>
#include <sys/param.h>
#include <sys/strlog.h>
#include <sys/smp.h>
#include <sys/spinlock.h>
#include <sys/systm.h>

#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip6_ext.h>
#include <netinet/spf_var.h>
#include <netinet/spf_rules.h>
#include <netinet/spf_state.h>

#define SPF_CACHELINE   64

/*
 * One processor's share of a policy: the packets it has in evaluation,
 * and its counts, on lines no other processor writes in passing. A
 * reader takes and drops its reference on the same entry even if it
 * moves to another processor in between, so every entry stays at or
 * above zero.
 */
struct spf_cpu {
        volatile uint64_t       pc_refs;
        volatile uint64_t       pc_fallback;
        volatile uint64_t       pc_matches[SPF2_MAX_RULES];
        uint8_t                 pc_pad[SPF_CACHELINE -
            (2 + SPF2_MAX_RULES) * sizeof(uint64_t) % SPF_CACHELINE];
};

struct spf_policy {
        struct spf_config2      sp_config;
        /*
         * Holds other than a packet's, under spf_lock: being active,
         * being loaded, or a later slot's pending IPv6 carry.
         */
        unsigned int            sp_refs;
        int                     sp_stateful;
        /* Allocated at the slot's first load and kept: see spf_hold(). */
        struct spf_cpu          *sp_cpu;
        unsigned int            sp_ncpu;
        uint8_t                 sp_secret[SIPHASH_KEYLEN];
        struct spf_flows        sp_flows[2];    /* Separate IPv4/IPv6 syncqs. */
        /*
         * The slot whose IPv6 states are still to be carried into this
         * one, held by a reference, until the first IPv6 packet does it
         * under the IPv6 syncq. IPv4 states are carried at the load.
         * Written under spf_lock.
         */
        struct spf_policy *volatile sp_carry6;
};

struct spf_packet {
        const mblk_t    *pk_mp;
        struct spf_cpu  *pk_cpu;        /* This evaluation's counts. */
        size_t          pk_off;
        size_t          pk_end;
        const uint8_t   *pk_src;
        const uint8_t   *pk_dst;
        const char      *pk_if[2];     /* Ingress and egress names. */
        uint8_t         pk_l4[4];
        unsigned int    pk_have;
        unsigned int    pk_family;
        unsigned int    pk_proto;
        int             pk_fragment;
};

/* Taken by loads and by an IPv6 carry, never by a packet otherwise. */
static struct spinlock spf_lock = SPINLOCK_INITIALIZER("spf");
/*
 * One active slot, at most one retired reader per IP family, and a slot
 * for the next load. Readers never run allocation or reclamation code.
 */
static struct spf_policy spf_slots[4];
static struct spf_policy *volatile spf_active;
static volatile uint32_t spf_enabled;
static volatile uint64_t spf_log_budget;

static void spf_carry(struct spf_policy *, const struct spf_policy *,
    unsigned int);

/* Under spf_lock: a slot let go of frees the one it was to carry from. */
static void
spf_unref(struct spf_policy *p)
{
        while (p != NULL && --p->sp_refs == 0) {
                struct spf_policy *next = p->sp_carry6;

                p->sp_carry6 = NULL;
                p = next;
        }
}

static void
spf_drop(struct spf_policy *p)
{
        int s = spin_lock(&spf_lock);

        spf_unref(p);
        spin_unlock(&spf_lock, s);
}

/*
 * Under spf_lock: whether a slot may take a new policy. Nothing holds
 * it, and no packet is evaluating against it. A packet that read the
 * slot as active before it was retired, but has not yet counted
 * itself, is either seen here or, counting itself after this look,
 * finds the slot retired and lets go of it unused (spf_hold()). The
 * retirement was published by an earlier spf_lock section.
 */
static int
spf_slot_free(const struct spf_policy *p)
{
        if (p->sp_refs != 0)
                return 0;
        membar_sync();
        for (unsigned int i = 0; i < p->sp_ncpu; i++)
                if (atomic_load_64(&p->sp_cpu[i].pc_refs) != 0)
                        return 0;
        return 1;
}

/*
 * The active policy, held for one packet by a reference on this
 * processor's entry, with no shared line written. The count comes
 * before the second look at spf_active (the locked add orders them),
 * which a retirement changes before spf_slot_free() looks at counts.
 * A slot's processor entries are never freed, so a reader racing a
 * retirement only ever touches valid memory. Processors started after
 * the slot was first loaded share entries.
 */
static struct spf_policy *
spf_hold(struct spf_cpu **pcp)
{
        struct spf_policy *p;
        struct spf_cpu *pc;
        unsigned int cpu;

        if (atomic_load_32(&spf_enabled) == 0)
                return NULL;
        for (;;) {
                if ((p = spf_active) == NULL)
                        return NULL;
                cpu = curcpu()->ci_cpuid;
                if (cpu >= p->sp_ncpu)
                        cpu %= p->sp_ncpu;
                pc = &p->sp_cpu[cpu];
                atomic_add_64(&pc->pc_refs, 1);
                if (spf_active == p)
                        break;
                atomic_add_64(&pc->pc_refs, -1);
        }
        *pcp = pc;
        return p;
}

static void
spf_release(struct spf_cpu *pc)
{
        atomic_add_64(&pc->pc_refs, -1);
}

/*
 * An IPv6 caller (it is in the IPv6 syncq) takes over a pending carry
 * of IPv6 states, to make it before its packet is evaluated against
 * the new tables. Once per load; other packets only read a NULL.
 */
static struct spf_policy *
spf_take_carry6(struct spf_policy *p)
{
        struct spf_policy *carry;
        int s;

        if (p->sp_carry6 == NULL)
                return NULL;
        s = spin_lock(&spf_lock);
        carry = p->sp_carry6;
        p->sp_carry6 = NULL;
        spin_unlock(&spf_lock, s);
        return carry;
}

/* Publish the prepared slot or disable the policy. Runs in the IPv4 syncq. */
static void
spf_activate(struct spf_policy *p)
{
        struct spf_policy *old, *from = NULL;
        int s;

        s = spin_lock(&spf_lock);
        old = spf_active;
        if (p != NULL && p->sp_stateful && old != NULL && old->sp_stateful) {
                from = old;
                old->sp_refs++;
        }
        spin_unlock(&spf_lock, s);
        if (from != NULL) {
                memcpy(p->sp_secret, from->sp_secret, sizeof(p->sp_secret));
                spf_carry(p, from, 0);
        }

        s = spin_lock(&spf_lock);
        if (from != NULL) {
                /*
                 * IPv6: from the old slot, or, if its own carry has not
                 * happened yet (it has had no IPv6 packet), from where it
                 * was to carry, the reference passing to the new slot.
                 */
                if (old->sp_carry6 != NULL) {
                        p->sp_carry6 = old->sp_carry6;
                        old->sp_carry6 = NULL;
                } else {
                        p->sp_carry6 = old;
                        old->sp_refs++;
                }
                spf_unref(from);
        }
        spf_active = p;
        atomic_store_32(&spf_enabled, p != NULL);
        spf_unref(old);
        spin_unlock(&spf_lock, s);
}

/* Only the loader may resize an unpublished slot's flow tables. */
static int
spf_table_reset(struct spf_flows *table, unsigned int sets, int evict)
{
        if (table->st_sets != sets) {
                if (table->st_bucket != NULL)
                        kmem_free(table->st_bucket,
                            table->st_sets * sizeof(*table->st_bucket));
                table->st_bucket = NULL;
                table->st_sets = 0;
                if (sets != 0) {
                        table->st_bucket = kmem_zalloc(sets * sizeof(*table->st_bucket),
                            KM_NOSLEEP);
                        if (table->st_bucket == NULL)
                                return ENOMEM;
                        table->st_sets = sets;
                }
        } else if (sets != 0) {
                memset(table->st_bucket, 0, sets * sizeof(*table->st_bucket));
        }
        table->st_evict = evict;
        return 0;
}

int
spf_replace(const struct spf_config *cfg)
{
        struct spf_config2 *next;
        int error;

        if (cfg->sc_version != SPF_VERSION || cfg->sc_count > SPF_MAX_RULES ||
            cfg->sc_pad != 0)
                return EINVAL;
        for (unsigned int i = 0; i < cfg->sc_count; i++)
                if (!spf_rule_valid(&cfg->sc_rules[i]))
                        return EINVAL;
        if (cfg->sc_default == SPF_DISABLED) {
                if (cfg->sc_count != 0)
                        return EINVAL;
                spf_activate(NULL);
                return 0;
        }
        next = kmem_zalloc(sizeof(*next), KM_NOSLEEP);
        if (next == NULL)
                return ENOMEM;
        next->sc_version = SPF_VERSION2;
        next->sc_default = cfg->sc_default;
        next->sc_count = cfg->sc_count;
        next->sc_states = SPF2_STATE_DEFAULT;
        next->sc_syn_evict = 1;
        for (unsigned int i = 0; i < cfg->sc_count; i++)
                next->sc_rules[i].sr_base = cfg->sc_rules[i];
        error = spf_replace2(next);
        kmem_free(next, sizeof(*next));
        return error;
}

/*
 * Called from the IPv4 syncq (the ioctl runs there), so the active
 * slot's IPv4 table is still while its states are carried. A load
 * carries every live state the new policy would still keep. Disabling
 * the filter, or a policy without "keep state", ends them all.
 */
int
spf_replace2(const struct spf_config2 *cfg)
{
        struct spf_policy *p = NULL;
        int s;

        if (cfg->sc_version != SPF_VERSION2 || cfg->sc_count > SPF2_MAX_RULES ||
            cfg->sc_terms > SPF2_MAX_TERMS || cfg->sc_default > SPF_BLOCK ||
            cfg->sc_pad[0] || cfg->sc_pad[1] || cfg->sc_syn_evict > 1 ||
            cfg->sc_states < SPF2_STATE_MIN || cfg->sc_states > SPF2_STATE_MAX ||
            (cfg->sc_states & (cfg->sc_states - 1)) != 0 ||
            (cfg->sc_default == SPF_DISABLED && (cfg->sc_count || cfg->sc_terms)))
                return EINVAL;
        for (unsigned int i = 0; i < cfg->sc_count; i++)
                if (!spf_rule2_valid(&cfg->sc_rules[i], cfg->sc_pool, cfg->sc_terms))
                        return EINVAL;
        if (cfg->sc_default != SPF_DISABLED) {
                s = spin_lock(&spf_lock);
                for (size_t i = 0; i < sizeof(spf_slots) / sizeof(*spf_slots);
                    i++) {
                        if (spf_slot_free(&spf_slots[i])) {
                                p = &spf_slots[i];
                                p->sp_refs = 1;
                                break;
                        }
                }
                spin_unlock(&spf_lock, s);
                if (p == NULL)
                        return EBUSY;
                /* Never published yet, so no packet can be reading these. */
                if (p->sp_cpu == NULL) {
                        unsigned int n = ncpus != 0 ? ncpus : 1;

                        p->sp_cpu = kmem_zalloc(n * sizeof(*p->sp_cpu),
                            KM_NOSLEEP);
                        if (p->sp_cpu == NULL) {
                                spf_drop(p);
                                return ENOMEM;
                        }
                        p->sp_ncpu = n;
                }
                p->sp_config = *cfg;
                p->sp_stateful = 0;
                /* Counts only: a late reader may still move pc_refs. */
                for (unsigned int c = 0; c < p->sp_ncpu; c++) {
                        struct spf_cpu *pc = &p->sp_cpu[c];

                        pc->pc_fallback = 0;
                        for (unsigned int i = 0; i < cfg->sc_count; i++)
                                pc->pc_matches[i] = 0;
                }
                for (unsigned int i = 0; i < cfg->sc_count; i++) {
                        if ((cfg->sc_rules[i].sr_base.sr_flags & SPF_KEEP_STATE) != 0)
                                p->sp_stateful = 1;
                }
                p->sp_carry6 = NULL;
                unsigned int sets = p->sp_stateful ? cfg->sc_states / SPF_FLOW_WAYS : 0;

                for (unsigned int i = 0; i < 2; i++) {
                        int error = spf_table_reset(&p->sp_flows[i], sets,
                            cfg->sc_syn_evict);

                        if (error != 0) {
                                spf_drop(p);
                                return error;
                        }
                }
                if (p->sp_stateful)
                        rnd_get(p->sp_secret, sizeof(p->sp_secret));
        }
        spf_activate(p);
        return 0;
}

static void
spf_counts(const struct spf_policy *p, unsigned int count,
    uint64_t *fallback, uint64_t *matches)
{
        for (unsigned int c = 0; c < p->sp_ncpu; c++) {
                const struct spf_cpu *pc = &p->sp_cpu[c];

                *fallback += atomic_load_64(&pc->pc_fallback);
                for (unsigned int i = 0; i < count; i++)
                        matches[i] += atomic_load_64(&pc->pc_matches[i]);
        }
}

int
spf_status(struct spf_status *status)
{
        struct spf_cpu *self;
        struct spf_policy *p = spf_hold(&self);

        memset(status, 0, sizeof(*status));
        status->ss_version = SPF_VERSION;
        if (p == NULL)
                return 0;
        if (p->sp_config.sc_count > SPF_MAX_RULES) {
                spf_release(self);
                return EOVERFLOW;
        }
        status->ss_count = p->sp_config.sc_count;
        status->ss_default = p->sp_config.sc_default;
        spf_counts(p, status->ss_count, &status->ss_fallback, status->ss_matches);
        spf_release(self);
        return 0;
}

void
spf_status2(struct spf_status2 *status)
{
        struct spf_cpu *self;
        struct spf_policy *p = spf_hold(&self);

        memset(status, 0, sizeof(*status));
        status->ss_version = SPF_VERSION2;
        if (p == NULL)
                return;
        status->ss_count = p->sp_config.sc_count;
        status->ss_default = p->sp_config.sc_default;
        status->ss_states = p->sp_config.sc_states;
        status->ss_syn_evict = p->sp_config.sc_syn_evict;
        spf_counts(p, status->ss_count, &status->ss_fallback, status->ss_matches);
        spf_release(self);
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
spf_read_l4(struct spf_packet *pk)
{
        size_t need = 0;

        if (pk->pk_fragment)
                return;
        if (pk->pk_proto == IPPROTO_TCP || pk->pk_proto == IPPROTO_UDP)
                need = sizeof(pk->pk_l4);
        else if ((pk->pk_family == 4 && pk->pk_proto == IPPROTO_ICMP) ||
            (pk->pk_family == 6 && pk->pk_proto == IP6_NH_ICMP))
                need = 1;
        if (pk->pk_off > pk->pk_end || need > pk->pk_end - pk->pk_off)
                return;
        if (spf_read_bytes(pk->pk_mp, pk->pk_off, pk->pk_l4, need))
                pk->pk_have = need;
}

static int
spf_set_match(const struct spf_set *set, const struct spf_term *pool,
    const uint8_t *addr, unsigned int port)
{
        for (unsigned int i = 0; i < set->ss_count; i++) {
                const struct spf_term *t = &pool[set->ss_first + i];

                if (addr != NULL ? spf_prefix(addr, t->st_addr, t->st_bits) :
                    port >= t->st_low && port <= t->st_high)
                        return !set->ss_negate;
        }
        return set->ss_negate;
}

static int
spf_match(const struct spf_rule2 *rule, const struct spf_term *pool,
    const struct spf_packet *pk, unsigned int dir, unsigned int link)
{
        const struct spf_rule *r = &rule->sr_base;
        const struct spf_set *set = rule->sr_set;
        const char *name = pk->pk_if[dir == SPF_OUT];
        unsigned int flags = r->sr_flags;

        if ((r->sr_direction != 0 && r->sr_direction != dir) ||
            (r->sr_link != 0 && r->sr_link != link) ||
            (rule->sr_ifname[0] != '\0' &&
                (name == NULL || strcmp(rule->sr_ifname, name) != 0)) ||
            (r->sr_family != 0 && r->sr_family != pk->pk_family) ||
            (r->sr_proto != SPF_ANY_PROTO && r->sr_proto != pk->pk_proto))
                return 0;
        if ((flags & SPF_FRAGMENT) != 0 && !pk->pk_fragment)
                return 0;
        if ((flags & (SPF_SPORT | SPF_DPORT)) != 0) {
                if (pk->pk_have != 4)
                        return 0;
                unsigned int src = pk->pk_l4[0] << 8 | pk->pk_l4[1];
                unsigned int dst = pk->pk_l4[2] << 8 | pk->pk_l4[3];

                if ((flags & SPF_SPORT) != 0 &&
                    !(set[SPF_SRC_PORT].ss_count ?
                    spf_set_match(&set[SPF_SRC_PORT], pool, NULL, src) : src == r->sr_sport))
                        return 0;
                if ((flags & SPF_DPORT) != 0 &&
                    !(set[SPF_DST_PORT].ss_count ?
                    spf_set_match(&set[SPF_DST_PORT], pool, NULL, dst) : dst == r->sr_dport))
                        return 0;
        }
        if ((flags & SPF_ICMP_TYPE) != 0 &&
            (pk->pk_have != 1 || r->sr_icmp_type != pk->pk_l4[0]))
                return 0;
        return (set[SPF_SRC_ADDR].ss_count ?
            spf_set_match(&set[SPF_SRC_ADDR], pool, pk->pk_src, 0) :
            spf_prefix(pk->pk_src, r->sr_src, r->sr_srcbits)) &&
            (set[SPF_DST_ADDR].ss_count ?
            spf_set_match(&set[SPF_DST_ADDR], pool, pk->pk_dst, 0) :
            spf_prefix(pk->pk_dst, r->sr_dst, r->sr_dstbits));
}

/* The deciding rule, or NULL for the fallback. */
static const struct spf_rule2 *
spf_decide(const struct spf_config2 *cfg, const struct spf_packet *pk,
    unsigned int dir, unsigned int link)
{
        const struct spf_rule2 *match = NULL;

        for (unsigned int i = 0; i < cfg->sc_count; i++) {
                const struct spf_rule2 *r = &cfg->sc_rules[i];

                /* A transport policy cannot classify an unassembled fragment. */
                if (pk->pk_fragment && r->sr_base.sr_action == SPF_PASS &&
                    (r->sr_base.sr_flags & SPF_FRAGMENT) == 0)
                        continue;
                if (spf_match(r, cfg->sc_pool, pk, dir, link)) {
                        match = r;
                        if ((r->sr_base.sr_flags & SPF_QUICK) != 0)
                                break;
                }
        }
        return match;
}

/* A global burst of eight verdicts per second, even across reloads. */
int
spf_log_take(volatile uint64_t *budget, uint64_t second)
{
        uint64_t old, next;

        do {
                old = atomic_load_64(budget);
                if ((old >> 4) > second || ((old >> 4) == second && (old & 15) >= 8))
                        return 0;
                next = (old >> 4) == second ? old + 1 : (second << 4) | 1;
        } while (atomic_cas_64(budget, old, next) != old);
        return 1;
}

static void
spf_log_address(char *buf, size_t size, const uint8_t *a, unsigned int family)
{
        if (family == 4) {
                snprintf(buf, size, "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
                return;
        }
        snprintf(buf, size, "%x:%x:%x:%x:%x:%x:%x:%x",
            a[0] << 8 | a[1], a[2] << 8 | a[3], a[4] << 8 | a[5],
            a[6] << 8 | a[7], a[8] << 8 | a[9], a[10] << 8 | a[11],
            a[12] << 8 | a[13], a[14] << 8 | a[15]);
}

static void
spf_log_rule(const struct spf_packet *pk, unsigned int dir,
    unsigned int index, unsigned int action)
{
        const char *name = pk->pk_if[dir == SPF_OUT];
        char src[40], dst[40];

        if (!spf_log_take(&spf_log_budget, atomic_load_64(&lbolt) / HZ))
                return;
        if (name == NULL || *name == '\0' || !spf_ifname_valid(name))
                name = "external";
        spf_log_address(src, sizeof(src), pk->pk_src, pk->pk_family);
        spf_log_address(dst, sizeof(dst), pk->pk_dst, pk->pk_family);
        if (pk->pk_have == 4) {
                strlog(0, 0, 0, SL_CONSOLE | SL_NOTE,
                    "spf: rule %u %s %s on %s proto %u [%s]:%u -> [%s]:%u",
                    index, action == SPF_PASS ? "pass" : "block",
                    dir == SPF_IN ? "in" : "out", name, pk->pk_proto,
                    src, pk->pk_l4[0] << 8 | pk->pk_l4[1],
                    dst, pk->pk_l4[2] << 8 | pk->pk_l4[3]);
        } else {
                strlog(0, 0, 0, SL_CONSOLE | SL_NOTE,
                    "spf: rule %u %s %s on %s proto %u %s -> %s",
                    index, action == SPF_PASS ? "pass" : "block",
                    dir == SPF_IN ? "in" : "out", name, pk->pk_proto, src, dst);
        }
}

static int
spf_eval(struct spf_policy *p, const struct spf_packet *pk, unsigned int dir,
    unsigned int link, uint16_t *keep)
{
        const struct spf_config2 *cfg = &p->sp_config;
        const struct spf_rule2 *match = spf_decide(cfg, pk, dir, link);
        unsigned int index;

        if (match == NULL) {
                atomic_add_64(&pk->pk_cpu->pc_fallback, 1);
                return !pk->pk_fragment && cfg->sc_default == SPF_PASS;
        }
        index = (unsigned int)(match - cfg->sc_rules);
        atomic_add_64(&pk->pk_cpu->pc_matches[index], 1);
        if ((match->sr_base.sr_flags & SPF_LOG) != 0)
                spf_log_rule(pk, dir, index + 1, match->sr_base.sr_action);
        if ((match->sr_base.sr_flags & SPF_KEEP_STATE) != 0)
                *keep = index + 1;
        return match->sr_base.sr_action == SPF_PASS;
}

/*
 * 1: the packet's flow, in key. 0: not a unicast flow between two
 * addresses (broadcast, multicast, or the unspecified address), which
 * a state cannot follow. -1: no flow at all (no ports, or port 0).
 */
static int
spf_key(struct spf_key *key, const struct spf_packet *pk, int source,
    int dest)
{
        const uint8_t *addr[] = { pk->pk_src, pk->pk_dst };
        static const uint8_t zero[16];
        size_t bytes = pk->pk_family == 4 ? 4 : 16;
        int unicast = source >= 0 && dest >= 0;

        if (pk->pk_have != 4)
                return -1;
        memset(key, 0, sizeof(*key));
        key->sk_proto = pk->pk_proto;
        key->sk_end[0].se_link = source;
        key->sk_end[1].se_link = dest;
        for (unsigned int i = 0; i < 2; i++) {
                struct spf_endpoint *e = &key->sk_end[i];

                e->se_port = pk->pk_l4[2 * i] << 8 | pk->pk_l4[2 * i + 1];
                if (e->se_port == 0)
                        return -1;
                if (memcmp(addr[i], zero, bytes) == 0 ||
                    (bytes == 4 ? addr[i][0] >= 224 : addr[i][0] == 0xff))
                        unicast = 0;
                memcpy(e->se_addr, addr[i], bytes);
        }
        return unicast;
}

/*
 * Direction bits describe the path as seen by this packet. Each state
 * remembers which of those hooks its opener authorized. A reverse
 * packet uses those authorizations in the opposite direction.
 */
static int
spf_rules(struct spf_policy *p, const struct spf_packet *pk,
    unsigned int directions, unsigned int link, const struct spf_flow *f,
    int rev, uint16_t keep[2])
{
        unsigned int first = link == SPF_LOOPBACK ? SPF_OUT : SPF_IN;

        for (unsigned int i = 0; i < 2; i++) {
                unsigned int dir = i == 0 ? first : (first ^ (SPF_IN | SPF_OUT));
                unsigned int index = dir == SPF_OUT;
                uint16_t rule = f != NULL ? f->sf_rule[index ^ rev] : 0;

                if ((directions & dir) == 0)
                        continue;
                if (rule != 0)
                        atomic_add_64(&pk->pk_cpu->pc_matches[rule - 1], 1);
                else if (!spf_eval(p, pk, dir, link, &keep[index]))
                        return 0;
        }
        return 1;
}

static int
spf_eval_path(struct spf_policy *p, const struct spf_packet *pk,
    unsigned int dirs, int source, int dest, int update)
{
        unsigned int link = source == 0 && dest == 0 ?
            SPF_LOOPBACK : SPF_EXTERNAL;
        struct spf_flow *found = NULL, *slot = NULL, pending;
        struct spf_segment seg = { 0 };
        struct spf_key key;
        uint64_t now = 0;
        uint16_t keep[2] = { 0 };
        int rev = 0, keyed = 0;

        if (p->sp_stateful && (keyed = spf_key(&key, pk, source, dest)) > 0) {
                now = atomic_load_64(&lbolt);
                found = spf_flow_find(&p->sp_flows[pk->pk_family == 6],
                    p->sp_secret, &key, now, &slot, &rev);
                if (found != NULL) {
                        pending = *found;
                        if (!spf_segment_read(pk->pk_mp, pk->pk_off, pk->pk_end,
                            pk->pk_family, pk->pk_proto, found, &seg) ||
                            !spf_flow_step(&pending, &seg, rev, now))
                                return 0;
                }
        }
        if (!spf_rules(p, pk, dirs, link, found, rev, keep))
                return 0;
        if (found != NULL) {
                if (update)
                        *found = pending;
        } else if (keep[0] != 0 || keep[1] != 0) {
                /* What a state cannot follow, the rule passes without one. */
                if (keyed == 0)
                        return 1;
                if (keyed < 0 || slot == NULL ||
                    !spf_segment_read(pk->pk_mp, pk->pk_off, pk->pk_end,
                    pk->pk_family, pk->pk_proto, NULL, &seg) ||
                    !spf_flow_start(&pending, &key, &seg, now))
                        return 0;
                memcpy(pending.sf_rule, keep, sizeof(keep));
                if (update) {
                        for (unsigned int i = 0; i < 2; i++)
                                if (pk->pk_if[i] != NULL)
                                        snprintf(pending.sf_ifname[i], SPF_IFNAMELEN,
                                            "%s", pk->pk_if[i]);
                        *slot = pending;
                }
        }
        return 1;
}

/*
 * Whether a state survives a new policy: its opening packet is decided
 * again at each hook that kept it. A hook the new policy blocks ends
 * the state; one it passes with "keep state" keeps it under that rule;
 * one it passes without lets the hook's traffic go to the policy. A
 * state no hook keeps ends. The counters are left alone.
 */
int
spf_flow_carry(const struct spf_config2 *cfg, unsigned int family,
    const struct spf_flow *f, struct spf_flow *out)
{
        const struct spf_key *k = &f->sf_key;
        struct spf_packet pk = {
                .pk_src = k->sk_end[0].se_addr,
                .pk_dst = k->sk_end[1].se_addr,
                .pk_if = { f->sf_ifname[0], f->sf_ifname[1] },
                .pk_l4 = { k->sk_end[0].se_port >> 8, k->sk_end[0].se_port & 0xff,
                    k->sk_end[1].se_port >> 8, k->sk_end[1].se_port & 0xff },
                .pk_have = 4,
                .pk_family = family,
                .pk_proto = k->sk_proto
        };
        unsigned int link = k->sk_end[0].se_link == 0 &&
            k->sk_end[1].se_link == 0 ? SPF_LOOPBACK : SPF_EXTERNAL;
        int kept = 0;

        *out = *f;
        for (unsigned int i = 0; i < 2; i++) {
                const struct spf_rule2 *r;

                if (f->sf_rule[i] == 0)
                        continue;
                r = spf_decide(cfg, &pk, i == 0 ? SPF_IN : SPF_OUT, link);
                if (r == NULL ? cfg->sc_default != SPF_PASS :
                    r->sr_base.sr_action != SPF_PASS)
                        return 0;
                out->sf_rule[i] = r != NULL &&
                    (r->sr_base.sr_flags & SPF_KEEP_STATE) != 0 ?
                    (uint16_t)(r - cfg->sc_rules + 1) : 0;
                kept |= out->sf_rule[i] != 0;
        }
        return kept;
}

/* One family's live states, from a slot's tables into the next's. */
static void
spf_carry(struct spf_policy *to, const struct spf_policy *from,
    unsigned int index)
{
        const struct spf_flows *old = &from->sp_flows[index];
        uint64_t now = atomic_load_64(&lbolt);

        /* Retain established and UDP flows first when a resized set fills. */
        for (int half_open = 0; half_open <= 1; half_open++) {
                for (unsigned int b = 0; b < old->st_sets; b++) {
                        for (unsigned int w = 0; w < SPF_FLOW_WAYS; w++) {
                                const struct spf_flow *f = &old->st_bucket[b][w];
                                struct spf_flow next, *slot;
                                int rev;

                                if (f->sf_until <= now || spf_flow_half_open(f) != half_open ||
                                    !spf_flow_carry(&to->sp_config,
                                    index == 0 ? 4 : 6, f, &next))
                                        continue;
                                if (spf_flow_find(&to->sp_flows[index], to->sp_secret,
                                    &next.sf_key, now, &slot, &rev) == NULL && slot != NULL)
                                        *slot = next;
                        }
                }
        }
}

static int
spf_check(struct spf_policy *p, struct spf_packet *pk, unsigned int dirs,
    int source, int dest, int update)
{
        int pass;

        spf_read_l4(pk);
        pass = spf_eval_path(p, pk, dirs, source, dest, update);
        spf_release(pk->pk_cpu);
        return pass;
}

/* The stack supplies a validated, contiguous IPv4 header. */
static int
spf_ip4_path(const mblk_t *mp, unsigned int dirs, int source,
    const char *in, int dest, const char *out, int update)
{
        struct spf_cpu *pc;
        struct spf_policy *p = spf_hold(&pc);

        if (p == NULL)
                return 1;

        const struct ip *ip = (const void *)mp->b_rptr;
        struct spf_packet pk = {
                .pk_mp = mp,
                .pk_cpu = pc,
                .pk_off = IP_HLEN(ip),
                .pk_end = ntohs(ip->ip_len),
                .pk_src = (const void *)&ip->ip_src,
                .pk_dst = (const void *)&ip->ip_dst,
                .pk_if = { in, out },
                .pk_family = 4,
                .pk_proto = ip->ip_p,
                .pk_fragment = (ntohs(ip->ip_off) & (IP_MF | IP_OFFMASK)) != 0
        };

        return spf_check(p, &pk, dirs, source, dest, update);
}

int
spf_ip4(const mblk_t *mp, unsigned int dir, int link, const char *name)
{
        if (link == 0)
                return spf_ip4_path(mp, SPF_IN | SPF_OUT, 0, "lo0", 0, "lo0", 1);
        return spf_ip4_path(mp, dir, dir == SPF_IN ? link : 0,
            dir == SPF_IN ? name : NULL, dir == SPF_OUT ? link : 0,
            dir == SPF_OUT ? name : NULL, 1);
}

int
spf_ip4_forward(const mblk_t *mp, int source, const char *in, int dest,
    const char *out, int update)
{
        return spf_ip4_path(mp, SPF_IN | SPF_OUT, source, in, dest, out, update);
}

/* The stack supplies the upper header offset after walking IPv6 extensions. */
int
spf_ip6(const mblk_t *mp, unsigned int dir, int link, const char *name,
    size_t off, size_t end, uint8_t proto)
{
        struct spf_cpu *pc;
        struct spf_policy *carry, *p = spf_hold(&pc);

        if (p == NULL)
                return 1;

        struct spf_packet pk = {
                .pk_mp = mp,
                .pk_cpu = pc,
                .pk_off = off,
                .pk_end = end,
                .pk_src = mp->b_rptr + 8,
                .pk_dst = mp->b_rptr + 24,
                .pk_if = { link == 0 ? "lo0" : dir == SPF_IN ? name : NULL,
                    link == 0 ? "lo0" : dir == SPF_OUT ? name : NULL },
                .pk_family = 6,
                .pk_proto = proto
        };

        if ((carry = spf_take_carry6(p)) != NULL) {
                spf_carry(p, carry, 1);
                spf_drop(carry);
        }
        if (link == 0)
                dir = SPF_IN | SPF_OUT;
        return spf_check(p, &pk, dir,
            (dir & SPF_IN) != 0 ? link : 0, (dir & SPF_OUT) != 0 ? link : 0, 1);
}
