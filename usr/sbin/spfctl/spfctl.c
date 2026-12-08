/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stropts.h>
#include <unistd.h>

#include "../../../sys/sys/spf.h"
#include "../../../sys/netinet/spf_rules.h"

#define LINE_SIZE       4096
#define MAX_WORDS       512

static int
number(const char *word, unsigned int max, unsigned int *value)
{
        unsigned long n;
        char *end;

        if (*word < '0' || *word > '9')
                return 0;
        errno = 0;
        n = strtoul(word, &end, 10);
        if (errno != 0 || *end != '\0' || n > max)
                return 0;
        *value = (unsigned int)n;
        return 1;
}

static int
family(struct spf_rule *r, unsigned int af)
{
        if (r->sr_family != 0 && r->sr_family != af)
                return 0;
        r->sr_family = af;
        return 1;
}

static int
address(struct spf_rule *r, char *word, uint8_t *addr, uint8_t *bits)
{
        char *slash = strchr(word, '/');
        unsigned int af, size, prefix;

        if (strcmp(word, "any") == 0)
                return 1;
        if (slash != NULL)
                *slash++ = '\0';
        af = strchr(word, ':') != NULL ? 6 : 4;
        size = af == 6 ? 128 : 32;
        prefix = size;
        if (!family(r, af) || (slash != NULL && !number(slash, size, &prefix)) ||
            inet_pton(af == 6 ? AF_INET6 : AF_INET, word, addr) != 1)
                return 0;
        *bits = prefix;
        return 1;
}

static int
port_interval(char *word, struct spf_term *term)
{
        char *sep = strpbrk(word, "-:");
        unsigned int low, high;

        if (sep != NULL)
                *sep++ = '\0';
        if (!number(word, UINT16_MAX, &low))
                return 0;
        high = low;
        if (sep != NULL && (!number(sep, UINT16_MAX, &high) || high < low))
                return 0;
        term->st_low = low;
        term->st_high = high;
        return 1;
}

static int
operand(char ***cursor, struct spf_config2 *cfg, struct spf_rule2 *rule,
    enum spf_operand which)
{
        char **word = *cursor;
        struct spf_set *set = &rule->sr_set[which];
        int list;

        set->ss_first = cfg->sc_terms;
        if (strcmp(*word, "!") == 0) {
                set->ss_negate = 1;
                word++;
        }
        list = strcmp(*word, "{") == 0;
        if (list)
                word++;
        for (;;) {
                struct spf_term *term;

                if (cfg->sc_terms == SPF2_MAX_TERMS || set->ss_count == SPF2_MAX_SET)
                        return 0;
                term = &cfg->sc_pool[cfg->sc_terms];
                if (which >= SPF_SRC_PORT) {
                        if (!port_interval(*word, term))
                                return 0;
                } else if (!address(&rule->sr_base, *word, term->st_addr, &term->st_bits)) {
                        return 0;
                }
                set->ss_count++;
                cfg->sc_terms++;
                word++;
                if (!list)
                        break;
                if (strcmp(*word, "}") == 0) {
                        word++;
                        break;
                }
                if (strcmp(*word, ",") != 0)
                        return 0;
                word++;
        }
        *cursor = word;
        return 1;
}

static int
protocol(struct spf_rule *r, const char *word)
{
        unsigned int proto;

        if (strcmp(word, "tcp") == 0)
                proto = IPPROTO_TCP;
        else if (strcmp(word, "udp") == 0)
                proto = IPPROTO_UDP;
        else if (strcmp(word, "icmp") == 0 && family(r, 4))
                proto = IPPROTO_ICMP;
        else if (strcmp(word, "icmp6") == 0 && family(r, 6))
                proto = IPPROTO_ICMPV6;
        else if (!number(word, 255, &proto))
                return 0;
        r->sr_proto = proto;
        return 1;
}

static int
action(const char *word)
{
        if (strcmp(word, "pass") == 0)
                return SPF_PASS;
        if (strcmp(word, "block") == 0)
                return SPF_BLOCK;
        return SPF_DISABLED;
}

/*
 * In this subset, clause order is fixed. An empty sentinel follows the
 * final word so each optional clause can be recognized the same way.
 */
