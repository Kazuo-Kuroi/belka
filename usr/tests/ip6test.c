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
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stropts.h>
#include <sys/dlpi.h>
#include <unistd.h>

#include "../../sys/netinet/ip6_var.h"

#define ETHERTYPE_IPV6  0x86dd
#define PKTLEN          53
#define NSLEN           64
#define NALEN           72

static const uint8_t ifmac[6] = { 0x52, 0x54, 0, 0x12, 0x34, 0x57 };
static const uint8_t peer_mac[6] = { 0x52, 0x54, 0, 0x12, 0x34, 0x58 };
static const uint8_t group_mac[6] = { 0x33, 0x33, 0xff, 0, 0, 1 };
static const uint8_t local[16] = { 0xfd, 0x51, [15] = 1 };
static const uint8_t peer[16] = { 0xfe, 0x80, [15] = 2 };
static const uint8_t cold_peer[16] = { 0xfd, 0x51, [15] = 3 };
static const uint8_t gateway[16] = { 0xfe, 0x80, [15] = 4 };
static const uint8_t gateway_mac[6] = { 0x52, 0x54, 0, 0x12, 0x34, 0x59 };
static const uint8_t remote[16] = { 0xfd, 0x52, [15] = 2 };
static const uint8_t group[16] = { 0xff, 2, [11] = 1, [12] = 0xff, [15] = 1 };
static const uint8_t unspecified[16];
static uint8_t learned_mac[6];
static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("ip6test: %d: %s\n", __LINE__, #expr);    \
                        failures++;                                     \
                }                                                       \
        } while (0)

static uint16_t
checksum(const uint8_t *pkt, size_t len)
{
        uint8_t pseudo[NALEN] = { 0 };
        uint32_t sum = 0;

        memcpy(pseudo, pkt + 8, 32);
        pseudo[35] = len - 40;
        pseudo[39] = 58;
        memcpy(pseudo + 40, pkt + 40, len - 40);
        for (size_t i = 0; i < len; i++) {
                sum += i % 2 ? pseudo[i] : (unsigned)pseudo[i] << 8;
                if (sum > 0xffff)
                        sum -= 0xffff;
        }
        return (uint16_t)~sum;
}

static void
set_checksum(uint8_t *pkt, size_t len)
{
        uint16_t sum;

        pkt[42] = pkt[43] = 0;
        sum = checksum(pkt, len);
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
send_packet(int fd, const uint8_t *dest, const uint8_t *pkt, int len)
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

        memcpy(m.dest, dest, sizeof(ifmac));
        memcpy(m.dest + sizeof(ifmac), &sap, sizeof(sap));
        return putmsg(fd, &ctl, &data, 0);
}

static int
join_multicast(int fd, const uint8_t *mac)
{
        struct {
                dl_enabmulti_req_t req;
                uint8_t addr[6];
        } m = {
                .req = {
                        .dl_primitive = DL_ENABMULTI_REQ,
                        .dl_addr_length = sizeof(m.addr),
                        .dl_addr_offset = sizeof(m.req)
                }
        };
        struct strbuf ctl = { 0, sizeof(m), (char *)&m };
        dl_ok_ack_t ack;
        int flags = 0;

        memcpy(m.addr, mac, sizeof(m.addr));
        if (putmsg(fd, &ctl, NULL, 0) != 0 || wait_packet(fd, 2000) != 1)
                return -1;
        ctl = (struct strbuf){ sizeof(ack), 0, (char *)&ack };
        if (getmsg(fd, &ctl, NULL, &flags) != 0 ||
            ctl.len != (int)sizeof(ack))
                return -1;
        return ack.dl_primitive == DL_OK_ACK &&
            ack.dl_correct_primitive == DL_ENABMULTI_REQ ? 0 : -1;
}

