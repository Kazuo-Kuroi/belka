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

#define LINE_SIZE       512
#define MAX_WORDS       24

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
parse_rule(char **word, struct spf_rule *r)
{
        unsigned int n;

        r->sr_action = action(*word++);
        if (strcmp(*word, "in") == 0 || strcmp(*word, "out") == 0)
                r->sr_direction = strcmp(*word++, "in") == 0 ? SPF_IN : SPF_OUT;
        if (strcmp(*word, "quick") == 0) {
                r->sr_flags |= SPF_QUICK;
                word++;
        }
        if (strcmp(*word, "on") == 0) {
                word++;
                if (strcmp(*word, "lo0") == 0)
                        r->sr_link = SPF_LOOPBACK;
                else if (strcmp(*word, "external") == 0)
                        r->sr_link = SPF_EXTERNAL;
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
                if (!address(r, *++word, r->sr_src, &r->sr_srcbits))
                        return 0;
                word++;
                if (strcmp(*word, "port") == 0) {
                        if (!number(*++word, UINT16_MAX, &n))
                                return 0;
                        r->sr_sport = n;
                        r->sr_flags |= SPF_SPORT;
                        word++;
                }
        }
        if (strcmp(*word, "to") == 0) {
                if (!address(r, *++word, r->sr_dst, &r->sr_dstbits))
                        return 0;
                word++;
                if (strcmp(*word, "port") == 0) {
                        if (!number(*++word, UINT16_MAX, &n))
                                return 0;
                        r->sr_dport = n;
                        r->sr_flags |= SPF_DPORT;
                        word++;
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
        return **word == '\0' && spf_rule_valid(r);
}

static const char *
parse_line(char *line, struct spf_config *cfg)
{
        char *words[MAX_WORDS + 1], *word, *save;
        size_t n = 0;

        word = strchr(line, '#');
        if (word != NULL)
                *word = '\0';
        for (word = strtok_r(line, " \t\r", &save); word != NULL;
            word = strtok_r(NULL, " \t\r", &save)) {
                if (n == MAX_WORDS)
                        return "too many words";
                words[n++] = word;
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
        if (cfg->sc_count == SPF_MAX_RULES)
                return "too many rules";
        if (!parse_rule(words, &cfg->sc_rules[cfg->sc_count]))
                return "invalid rule";
        cfg->sc_count++;
        return NULL;
}

static int
load_config(const char *path, struct spf_config *cfg)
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
        struct spf_status st = { 0 };

        if (request(SPF_STATUS, &st, sizeof(st), sizeof(st)) != 0)
                return 1;
        if (st.ss_version != SPF_VERSION || st.ss_count > SPF_MAX_RULES ||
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
                for (unsigned int i = 0; i < st.ss_count; i++)
                        printf("rule %u: %" PRIu64 "\n", i + 1, st.ss_matches[i]);
        }
        return 0;
}

int
main(int argc, char **argv)
{
        struct spf_config cfg = { .sc_version = SPF_VERSION };

        if (argc == 2 && strcmp(argv[1], "status") == 0)
                return status();
        if (argc == 2 && strcmp(argv[1], "disable") == 0)
                return request(SPF_REPLACE, &cfg, sizeof(cfg), 0) != 0;
        if (argc == 3 && (strcmp(argv[1], "check") == 0 ||
            strcmp(argv[1], "load") == 0)) {
                if (load_config(argv[2], &cfg) != 0)
                        return 1;
                if (strcmp(argv[1], "check") == 0)
                        return 0;
                return request(SPF_REPLACE, &cfg, sizeof(cfg), 0) != 0;
        }
        fprintf(stderr, "usage: %s check file | load file | status | disable\n",
            argv[0]);
        return 2;
}
