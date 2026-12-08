/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-06
 * SPDX-License-Identifier: MIT
 */

/*
 * Self-tests for S-PF's connection state, below the packet hooks: TCP
 * resets accepted anywhere in the sender's unacknowledged data and no
 * further, a full set giving up its half-open TCP entry nearest expiry
 * but never an established or UDP one, and the decision whether a
 * state survives a new policy, and under which rules, and which
 * segments have their checksum verified. The hooks
 * themselves are tested from user mode by fwdtest and ip6test.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/kmem.h>
#include <sys/param.h>
#include <sys/systm.h>

#include <netinet/in.h>
#include <netinet/ip_var.h>
#include <netinet/spf_state.h>
#include <netinet/spf_var.h>

int selftest_spf(void);

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("selftest: %s:%d: %s\n",                 \
                            __FILE__, __LINE__, #expr);                 \
                        failures++;                                     \
                }                                                       \
        } while (0)

#define SPF_T_FIN       0x01
#define SPF_T_SYN       0x02
#define SPF_T_RST       0x04
#define SPF_T_ACK       0x10

static const uint8_t secret[SIPHASH_KEYLEN];

/* 10.0.0.1:1000 on link 1 to 10.0.0.2:port on link 2. */
static void
make_key(struct spf_key *k, uint8_t proto, uint16_t port)
{
        memset(k, 0, sizeof(*k));
        k->sk_proto = proto;
        k->sk_end[0].se_addr[0] = 10;
        k->sk_end[0].se_addr[3] = 1;
        k->sk_end[0].se_port = 1000;
        k->sk_end[0].se_link = 1;
        k->sk_end[1].se_addr[0] = 10;
        k->sk_end[1].se_addr[3] = 2;
        k->sk_end[1].se_port = port;
        k->sk_end[1].se_link = 2;
}

static struct spf_segment
seg(uint8_t flags, uint32_t seq, uint32_t ack, uint32_t data)
{
        struct spf_segment s = { .sg_seq = seq, .sg_ack = ack,
            .sg_data = data, .sg_window = 1000, .sg_flags = flags,
            .sg_scale = 0xff };

        return s;
}

/*
 * The opener sends 1000 (SYN) and then 100 bytes from 1001 that the
 * other side has not acknowledged; the other side's stream is at 5001.
 */
static void
test_reset_window(void)
{
        struct spf_key k;
        struct spf_flow f, t;
        struct spf_segment s;

        make_key(&k, IPPROTO_TCP, 80);
        s = seg(SPF_T_SYN, 1000, 0, 0);
        CHECK(spf_flow_start(&f, &k, &s, 100));
        s = seg(SPF_T_SYN | SPF_T_ACK, 5000, 1001, 0);
        CHECK(spf_flow_step(&f, &s, 1, 101));
        s = seg(SPF_T_ACK, 1001, 5001, 0);
        CHECK(spf_flow_step(&f, &s, 0, 102));
        s = seg(SPF_T_ACK, 1001, 5001, 100);
        CHECK(spf_flow_step(&f, &s, 0, 103));
        CHECK(f.sf_until > 1000);

        /* The last acknowledgment, the end of what was sent, between. */
        for (uint32_t seq = 1001; seq <= 1101; seq += 50) {
                t = f;
                s = seg(SPF_T_RST, seq, 0, 0);
                CHECK(spf_flow_step(&t, &s, 0, 104) && t.sf_until == 104);
        }
        /* Past what was sent, or before the last acknowledgment. */
        t = f;
        s = seg(SPF_T_RST, 1102, 0, 0);
        CHECK(!spf_flow_step(&t, &s, 0, 104));
        s = seg(SPF_T_RST, 1000, 0, 0);
        CHECK(!spf_flow_step(&t, &s, 0, 104));
        /* With an ACK: of the other side's data, which is all acknowledged. */
        t = f;
        s = seg(SPF_T_RST | SPF_T_ACK, 1101, 5001, 0);
        CHECK(spf_flow_step(&t, &s, 0, 104) && t.sf_until == 104);
        t = f;
        s = seg(SPF_T_RST | SPF_T_ACK, 1101, 5002, 0);
        CHECK(!spf_flow_step(&t, &s, 0, 104));
        /* From the other side: its stream, all acknowledged, takes 5001. */
        t = f;
        s = seg(SPF_T_RST, 5001, 0, 0);
        CHECK(spf_flow_step(&t, &s, 1, 104) && t.sf_until == 104);
        t = f;
        s = seg(SPF_T_RST, 5002, 0, 0);
        CHECK(!spf_flow_step(&t, &s, 1, 104));
}

/* Fill a key's set with live entries, then see which one is offered. */
static void
test_log_budget(void)
{
        volatile uint64_t budget = 0;

        for (unsigned int i = 0; i < 8; i++)
                CHECK(spf_log_take(&budget, 10));
        CHECK(!spf_log_take(&budget, 10));
        CHECK(spf_log_take(&budget, 11));
        CHECK(!spf_log_take(&budget, 10));       /* A delayed CPU. */
        for (unsigned int i = 1; i < 8; i++)
                CHECK(spf_log_take(&budget, 11));
        CHECK(!spf_log_take(&budget, 11));
}