static int
receive_packet(int fd, uint8_t *pkt, int len, const uint8_t *dest)
{
        dl_unitdata_ind_t ind;
        char buf[128];
        struct strbuf ctl = { sizeof(buf), 0, buf };
        struct strbuf data = { len, 0, (char *)pkt };
        int flags = 0;

        if (wait_packet(fd, 3000) != 1 ||
            getmsg(fd, &ctl, &data, &flags) != 0 ||
            ctl.len < (int)sizeof(ind) || data.len != len)
                return -1;
        memcpy(&ind, buf, sizeof(ind));
        if (ind.dl_primitive != DL_UNITDATA_IND ||
            ind.dl_src_addr_length != 8 || ind.dl_dest_addr_length != 8 ||
            ind.dl_src_addr_offset > (unsigned)ctl.len - 8 ||
            ind.dl_dest_addr_offset > (unsigned)ctl.len - 8 ||
            memcmp(buf + ind.dl_src_addr_offset, ifmac, sizeof(ifmac)) != 0 ||
            memcmp(buf + ind.dl_dest_addr_offset, dest, sizeof(ifmac)) != 0)
                return -1;
        return 0;
}

static void
check_reply(int fd, const uint8_t *request, const uint8_t *mac)
{
        uint8_t pkt[PKTLEN];

        if (receive_packet(fd, pkt, sizeof(pkt), mac) != 0) {
                CHECK(0 && "expected an Ethernet echo reply");
                return;
        }
        CHECK(pkt[0] >> 4 == 6 && pkt[4] == 0 && pkt[5] == PKTLEN - 40);
        CHECK(pkt[6] == 58 && pkt[7] > 0);
        CHECK(memcmp(pkt + 8, local, sizeof(local)) == 0);
        CHECK(memcmp(pkt + 24, request + 8, 16) == 0);
        CHECK(pkt[40] == 129 && pkt[41] == 0 && checksum(pkt, PKTLEN) == 0);
        CHECK(memcmp(pkt + 44, request + 44, PKTLEN - 44) == 0);
}

static void
check_dad_probe(int fd)
{
        uint8_t pkt[NSLEN];

        if (receive_packet(fd, pkt, sizeof(pkt), group_mac) != 0) {
                CHECK(0 && "expected a DAD solicitation");
                return;
        }
        CHECK(pkt[0] >> 4 == 6 && pkt[4] == 0 && pkt[5] == NSLEN - 40);
        CHECK(pkt[6] == 58 && pkt[7] == 255);
        CHECK(memcmp(pkt + 8, unspecified, 16) == 0);
        CHECK(memcmp(pkt + 24, group, 16) == 0);
        CHECK(pkt[40] == 135 && pkt[41] == 0 && checksum(pkt, NSLEN) == 0);
        CHECK(memcmp(pkt + 48, local, 16) == 0);
}

static void
resolve_neighbor(int fd)
{
        uint8_t req[NALEN] = { 0x60, [5] = NALEN - 40, [6] = 58,
            [7] = 254, [40] = 135, [64] = 1, [65] = 1 };
        uint8_t reply[NALEN];

        memcpy(req + 8, peer, 16);
        memcpy(req + 24, group, 16);
        memcpy(req + 48, local, 16);
        memcpy(req + 66, peer_mac, sizeof(peer_mac));

        set_checksum(req, sizeof(req));
        CHECK(send_packet(fd, group_mac, req, sizeof(req)) == 0);
        CHECK(wait_packet(fd, 100) == 0);

        req[7] = 255;
        req[65] = 0;
        set_checksum(req, sizeof(req));
        CHECK(send_packet(fd, group_mac, req, sizeof(req)) == 0);
        CHECK(wait_packet(fd, 100) == 0);

        req[65] = 1;
        set_checksum(req, sizeof(req));
        CHECK(send_packet(fd, group_mac, req, sizeof(req)) == 0);
        if (receive_packet(fd, reply, sizeof(reply), peer_mac) != 0) {
                CHECK(0 && "expected a solicited Neighbor Advertisement");
                return;
        }
        CHECK(reply[0] >> 4 == 6 && reply[4] == 0 && reply[5] == NALEN - 40);
        CHECK(reply[6] == 58 && reply[7] == 255);
        CHECK(memcmp(reply + 8, local, 16) == 0);
        CHECK(memcmp(reply + 24, peer, 16) == 0);
        CHECK(reply[40] == 136 && reply[41] == 0 &&
            checksum(reply, NALEN) == 0);
        CHECK(reply[44] == 0x60 && memcmp(reply + 48, local, 16) == 0);
        CHECK(reply[64] == 2 && reply[65] == 1);
        memcpy(learned_mac, reply + 66, sizeof(learned_mac));
        CHECK(memcmp(learned_mac, ifmac, sizeof(ifmac)) == 0);
}