static int
parse_rule(char **word, struct spf_config2 *cfg, struct spf_rule2 *rule)
{
        struct spf_rule *r = &rule->sr_base;
        unsigned int n;

        r->sr_action = action(*word++);
        if (strcmp(*word, "in") == 0 || strcmp(*word, "out") == 0)
                r->sr_direction = strcmp(*word++, "in") == 0 ? SPF_IN : SPF_OUT;
        while (strcmp(*word, "quick") == 0 || strcmp(*word, "log") == 0) {
                unsigned int flag = strcmp(*word++, "quick") == 0 ? SPF_QUICK : SPF_LOG;

                if (r->sr_flags & flag)
                        return 0;
                r->sr_flags |= flag;
        }
        if (strcmp(*word, "on") == 0) {
                word++;
                if (strcmp(*word, "lo0") == 0)
                        r->sr_link = SPF_LOOPBACK;
                else if (strcmp(*word, "external") == 0)
                        r->sr_link = SPF_EXTERNAL;
                else if (**word != '\0' && spf_ifname_valid(*word))
                        strcpy(rule->sr_ifname, *word);
                else
                        return 0;
                word++;
        }
        if (strcmp(*word, "inet") == 0 || strcmp(*word, "inet6") == 0)
                r->sr_family = strcmp(*word++, "inet") == 0 ? 4 : 6;
        if (strcmp(*word, "proto") == 0) {
                if (!protocol(r, *++word))
                        return 0;
                word++;
        } else {
                r->sr_proto = SPF_ANY_PROTO;
        }
        if (strcmp(*word, "from") == 0) {
                word++;
                if (!operand(&word, cfg, rule, SPF_SRC_ADDR))
                        return 0;
                if (strcmp(*word, "port") == 0) {
                        word++;
                        if (!operand(&word, cfg, rule, SPF_SRC_PORT))
                                return 0;
                        r->sr_flags |= SPF_SPORT;
                }
        }
        if (strcmp(*word, "to") == 0) {
                word++;
                if (!operand(&word, cfg, rule, SPF_DST_ADDR))
                        return 0;
                if (strcmp(*word, "port") == 0) {
                        word++;
                        if (!operand(&word, cfg, rule, SPF_DST_PORT))
                                return 0;
                        r->sr_flags |= SPF_DPORT;
                }
        }
        if (strcmp(*word, "icmp-type") == 0) {
                if (!number(*++word, UINT8_MAX, &n))
                        return 0;
                r->sr_icmp_type = n;
                r->sr_flags |= SPF_ICMP_TYPE;
                word++;
        }
        if (strcmp(*word, "fragment") == 0) {
                r->sr_flags |= SPF_FRAGMENT;
                word++;
        }
        if (strcmp(*word, "keep") == 0) {
                if (strcmp(*++word, "state") != 0)
                        return 0;
                r->sr_flags |= SPF_KEEP_STATE;
                word++;
        }
        return **word == '\0' && spf_rule2_valid(rule, cfg->sc_pool, cfg->sc_terms);
}

/* Separate punctuation as well as whitespace, including in compact lists. */
static const char *
parse_line(const char *line, struct spf_config2 *cfg)
{
        char tokens[LINE_SIZE * 2], *out = tokens;
        char *words[MAX_WORDS + 1];
        size_t n = 0;

        while (*line != '\0' && *line != '#') {
                if (*line == ' ' || *line == '\t' || *line == '\r') {
                        line++;
                        continue;
                }
                if (n == MAX_WORDS)
                        return "too many words";
                words[n++] = out;
                if (strchr("{},!", *line) != NULL) {
                        *out++ = *line++;
                } else {
                        do {
                                *out++ = *line++;
                        } while (*line != '\0' && strchr(" \t\r#{}!,", *line) == NULL);
                }
                *out++ = '\0';
        }
        if (n == 0)
                return NULL;
        words[n] = "";
        if (cfg->sc_default == SPF_DISABLED) {
                if (n != 2 || strcmp(words[0], "default") != 0 ||
                    (cfg->sc_default = action(words[1])) == SPF_DISABLED)
                        return "expected 'default pass' or 'default block'";
                return NULL;
        }
        if (strcmp(words[0], "state-limit") == 0) {
                unsigned int limit;

                if (cfg->sc_count != 0 || n != 2 ||
                    !number(words[1], SPF2_STATE_MAX, &limit) ||
                    limit < SPF2_STATE_MIN || (limit & (limit - 1)) != 0)
                        return "expected state-limit followed by a power of two from 512 to 16384 before rules";
                cfg->sc_states = limit;
                return NULL;
        }
        if (strcmp(words[0], "syn-evict") == 0) {
                if (cfg->sc_count != 0 || n != 2 ||
                    (strcmp(words[1], "on") != 0 && strcmp(words[1], "off") != 0))
                        return "expected 'syn-evict on' or 'syn-evict off' before rules";
                cfg->sc_syn_evict = strcmp(words[1], "on") == 0;
                return NULL;
        }
        if (cfg->sc_count == SPF2_MAX_RULES)
                return "too many rules";
        if (!parse_rule(words, cfg, &cfg->sc_rules[cfg->sc_count]))
                return "invalid rule or too many list members";
        cfg->sc_count++;
        return NULL;
}