static void
test_eviction(void)
{
        struct spf_flow set[SPF_FLOW_WAYS] = { 0 };
        struct spf_flows table = { .st_bucket = &set, .st_sets = 1, .st_evict = 1 };
        struct spf_flow *slot;
        struct spf_key k;
        int rev;

        make_key(&k, IPPROTO_TCP, 80);
        CHECK(spf_flow_find(&table, secret, &k, 10, &slot, &rev) == NULL &&
            slot != NULL);
        for (unsigned int i = 0; i < SPF_FLOW_WAYS; i++) {
                make_key(&set[i].sf_key, IPPROTO_TCP, (uint16_t)(2000 + i));
                set[i].sf_until = 1000;
                set[i].sf_phase = 2;            /* established */
        }
        CHECK(spf_flow_find(&table, secret, &k, 10, &slot, &rev) == NULL &&
            slot == NULL);

        /* Two half-open: the one expiring first goes. */
        set[1].sf_phase = 0;
        set[1].sf_until = 500;
        set[3].sf_phase = 1;
        set[3].sf_until = 400;
        CHECK(spf_flow_find(&table, secret, &k, 10, &slot, &rev) == NULL &&
            slot == &set[3]);

        table.st_evict = 0;
        CHECK(spf_flow_find(&table, secret, &k, 10, &slot, &rev) == NULL &&
            slot == NULL);
        table.st_evict = 1;

        /* UDP entries (phase 0 too) are never taken. */
        set[1].sf_key.sk_proto = IPPROTO_UDP;
        set[3].sf_key.sk_proto = IPPROTO_UDP;
        CHECK(spf_flow_find(&table, secret, &k, 10, &slot, &rev) == NULL &&
            slot == NULL);

        /* An expired entry is still preferred to a half-open one. */
        set[3].sf_key.sk_proto = IPPROTO_TCP;
        set[0].sf_until = 5;
        CHECK(spf_flow_find(&table, secret, &k, 10, &slot, &rev) == NULL &&
            slot == &set[0]);
}

static struct spf_rule
rule(uint8_t action, uint8_t dir, uint16_t dport, uint8_t flags)
{
        struct spf_rule r = { .sr_family = 4, .sr_proto = IPPROTO_TCP,
            .sr_action = action, .sr_direction = dir,
            .sr_link = SPF_EXTERNAL, .sr_flags = flags };

        if (dport != 0) {
                r.sr_dport = dport;
                r.sr_flags |= SPF_DPORT;
        }
        return r;
}

/* A state kept at egress by rule 1 (out to port 80), under new policies. */
static void
test_carry(void)
{
        struct spf_config2 *cfg = kmem_zalloc(sizeof(*cfg), KM_SLEEP);
        struct spf_flow f = { 0 }, out;

        cfg->sc_default = SPF_BLOCK;
        make_key(&f.sf_key, IPPROTO_TCP, 80);
        f.sf_until = 1000;
        f.sf_phase = 2;
        f.sf_rule[1] = 1;

        /* The same policy: kept, under the same rule. */
        cfg->sc_rules[0].sr_base = rule(SPF_PASS, SPF_OUT, 80, SPF_KEEP_STATE);
        cfg->sc_count = 1;
        CHECK(spf_flow_carry(cfg, 4, &f, &out) && out.sf_rule[0] == 0 &&
            out.sf_rule[1] == 1 && out.sf_until == 1000 && out.sf_phase == 2);

        /* The rule moved: kept under its new number. */
        cfg->sc_rules[0].sr_base = rule(SPF_BLOCK, SPF_OUT, 22, 0);
        cfg->sc_rules[1].sr_base = rule(SPF_PASS, SPF_IN, 0, 0);
        cfg->sc_rules[2].sr_base = rule(SPF_PASS, SPF_OUT, 0, SPF_KEEP_STATE);
        cfg->sc_count = 3;
        CHECK(spf_flow_carry(cfg, 4, &f, &out) && out.sf_rule[1] == 3);

        /* A later block of that port: ended. */
        cfg->sc_rules[3].sr_base = rule(SPF_BLOCK, SPF_OUT, 80, 0);
        cfg->sc_count = 4;
        CHECK(!spf_flow_carry(cfg, 4, &f, &out));

        /* Passed, but without "keep state": ended. */
        cfg->sc_rules[3].sr_base = rule(SPF_PASS, SPF_OUT, 80, 0);
        CHECK(!spf_flow_carry(cfg, 4, &f, &out));

        /* No rule, a pass fallback: no hook keeps it, so ended. */
        cfg->sc_count = 0;
        cfg->sc_default = SPF_PASS;
        CHECK(!spf_flow_carry(cfg, 4, &f, &out));

        /* Another family's rules do not apply. */
        cfg->sc_rules[0].sr_base = rule(SPF_PASS, SPF_OUT, 80, SPF_KEEP_STATE);
        cfg->sc_count = 1;
        CHECK(!spf_flow_carry(cfg, 6, &f, &out));

        /* A loopback state is not matched by an external rule. */
        f.sf_key.sk_end[0].se_link = 0;
        f.sf_key.sk_end[1].se_link = 0;
        CHECK(!spf_flow_carry(cfg, 4, &f, &out));
        cfg->sc_rules[0].sr_base.sr_link = 0;
        CHECK(spf_flow_carry(cfg, 4, &f, &out) && out.sf_rule[1] == 1);

        /* Rules above the old one-byte state index survive reloads. */
        cfg->sc_rules[300] = cfg->sc_rules[0];
        cfg->sc_count = 301;
        CHECK(spf_flow_carry(cfg, 4, &f, &out) && out.sf_rule[1] == 301);
        kmem_free(cfg, sizeof(*cfg));
}