static void
check_duplicate(int ipfd)
{
        int fd = open("/dev/vionet2", O_RDWR);
        struct ip6_ifattach ia = { .ia_prefixlen = 64 };
        struct strioctl sio = { IP6_IFATTACH, 4,
            offsetof(struct ip6_ifattach, ia_prefixlen), (char *)&ia };

        CHECK(fd >= 0);
        if (fd < 0)
                return;
        ia.ia_muxid = ioctl(ipfd, I_LINK, fd);
        close(fd);
        CHECK(ia.ia_muxid > 0);
        if (ia.ia_muxid <= 0)
                return;
        memcpy(ia.ia_addr, local, sizeof(local));
        CHECK(ioctl(ipfd, I_STR, &sio) == -1 && errno == EADDRINUSE);
        CHECK(ioctl(ipfd, I_UNLINK, ia.ia_muxid) == 0);
}

static void
check_solicitation(int fd, const uint8_t *target, const uint8_t *mac)
{
        uint8_t ns[NALEN], dst[16];

        memcpy(dst, group, sizeof(dst));
        memcpy(dst + 13, target + 13, 3);
        if (receive_packet(fd, ns, sizeof(ns), mac) != 0) {
                CHECK(0 && "expected a next-hop Neighbor Solicitation");
                return;
        }
        CHECK(ns[0] >> 4 == 6 && ns[4] == 0 && ns[5] == NALEN - 40);
        CHECK(ns[6] == 58 && ns[7] == 255);
        CHECK(memcmp(ns + 8, local, 16) == 0);
        CHECK(memcmp(ns + 24, dst, 16) == 0);
        CHECK(ns[40] == 135 && ns[41] == 0 && checksum(ns, NALEN) == 0);
        CHECK(memcmp(ns + 48, target, 16) == 0);
        CHECK(ns[64] == 1 && ns[65] == 1);
        CHECK(memcmp(ns + 66, ifmac, sizeof(ifmac)) == 0);
}

static void
advertise(int fd, const uint8_t *addr, const uint8_t *mac)
{
        uint8_t na[NALEN] = { 0x60, [5] = NALEN - 40, [6] = 58,
            [7] = 255, [40] = 136, [44] = 0x60, [64] = 2, [65] = 1 };

        memcpy(na + 8, addr, 16);
        memcpy(na + 24, local, 16);
        memcpy(na + 48, addr, 16);
        memcpy(na + 66, mac, 6);
        set_checksum(na, sizeof(na));
        CHECK(send_packet(fd, learned_mac, na, sizeof(na)) == 0);
}

static void
check_cold_neighbor(int fd, uint8_t *echo)
{
        const uint8_t mac[6] = { 0x33, 0x33, 0xff, 0, 0, 3 };

        CHECK(join_multicast(fd, mac) == 0);
        memcpy(echo + 8, cold_peer, 16);
        set_checksum(echo, PKTLEN);
        CHECK(send_packet(fd, learned_mac, echo, PKTLEN) == 0);
        check_solicitation(fd, cold_peer, mac);
        /* Ignore the first probe and reply to its retransmission. */
        check_solicitation(fd, cold_peer, mac);
        advertise(fd, cold_peer, peer_mac);
        check_reply(fd, echo, peer_mac);
        CHECK(send_packet(fd, learned_mac, echo, PKTLEN) == 0);
        check_reply(fd, echo, peer_mac);
}

static int
route_ioctl(int ipfd, int cmd, struct ip6_route *rt)
{
        struct strioctl sio = { cmd, 2, sizeof(*rt), (char *)rt };

        return ioctl(ipfd, I_STR, &sio);
}

