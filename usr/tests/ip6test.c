/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/* Exercise IPv6 over the same QEMU Ethernet hub as fwdtest. */
#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stropts.h>
#include <sys/dlpi.h>
#include <unistd.h>

#include "../../sys/netinet/ip6_var.h"

#define ETHERTYPE_IPV6  0x86dd
#define PKTLEN          53

static const uint8_t ifmac[6] = { 0x52, 0x54, 0, 0x12, 0x34, 0x57 };
static const uint8_t local[16] = { 0xfd, [15] = 1 };
static const uint8_t peer[16] = { 0xfd, [15] = 2 };
static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("ip6test: %d: %s\n", __LINE__, #expr);    \
                        failures++;                                     \
                }                                                       \
        } while (0)

static uint16_t
checksum(const uint8_t *pkt)
{
        uint8_t pseudo[PKTLEN] = { 0 };
        uint32_t sum = 0;

        memcpy(pseudo, pkt + 8, 32);
        pseudo[35] = PKTLEN - 40;
        pseudo[39] = 58;
        memcpy(pseudo + 40, pkt + 40, PKTLEN - 40);
        for (size_t i = 0; i < sizeof(pseudo); i++) {
                sum += i % 2 ? pseudo[i] : (unsigned)pseudo[i] << 8;
                if (sum > 0xffff)
                        sum -= 0xffff;
        }
        return (uint16_t)~sum;
}

static void
set_checksum(uint8_t *pkt)
{
        uint16_t sum;

        pkt[42] = pkt[43] = 0;
        sum = checksum(pkt);
        pkt[42] = sum >> 8;
        pkt[43] = sum & 0xff;
}

static int
wait_packet(int fd, int ms)
{
        struct pollfd p = { fd, POLLIN | POLLPRI, 0 };

        return poll(&p, 1, ms);
}

static int
bind_peer(int fd)
{
        dl_bind_req_t req = {
                .dl_primitive = DL_BIND_REQ,
                .dl_sap = ETHERTYPE_IPV6,
                .dl_service_mode = DL_CLDLS
        };
        dl_bind_ack_t ack;
        char buf[128];
        struct strbuf ctl = { 0, sizeof(req), (char *)&req };
        int flags = 0;

        if (putmsg(fd, &ctl, NULL, 0) != 0 || wait_packet(fd, 2000) != 1)
                return -1;
        ctl = (struct strbuf){ sizeof(buf), 0, buf };
        if (getmsg(fd, &ctl, NULL, &flags) != 0 ||
            ctl.len < (int)sizeof(ack))
                return -1;
        memcpy(&ack, buf, sizeof(ack));
        return ack.dl_primitive == DL_BIND_ACK &&
            ack.dl_sap == ETHERTYPE_IPV6 ? 0 : -1;
}

static int
send_echo(int fd, const uint8_t *pkt, int len)
{
        struct {
                dl_unitdata_req_t req;
                uint8_t dest[8];
        } m = {
                .req = {
                        .dl_primitive = DL_UNITDATA_REQ,
                        .dl_dest_addr_length = sizeof(m.dest),
                        .dl_dest_addr_offset = sizeof(m.req)
                }
        };
        uint16_t sap = ETHERTYPE_IPV6;
        struct strbuf ctl = { 0, sizeof(m), (char *)&m };
        struct strbuf data = { 0, len, (char *)pkt };

        memcpy(m.dest, ifmac, sizeof(ifmac));
        memcpy(m.dest + sizeof(ifmac), &sap, sizeof(sap));
        return putmsg(fd, &ctl, &data, 0);
}