static int
load_config(const char *path, struct spf_config2 *cfg)
{
        FILE *fp = fopen(path, "r");
        char line[LINE_SIZE];
        size_t len = 0;
        unsigned long lineno = 1;
        const char *error = NULL;
        int ch;

        if (fp == NULL) {
                perror(path);
                return -1;
        }
        while ((ch = fgetc(fp)) != EOF) {
                if (ch == '\n') {
                        line[len] = '\0';
                        error = parse_line(line, cfg);
                        if (error != NULL)
                                break;
                        lineno++;
                        len = 0;
                } else if (ch == '\0' || len == sizeof(line) - 1) {
                        error = "invalid or overlong line";
                        break;
                } else {
                        line[len++] = ch;
                }
        }
        if (ferror(fp)) {
                perror(path);
                fclose(fp);
                return -1;
        }
        fclose(fp);
        if (error == NULL && len != 0) {
                line[len] = '\0';
                error = parse_line(line, cfg);
        }
        if (error == NULL && cfg->sc_default == SPF_DISABLED)
                error = "missing default action";
        if (error != NULL) {
                fprintf(stderr, "%s:%lu: %s\n", path, lineno, error);
                return -1;
        }
        return 0;
}

static int
request(int cmd, void *data, int len, int reply)
{
        struct strioctl sio = { cmd, 0, len, data };
        int fd = open("/dev/ip", O_RDWR);

        if (fd < 0) {
                perror("/dev/ip");
                return -1;
        }
        if (ioctl(fd, I_STR, &sio) < 0) {
                perror("spfctl");
                close(fd);
                return -1;
        }
        close(fd);
        if (sio.ic_len != reply) {
                fprintf(stderr, "spfctl: unexpected reply length\n");
                return -1;
        }
        return 0;
}

static int
status(void)
{
        struct spf_status2 st = { 0 };

        if (request(SPF_STATUS2, &st, sizeof(st), sizeof(st)) != 0)
                return 1;
        if (st.ss_version != SPF_VERSION2 || st.ss_count > SPF2_MAX_RULES ||
            st.ss_default > SPF_BLOCK) {
                fprintf(stderr, "spfctl: unsupported status format\n");
                return 1;
        }
        if (st.ss_default == SPF_DISABLED) {
                puts("disabled");
        } else {
                printf("default %s, %u rule%s, %" PRIu64 " fallback verdicts\n",
                    st.ss_default == SPF_PASS ? "pass" : "block",
                    st.ss_count, st.ss_count == 1 ? "" : "s", st.ss_fallback);
                printf("state-limit %u per family, syn-evict %s\n",
                    st.ss_states, st.ss_syn_evict ? "on" : "off");
                for (unsigned int i = 0; i < st.ss_count; i++)
                        printf("rule %u: %" PRIu64 "\n", i + 1, st.ss_matches[i]);
        }
        return 0;
}

int
main(int argc, char **argv)
{
        static struct spf_config2 cfg = {
                .sc_version = SPF_VERSION2, .sc_states = SPF2_STATE_DEFAULT,
                .sc_syn_evict = 1
        };

        if (argc == 2 && strcmp(argv[1], "status") == 0)
                return status();
        if (argc == 2 && strcmp(argv[1], "disable") == 0) {
                struct spf_config off = { .sc_version = SPF_VERSION };

                return request(SPF_REPLACE, &off, sizeof(off), 0) != 0;
        }
        if (argc == 3 && (strcmp(argv[1], "check") == 0 ||
            strcmp(argv[1], "load") == 0)) {
                if (load_config(argv[2], &cfg) != 0)
                        return 1;
                if (strcmp(argv[1], "check") == 0)
                        return 0;
                return request(SPF_REPLACE2, &cfg, sizeof(cfg), 0) != 0;
        }
        fprintf(stderr, "usage: %s check file | load file | status | disable\n",
            argv[0]);
        return 2;
}