static void
check_route(int ipfd, int muxid, int peerfd, uint8_t *echo)
{
        struct ip6_route subnet = { .ir_muxid = muxid, .ir_prefixlen = 65,
            .ir_prefix = { 0xfd, 0x52 } };
        struct ip6_route fallback = { .ir_muxid = muxid,
            .ir_gateway = { 0xfe, 0x80, [15] = 5 } };
        const uint8_t mac[6] = { 0x33, 0x33, 0xff, 0, 0, 4 };
        int fd = open("/dev/e1000g0", O_RDWR);

        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(bind_peer(fd) == 0);
        CHECK(join_multicast(fd, mac) == 0);

        memcpy(echo + 8, remote, 16);
        set_checksum(echo, PKTLEN);
        CHECK(send_packet(peerfd, learned_mac, echo, PKTLEN) == 0);
        CHECK(wait_packet(peerfd, 100) == 0);
        CHECK(wait_packet(fd, 100) == 0);

        memcpy(subnet.ir_gateway, gateway, 16);
        subnet.ir_prefix[15] = 1;
        CHECK(route_ioctl(ipfd, IP6_ROUTEADD, &subnet) == -1 &&
            errno == EINVAL);
        subnet.ir_prefix[15] = 0;
        CHECK(route_ioctl(ipfd, IP6_ROUTEADD, &subnet) == 0);
        CHECK(route_ioctl(ipfd, IP6_ROUTEADD, &subnet) == -1 &&
            errno == EEXIST);
        CHECK(route_ioctl(ipfd, IP6_ROUTEADD, &fallback) == 0);
        CHECK(send_packet(peerfd, learned_mac, echo, PKTLEN) == 0);
        check_solicitation(fd, gateway, mac);
        advertise(fd, gateway, gateway_mac);
        check_reply(fd, echo, gateway_mac);
        CHECK(wait_packet(peerfd, 100) == 0);

        CHECK(route_ioctl(ipfd, IP6_ROUTEDEL, &fallback) == 0);
        CHECK(route_ioctl(ipfd, IP6_ROUTEDEL, &subnet) == 0);
        CHECK(route_ioctl(ipfd, IP6_ROUTEDEL, &subnet) == -1 &&
            errno == ESRCH);
        CHECK(send_packet(peerfd, learned_mac, echo, PKTLEN) == 0);
        CHECK(wait_packet(fd, 100) == 0);
        close(fd);
}

int
main(void)
{
        uint8_t pkt[PKTLEN + 2] = {
                0x60, [5] = PKTLEN - 40, [6] = 58, [7] = 64,
                [40] = 128, [44] = 0x12, [45] = 0x34, [47] = 1,
                [48] = 'B', 'e', 'l', 'k', 'a', 0xab, 0xcd
        };
        struct ip6_ifattach ia = { .ia_prefixlen = 97 };
        struct strioctl sio = { IP6_IFATTACH, 4, sizeof(ia), (char *)&ia };
        int ipfd = open("/dev/ip6", O_RDWR);
        int lower = open("/dev/vionet1", O_RDWR);
        int fd = open("/dev/vionet2", O_RDWR);

        CHECK(ipfd >= 0 && lower >= 0 && fd >= 0);
        if (failures != 0)
                return 1;
        CHECK(bind_peer(fd) == 0);
        CHECK(join_multicast(fd, group_mac) == 0);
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

        check_dad_probe(fd);
        resolve_neighbor(fd);
        check_duplicate(ipfd);
        if (failures != 0)
                return 1;

        memcpy(pkt + 8, peer, sizeof(peer));
        memcpy(pkt + 24, local, sizeof(local));
        set_checksum(pkt, PKTLEN);

        /* The declared payload ends before the trailing Ethernet bytes. */
        CHECK(send_packet(fd, learned_mac, pkt, sizeof(pkt)) == 0);
        check_reply(fd, pkt, peer_mac);

        CHECK(send_packet(fd, learned_mac, pkt, PKTLEN - 1) == 0);
        CHECK(wait_packet(fd, 100) == 0);
        pkt[42] ^= 1;
        CHECK(send_packet(fd, learned_mac, pkt, PKTLEN) == 0);
        CHECK(wait_packet(fd, 100) == 0);

        /* A packet addressed elsewhere with a valid checksum. */
        pkt[39] = 9;
        set_checksum(pkt, PKTLEN);
        CHECK(send_packet(fd, learned_mac, pkt, PKTLEN) == 0);
        CHECK(wait_packet(fd, 100) == 0);

        pkt[39] = local[15];
        set_checksum(pkt, PKTLEN);
        CHECK(send_packet(fd, learned_mac, pkt, PKTLEN) == 0);
        check_reply(fd, pkt, peer_mac);

        check_cold_neighbor(fd, pkt);
        check_route(ipfd, ia.ia_muxid, fd, pkt);
        CHECK(ioctl(ipfd, I_UNLINK, ia.ia_muxid) == 0);
        close(fd);
        close(ipfd);
        printf("ip6test: %d failures\n", failures);
        return failures != 0;
}