static void
check_reply(int fd, const uint8_t *request)
{
        dl_unitdata_ind_t ind;
        char buf[128];
        uint8_t pkt[128];
        struct strbuf ctl = { sizeof(buf), 0, buf };
        struct strbuf data = { sizeof(pkt), 0, (char *)pkt };
        int flags = 0;

        if (wait_packet(fd, 2000) != 1 ||
            getmsg(fd, &ctl, &data, &flags) != 0 ||
            ctl.len < (int)sizeof(ind) || data.len != PKTLEN) {
                CHECK(0 && "expected an Ethernet echo reply");
                return;
        }
        memcpy(&ind, buf, sizeof(ind));
        CHECK(ind.dl_primitive == DL_UNITDATA_IND);
        CHECK(ind.dl_group_address == 0);
        CHECK(ind.dl_src_addr_length == 8);
        CHECK(ind.dl_src_addr_offset <= (unsigned)ctl.len - 8 &&
            memcmp(buf + ind.dl_src_addr_offset, ifmac, sizeof(ifmac)) == 0);
        CHECK(pkt[0] >> 4 == 6 && pkt[4] == 0 && pkt[5] == PKTLEN - 40);
        CHECK(pkt[6] == 58 && pkt[7] > 0);
        CHECK(memcmp(pkt + 8, local, sizeof(local)) == 0);
        CHECK(memcmp(pkt + 24, peer, sizeof(peer)) == 0);
        CHECK(pkt[40] == 129 && pkt[41] == 0 && checksum(pkt) == 0);
        CHECK(memcmp(pkt + 44, request + 44, PKTLEN - 44) == 0);
}

int
main(void)
{
        uint8_t pkt[PKTLEN + 2] = {
                0x60, [5] = PKTLEN - 40, [6] = 58, [7] = 64,
                [40] = 128, [44] = 0x12, [45] = 0x34, [47] = 1,
                [48] = 'B', 'e', 'l', 'k', 'a', 0xab, 0xcd
        };
        struct ip6_ifattach ia = { 0 };
        struct strioctl sio = { IP6_IFATTACH, 2, sizeof(ia), (char *)&ia };
        int ipfd = open("/dev/ip6", O_RDWR);
        int lower = open("/dev/vionet1", O_RDWR);
        int fd = open("/dev/vionet2", O_RDWR);

        CHECK(ipfd >= 0 && lower >= 0 && fd >= 0);
        if (failures != 0)
                return 1;
        CHECK(bind_peer(fd) == 0);
        ia.ia_muxid = ioctl(ipfd, I_LINK, lower);
        CHECK(ia.ia_muxid > 0);
        close(lower);
        CHECK(ioctl(ipfd, I_STR, &sio) == -1 && errno == EINVAL);
        memcpy(ia.ia_addr, local, sizeof(local));
        CHECK(ioctl(ipfd, I_STR, &sio) == 0);
        sio.ic_len = sizeof(ia);
        CHECK(ioctl(ipfd, I_STR, &sio) == -1 && errno == EBUSY);
        if (failures != 0)
                return 1;

        memcpy(pkt + 8, peer, sizeof(peer));
        memcpy(pkt + 24, local, sizeof(local));
        set_checksum(pkt);

        /* The declared payload ends before the trailing Ethernet bytes. */
        CHECK(send_echo(fd, pkt, sizeof(pkt)) == 0);
        check_reply(fd, pkt);

        CHECK(send_echo(fd, pkt, PKTLEN - 1) == 0);
        CHECK(wait_packet(fd, 100) == 0);
        pkt[42] ^= 1;
        CHECK(send_echo(fd, pkt, PKTLEN) == 0);
        CHECK(wait_packet(fd, 100) == 0);

        /* A packet addressed elsewhere with a valid checksum. */
        pkt[39] = 3;
        set_checksum(pkt);
        CHECK(send_echo(fd, pkt, PKTLEN) == 0);
        CHECK(wait_packet(fd, 100) == 0);

        pkt[39] = local[15];
        set_checksum(pkt);
        CHECK(send_echo(fd, pkt, PKTLEN) == 0);
        check_reply(fd, pkt);

        CHECK(ioctl(ipfd, I_UNLINK, ia.ia_muxid) == 0);
        close(fd);
        close(ipfd);
        printf("ip6test: %d failures\n", failures);
        return failures != 0;
}