/*
 * An IPv4 datagram of a 20-byte header and a 20-byte TCP or 8-byte
 * UDP header, with flags (TCP) and a correct transport checksum, or
 * one off by one.
 */
static mblk_t *
make_segment(uint8_t proto, uint8_t flags, int good)
{
        size_t tlen = proto == IPPROTO_TCP ? 20 : 8;
        mblk_t *mp = allocb(20 + tlen, BPRI_MED);
        uint8_t *ip, *th;
        uint16_t sum;

        if (mp == NULL)
                return NULL;
        ip = mp->b_rptr;
        memset(ip, 0, 20 + tlen);
        mp->b_wptr = ip + 20 + tlen;
        ip[0] = 0x45;
        ip[3] = (uint8_t)(20 + tlen);
        ip[9] = proto;
        ip[12] = 10;
        ip[15] = 1;
        ip[16] = 10;
        ip[19] = 2;
        th = ip + 20;
        th[1] = 0xe8;                   /* port 1000 */
        th[3] = 80;
        if (proto == IPPROTO_TCP) {
                th[12] = 5 << 4;
                th[13] = flags;
                th[15] = 100;           /* window */
        } else {
                th[5] = (uint8_t)tlen;
        }
        sum = in_fold(in_sum(mp, 12, 8, (uint32_t)tlen + proto) +
            in_sum(mp, 20, tlen, 0));
        sum = (uint16_t)(sum + (good ? 0 : 1));
        th[proto == IPPROTO_TCP ? 16 : 6] = sum >> 8;
        th[proto == IPPROTO_TCP ? 17 : 7] = sum & 0xff;
        return mp;
}

/*
 * Checksums are verified for what can open, end, or reset a state, and
 * for anything before the handshake completes, not for the rest.
 */
static void
test_checksum_scope(void)
{
        static const struct {
                uint8_t proto, flags, phase;
                int     known, verified;
        } cases[] = {
                { IPPROTO_TCP, SPF_T_SYN, 0, 0, 1 },
                { IPPROTO_TCP, SPF_T_ACK, 0, 1, 1 },
                { IPPROTO_TCP, SPF_T_ACK, 1, 1, 1 },
                { IPPROTO_TCP, SPF_T_ACK, 2, 1, 0 },
                { IPPROTO_TCP, SPF_T_ACK | SPF_T_FIN, 2, 1, 1 },
                { IPPROTO_TCP, SPF_T_RST, 2, 1, 1 },
                { IPPROTO_TCP, SPF_T_SYN | SPF_T_ACK, 2, 1, 1 },
                { IPPROTO_UDP, 0, 0, 0, 1 },
                { IPPROTO_UDP, 0, 0, 1, 0 },
        };

        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
                struct spf_flow f = { 0 };
                struct spf_segment s;
                mblk_t *good = make_segment(cases[i].proto, cases[i].flags, 1);
                mblk_t *bad = make_segment(cases[i].proto, cases[i].flags, 0);

                f.sf_key.sk_proto = cases[i].proto;
                f.sf_phase = cases[i].phase;
                if (good != NULL && bad != NULL) {
                        const struct spf_flow *fp = cases[i].known ? &f : NULL;

                        CHECK(spf_segment_read(good, 20, MBLKL(good), 4,
                            cases[i].proto, fp, &s));
                        CHECK(spf_segment_read(bad, 20, MBLKL(bad), 4,
                            cases[i].proto, fp, &s) == !cases[i].verified);
                } else {
                        CHECK(!"allocb");
                }
                if (good != NULL)
                        freemsg(good);
                if (bad != NULL)
                        freemsg(bad);
        }
}

int
selftest_spf(void)
{
        failures = 0;
        test_reset_window();
        test_eviction();
        test_log_budget();
        test_carry();
        test_checksum_scope();
        return failures;
}
