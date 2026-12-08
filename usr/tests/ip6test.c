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
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

#include "../../sys/netinet/ip6_var.h"
#include "../../sys/sys/spf.h"

#define ETHERTYPE_IPV6  0x86dd
#define PKTLEN          53
#define NSLEN           64
#define NALEN           72
#define RSLEN           56
#define RALEN           56

static const uint8_t ifmac[6] = { 0x52, 0x54, 0, 0x12, 0x34, 0x57 };
static const uint8_t peer_mac[6] = { 0x52, 0x54, 0, 0x12, 0x34, 0x58 };
static const uint8_t group_mac[6] = { 0x33, 0x33, 0xff, 0, 0, 1 };
static const uint8_t local[16] = { 0xfd, 0x51, [15] = 1 };
static const uint8_t peer[16] = { 0xfe, 0x80, [15] = 2 };
static const uint8_t cold_peer[16] = { 0xfd, 0x51, [15] = 3 };
static const uint8_t gateway[16] = { 0xfe, 0x80, [15] = 4 };
static const uint8_t router[16] = { 0xfe, 0x80, [15] = 6 };
static const uint8_t allnodes[16] = { 0xff, 2, [15] = 1 };
static const uint8_t allrouters[16] = { 0xff, 2, [15] = 2 };
static const uint8_t allnodes_mac[6] = { 0x33, 0x33, 0, 0, 0, 1 };
static const uint8_t allrouters_mac[6] = { 0x33, 0x33, 0, 0, 0, 2 };
static const uint8_t gateway_mac[6] = { 0x52, 0x54, 0, 0x12, 0x34, 0x59 };
static const uint8_t remote[16] = { 0xfd, 0x52, [15] = 2 };
static const uint8_t group[16] = { 0xff, 2, [11] = 1, [12] = 0xff, [15] = 1 };
static const uint8_t unspecified[16];
static const uint8_t loopaddr[16] = { [15] = 1 };
static uint8_t learned_mac[6];
static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("ip6test: %d: %s\n", __LINE__, #expr);    \
                        failures++;                                     \
                }                                                       \
        } while (0)

static uint32_t
checksum_words(const uint8_t *p, size_t len, uint32_t sum)
{
        for (; len >= 2; p += 2, len -= 2)
                sum += (unsigned int)p[0] << 8 | p[1];
        if (len != 0)
                sum += (unsigned int)p[0] << 8;
        return sum;
}

static uint16_t
checksum_proto(const uint8_t *pkt, size_t len, unsigned int proto)
{
        uint32_t sum = checksum_words(pkt + 8, 32, len - 40 + proto);

        sum = checksum_words(pkt + 40, len - 40, sum);
        while (sum > 0xffff)
                sum = (sum & 0xffff) + (sum >> 16);
        return (uint16_t)~sum;
}

static uint16_t
checksum(const uint8_t *pkt, size_t len)
{
        return checksum_proto(pkt, len, 58);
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
read_packet(int fd, uint8_t *pkt, int capacity, const uint8_t *dest)
{
        dl_unitdata_ind_t ind;
        char buf[128];
        struct strbuf ctl = { sizeof(buf), 0, buf };
        struct strbuf data = { capacity, 0, (char *)pkt };
        int flags = 0;

        if (wait_packet(fd, 3000) != 1 ||
            getmsg(fd, &ctl, &data, &flags) != 0 ||
            ctl.len < (int)sizeof(ind) || data.len < 0)
                return -1;
        memcpy(&ind, buf, sizeof(ind));
        if (ind.dl_primitive != DL_UNITDATA_IND ||
            ind.dl_src_addr_length != 8 || ind.dl_dest_addr_length != 8 ||
            ind.dl_src_addr_offset > (unsigned)ctl.len - 8 ||
            ind.dl_dest_addr_offset > (unsigned)ctl.len - 8 ||
            memcmp(buf + ind.dl_src_addr_offset, ifmac, sizeof(ifmac)) != 0 ||
            (dest != NULL &&
            memcmp(buf + ind.dl_dest_addr_offset, dest, sizeof(ifmac)) != 0))
                return -1;
        return data.len;
}

static int
receive_packet(int fd, uint8_t *pkt, int len, const uint8_t *dest)
{
        return read_packet(fd, pkt, len, dest) == len ? 0 : -1;
}

static int
check_reply(int fd, const uint8_t *request, const uint8_t *mac)
{
        uint8_t pkt[PKTLEN];

        if (receive_packet(fd, pkt, sizeof(pkt), mac) != 0) {
                CHECK(0 && "expected an Ethernet echo reply");
                return -1;
        }
        CHECK(pkt[0] >> 4 == 6 && pkt[4] == 0 && pkt[5] == PKTLEN - 40);
        CHECK(pkt[6] == 58 && pkt[7] > 0);
        CHECK(memcmp(pkt + 8, request + 24, 16) == 0);
        CHECK(memcmp(pkt + 24, request + 8, 16) == 0);
        CHECK(pkt[40] == 129 && pkt[41] == 0 && checksum(pkt, PKTLEN) == 0);
        CHECK(memcmp(pkt + 44, request + 44, PKTLEN - 44) == 0);
        return pkt[7];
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
advertise(int fd, const uint8_t *addr, const uint8_t *mac, int is_router)
{
        uint8_t na[NALEN] = { 0x60, [5] = NALEN - 40, [6] = 58,
            [7] = 255, [40] = 136, [44] = 0x60, [64] = 2, [65] = 1 };

        if (is_router)
                na[44] |= 0x80;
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
        advertise(fd, cold_peer, peer_mac, 0);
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

static struct sockaddr_in6
socket_address6(const uint8_t *addr, unsigned int port, uint32_t scope)
{
        struct sockaddr_in6 sin = { .sin6_family = AF_INET6,
            .sin6_port = htons(port), .sin6_scope_id = scope };

        memcpy(&sin.sin6_addr, addr, 16);
        return sin;
}

static void
check_udp_wire(int fd, const uint8_t *dst, uint32_t scope,
    const uint8_t *mac)
{
        static const char text[] = "routed UDPv6";
        struct sockaddr_in6 to = socket_address6(dst, 37851, scope);
        int sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        uint8_t pkt[48 + sizeof(text)];

        CHECK(sock >= 0);
        if (sock < 0)
                return;
        CHECK(sendto(sock, text, sizeof(text), 0,
            (const struct sockaddr *)&to, sizeof(to)) == sizeof(text));
        if (receive_packet(fd, pkt, sizeof(pkt), mac) != 0) {
                CHECK(0 && "expected UDPv6 on Ethernet");
                close(sock);
                return;
        }
        CHECK(pkt[0] >> 4 == 6 && pkt[6] == 17 && pkt[7] > 0);
        CHECK(memcmp(pkt + 8, local, 16) == 0 && memcmp(pkt + 24, dst, 16) == 0);
        CHECK(pkt[42] == (37851 >> 8) && pkt[43] == (37851 & 0xff));
        CHECK((pkt[46] != 0 || pkt[47] != 0) &&
            checksum_proto(pkt, sizeof(pkt), 17) == 0);
        CHECK(memcmp(pkt + 48, text, sizeof(text)) == 0);
        close(sock);
}

static void check_tcp_wire(int, const uint8_t *, uint32_t, const uint8_t *,
    int);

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
        advertise(fd, gateway, gateway_mac, 1);
        check_reply(fd, echo, gateway_mac);
        CHECK(wait_packet(peerfd, 100) == 0);
        check_udp_wire(fd, remote, 0, gateway_mac);
        check_tcp_wire(fd, remote, 0, gateway_mac, 0);

        CHECK(route_ioctl(ipfd, IP6_ROUTEDEL, &fallback) == 0);
        CHECK(route_ioctl(ipfd, IP6_ROUTEDEL, &subnet) == 0);
        CHECK(route_ioctl(ipfd, IP6_ROUTEDEL, &subnet) == -1 &&
            errno == ESRCH);
        CHECK(send_packet(peerfd, learned_mac, echo, PKTLEN) == 0);
        CHECK(wait_packet(fd, 100) == 0);
        close(fd);
}

static void
check_router_solicitation(int fd, const uint8_t *source)
{
        uint8_t rs[RSLEN];

        if (receive_packet(fd, rs, sizeof(rs), allrouters_mac) != 0) {
                CHECK(0 && "expected a Router Solicitation");
                return;
        }
        CHECK(rs[0] >> 4 == 6 && rs[4] == 0 && rs[5] == RSLEN - 40);
        CHECK(rs[6] == 58 && rs[7] == 255);
        CHECK(memcmp(rs + 8, source, 16) == 0);
        CHECK(memcmp(rs + 24, allrouters, 16) == 0);
        CHECK(rs[40] == 133 && rs[41] == 0 && checksum(rs, RSLEN) == 0);
        CHECK(rs[48] == 1 && rs[49] == 1);
        CHECK(memcmp(rs + 50, ifmac, sizeof(ifmac)) == 0);
}

static void
send_router_adv(int fd, unsigned int lifetime, const uint8_t *src,
    unsigned int hlim, int lladdr_len)
{
        uint8_t ra[RALEN + 8] = { 0x60, [6] = 58, [40] = 134, [44] = 41 };
        size_t len = lladdr_len >= 0 ? sizeof(ra) : RALEN;

        ra[5] = len - 40;
        ra[7] = hlim;
        ra[46] = lifetime >> 8;
        ra[47] = lifetime & 0xff;
        memcpy(ra + 8, src, 16);
        memcpy(ra + 24, allnodes, 16);
        if (lladdr_len >= 0) {
                ra[56] = 1;
                ra[57] = lladdr_len;
                memcpy(ra + 58, gateway_mac, sizeof(gateway_mac));
        }
        set_checksum(ra, len);
        CHECK(send_packet(fd, allnodes_mac, ra, len) == 0);
}

static void
no_routed_reply(int routerfd, int from, const uint8_t *echo)
{
        CHECK(send_packet(from, learned_mac, echo, PKTLEN) == 0);
        CHECK(wait_packet(routerfd, 125) == 0);
}

static void
check_router(int from, uint8_t *echo)
{
        const uint8_t mac[6] = { 0x33, 0x33, 0xff, 0, 0, 6 };
        int fd = open("/dev/e1000g0", O_RDWR);

        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(bind_peer(fd) == 0);
        CHECK(join_multicast(fd, mac) == 0);

        memcpy(echo + 8, remote, 16);
        set_checksum(echo, PKTLEN);
        send_router_adv(fd, 30, router, 254, 1);
        no_routed_reply(fd, from, echo);
        send_router_adv(fd, 30, remote, 255, 1);
        no_routed_reply(fd, from, echo);
        send_router_adv(fd, 30, router, 255, 0);
        no_routed_reply(fd, from, echo);

        /* A router without a link-layer option still needs resolution. */
        send_router_adv(fd, 2, router, 255, -1);
        CHECK(send_packet(from, learned_mac, echo, PKTLEN) == 0);
        check_solicitation(fd, router, mac);
        advertise(fd, router, gateway_mac, 1);
        CHECK(check_reply(fd, echo, gateway_mac) == 41);
        CHECK(poll(NULL, 0, 2200) == 0);
        no_routed_reply(fd, from, echo);

        /* Refresh it, then withdraw the route without touching the link. */
        send_router_adv(fd, 30, router, 255, 1);
        CHECK(send_packet(from, learned_mac, echo, PKTLEN) == 0);
        CHECK(check_reply(fd, echo, gateway_mac) == 41);
        send_router_adv(fd, 0, router, 255, 1);
        no_routed_reply(fd, from, echo);

        /* A Neighbor Advertisement can also demote a default router. */
        send_router_adv(fd, 30, router, 255, 1);
        CHECK(send_packet(from, learned_mac, echo, PKTLEN) == 0);
        CHECK(check_reply(fd, echo, gateway_mac) == 41);
        advertise(fd, router, gateway_mac, 0);
        no_routed_reply(fd, from, echo);
        close(fd);
}

#define LARGE_ECHO_LEN  1451
#define PTB_QUOTE_LEN   104

static void
put32(uint8_t *p, uint32_t value)
{
        p[0] = value >> 24;
        p[1] = value >> 16;
        p[2] = value >> 8;
        p[3] = value & 0xff;
}

static void
send_link_mtu(int fd, uint32_t mtu)
{
        uint8_t ra[RALEN + 8] = { 0x60, [5] = RALEN + 8 - 40, [6] = 58,
            [7] = 255, [40] = 134, [56] = 5, [57] = 1 };

        memcpy(ra + 8, peer, 16);
        memcpy(ra + 24, allnodes, 16);
        put32(ra + 60, mtu);
        set_checksum(ra, sizeof(ra));
        CHECK(send_packet(fd, allnodes_mac, ra, sizeof(ra)) == 0);
}

static void
send_packet_too_big(int fd, const uint8_t *sent, uint32_t mtu, int corrupt)
{
        uint8_t err[48 + PTB_QUOTE_LEN] = { 0x60,
            [5] = 8 + PTB_QUOTE_LEN, [6] = 58, [7] = 64, [40] = 2 };

        memcpy(err + 8, peer, 16);
        memcpy(err + 24, sent + 8, 16);
        put32(err + 44, mtu);
        memcpy(err + 48, sent, PTB_QUOTE_LEN);
        err[48] |= 0x0a;                /* Router changed the traffic class. */
        err[55]--;                      /* The quoted Hop Limit was decremented. */
        if (corrupt)
                err[48 + 88] ^= 1;
        set_checksum(err, sizeof(err));
        CHECK(send_packet(fd, learned_mac, err, sizeof(err)) == 0);
}

static int
check_large_echo(const uint8_t *wire, const uint8_t *req)
{
        CHECK(wire[0] >> 4 == 6 && wire[6] == 58 && wire[7] > 0);
        CHECK(wire[4] == req[4] && wire[5] == req[5]);
        CHECK(memcmp(wire + 8, req + 24, 16) == 0);
        CHECK(memcmp(wire + 24, req + 8, 16) == 0);
        CHECK(wire[40] == 129 && wire[41] == 0);
        CHECK(checksum(wire, LARGE_ECHO_LEN) == 0);
        CHECK(memcmp(wire + 44, req + 44, LARGE_ECHO_LEN - 44) == 0);
        return failures == 0;
}

static int
read_large_echo(int fd, const uint8_t *req, uint8_t *wire)
{
        if (receive_packet(fd, wire, LARGE_ECHO_LEN, peer_mac) != 0) {
                CHECK(0 && "expected one unfragmented IPv6 datagram");
                return 0;
        }
        return check_large_echo(wire, req);
}

static int
read_fragmented_echo(int fd, const uint8_t *req, unsigned int mtu,
    uint8_t *first)
{
        uint8_t last[LARGE_ECHO_LEN], packet[LARGE_ECHO_LEN];
        size_t chunk = (mtu - 48) & ~(size_t)7;
        size_t tail = LARGE_ECHO_LEN - 40 - chunk;
        size_t length[2] = { 48 + chunk, 48 + tail };
        const uint8_t *frames[2] = { first, last };

        if (receive_packet(fd, first, length[0], peer_mac) != 0 ||
            receive_packet(fd, last, length[1], peer_mac) != 0) {
                CHECK(0 && "expected two IPv6 fragments within the MTU");
                return 0;
        }
        for (size_t i = 0; i < 2; i++) {
                const uint8_t *f = frames[i];
                size_t plen = (size_t)f[4] << 8 | f[5];
                size_t offset = (size_t)f[42] << 8 | f[43];

                CHECK(f[0] >> 4 == 6 && f[6] == 44 && f[7] > 0);
                CHECK(plen + 40 == length[i]);
                CHECK(f[40] == 58 && f[41] == 0);
                CHECK(offset == (i == 0 ? 1 : chunk));
                CHECK(memcmp(f + 8, req + 24, 16) == 0);
                CHECK(memcmp(f + 24, req + 8, 16) == 0);
        }
        CHECK(memcmp(first + 44, last + 44, 4) == 0);
        memcpy(packet, first, 40);
        packet[4] = req[4];
        packet[5] = req[5];
        packet[6] = 58;
        memcpy(packet + 40, first + 48, chunk);
        memcpy(packet + 40 + chunk, last + 48, tail);
        return check_large_echo(packet, req);
}

static void
check_mtu(int fd)
{
        uint8_t req[LARGE_ECHO_LEN] = { 0x60,
            [4] = (LARGE_ECHO_LEN - 40) >> 8,
            [5] = (LARGE_ECHO_LEN - 40) & 0xff, [6] = 58, [7] = 64,
            [40] = 128, [44] = 0x67, [45] = 0x29, [47] = 1 };
        uint8_t original[LARGE_ECHO_LEN], cold_original[LARGE_ECHO_LEN];
        uint8_t wire[LARGE_ECHO_LEN];

        advertise(fd, peer, peer_mac, 0);
        memcpy(req + 8, peer, 16);
        memcpy(req + 24, local, 16);
        for (size_t i = 48; i < sizeof(req); i++)
                req[i] = (uint8_t)i;
        set_checksum(req, sizeof(req));

        send_link_mtu(fd, 1279);
        CHECK(send_packet(fd, learned_mac, req, sizeof(req)) == 0);
        if (!read_large_echo(fd, req, original))
                return;

        send_packet_too_big(fd, original, 1320, 1);
        send_packet_too_big(fd, original, 1279, 0);
        CHECK(send_packet(fd, learned_mac, req, sizeof(req)) == 0);
        if (!read_large_echo(fd, req, wire))
                return;

        send_packet_too_big(fd, original, 1400, 0);
        CHECK(send_packet(fd, learned_mac, req, sizeof(req)) == 0);
        if (!read_fragmented_echo(fd, req, 1400, wire))
                return;

        /* The router can return feedback about a fragment, too. */
        send_packet_too_big(fd, wire, 1320, 0);
        send_packet_too_big(fd, original, 1440, 0);
        CHECK(send_packet(fd, learned_mac, req, sizeof(req)) == 0);
        if (!read_fragmented_echo(fd, req, 1320, wire))
                return;

        /* Path feedback doesn't affect another destination on the link. */
        memcpy(req + 8, cold_peer, 16);
        set_checksum(req, sizeof(req));
        CHECK(send_packet(fd, learned_mac, req, sizeof(req)) == 0);
        if (!read_large_echo(fd, req, cold_original))
                return;

        send_link_mtu(fd, 1280);
        send_link_mtu(fd, 1501);
        CHECK(send_packet(fd, learned_mac, req, sizeof(req)) == 0);
        if (!read_fragmented_echo(fd, req, 1280, wire))
                return;

        /* Remember earlier path feedback across a change of the link MTU. */
        send_packet_too_big(fd, cold_original, 1360, 0);
        send_link_mtu(fd, 1500);
        CHECK(send_packet(fd, learned_mac, req, sizeof(req)) == 0);
        if (!read_fragmented_echo(fd, req, 1360, wire))
                return;
        memcpy(req + 8, peer, 16);
        set_checksum(req, sizeof(req));
        CHECK(send_packet(fd, learned_mac, req, sizeof(req)) == 0);
        (void)read_fragmented_echo(fd, req, 1320, wire);
}

static void
check_parameter_problem(int fd, const uint8_t *invoking, size_t len,
    uint8_t code, uint8_t pointer)
{
        uint8_t err[1280];

        if (receive_packet(fd, err, 48 + len, peer_mac) != 0) {
                CHECK(0 && "expected an ICMPv6 Parameter Problem");
                return;
        }
        CHECK(err[6] == 58 && err[40] == 4 && err[41] == code);
        CHECK(memcmp(err + 8, invoking + 24, 16) == 0);
        CHECK(memcmp(err + 24, invoking + 8, 16) == 0);
        CHECK(err[44] == 0 && err[45] == 0 && err[46] == 0 &&
            err[47] == pointer);
        CHECK(memcmp(err + 48, invoking, len) == 0);
        CHECK(checksum(err, 48 + len) == 0);
}

static void
check_extension_headers(int fd)
{
        uint8_t echo[PKTLEN] = { 0x60, [5] = PKTLEN - 40, [6] = 58,
            [7] = 64, [40] = 128, [44] = 0x1e, [47] = 1, [52] = 'X' };
        uint8_t wire[PKTLEN + 16];

        memcpy(echo + 8, peer, 16);
        memcpy(echo + 24, local, 16);
        set_checksum(echo, sizeof(echo));
        memcpy(wire, echo, 40);
        wire[5] += 16;
        wire[6] = 0;
        memset(wire + 40, 0, 16);
        wire[40] = 60;
        wire[42] = 1;                   /* PadN of four bytes. */
        wire[43] = 4;
        wire[48] = 58;
        wire[50] = 0x1e;                /* Unknown option with action 00. */
        wire[51] = 4;
        memcpy(wire + 56, echo + 40, PKTLEN - 40);
        CHECK(send_packet(fd, learned_mac, wire, sizeof(wire)) == 0);
        (void)check_reply(fd, echo, peer_mac);

        wire[51] = 5;                   /* Option overruns its header. */
        CHECK(send_packet(fd, learned_mac, wire, sizeof(wire)) == 0);
        CHECK(wait_packet(fd, 125) == 0);
        wire[51] = 4;
        wire[50] = 0x5e;                /* Unknown option with action 01. */
        CHECK(send_packet(fd, learned_mac, wire, sizeof(wire)) == 0);
        CHECK(wait_packet(fd, 125) == 0);
        wire[50] = 0x9e;                /* Unknown option with action 10. */
        CHECK(send_packet(fd, learned_mac, wire, sizeof(wire)) == 0);
        check_parameter_problem(fd, wire, sizeof(wire), 2, 50);

        wire[40] = 43;
        wire[50] = 253;                 /* Unknown routing type. */
        wire[51] = 0;
        CHECK(send_packet(fd, learned_mac, wire, sizeof(wire)) == 0);
        (void)check_reply(fd, echo, peer_mac);
        wire[51] = 1;                   /* Segments Left requires a route. */
        CHECK(send_packet(fd, learned_mac, wire, sizeof(wire)) == 0);
        check_parameter_problem(fd, wire, sizeof(wire), 0, 50);
        wire[40] = 0;                   /* Hop-by-Hop in the wrong position. */
        wire[50] = wire[51] = 0;
        CHECK(send_packet(fd, learned_mac, wire, sizeof(wire)) == 0);
        CHECK(wait_packet(fd, 125) == 0);
}

#define REASS_ECHO_LEN  69

static void
send_fragment(int fd, const uint8_t *packet, uint32_t id, size_t off,
    size_t len, int more, int options)
{
        uint8_t wire[128] = { 0 };
        uint8_t body[80] = { 0 };
        size_t hlen = options ? 48 : 40;
        size_t end = hlen + 8 + len;

        memcpy(wire, packet, 40);
        wire[5] = end - 40;
        wire[6] = options ? 0 : 44;
        if (options) {
                wire[40] = 44;
                body[0] = packet[6];     /* Destination Options after Fragment. */
        }
        wire[hlen] = options ? 60 : packet[6];
        wire[hlen + 2] = off >> 8;
        wire[hlen + 3] = (off & 0xff) | more;
        put32(wire + hlen + 4, id);
        memcpy(body + (options ? 8 : 0), packet + 40, packet[5]);
        memcpy(wire + hlen + 8, body + off, len);
        CHECK(send_packet(fd, learned_mac, wire, end) == 0);
}

static int
open_ip6_transport(const char *device)
{
        int ctl = open(device, O_RDWR);
        int ip = open("/dev/ip6", O_RDWR);

        if (ctl < 0 || ip < 0 || ioctl(ctl, I_LINK, ip) < 0) {
                if (ctl >= 0)
                        close(ctl);
                ctl = -1;
        }
        if (ip >= 0)
                close(ip);
        return ctl;
}

static int
socket_error(int fd)
{
        int error;
        socklen_t len = sizeof(error);

        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) != 0)
                return -1;
        return error;
}

static void
check_udp_loopback(void)
{
        struct sockaddr_in6 to = socket_address6(loopaddr, 0, 0), from, bound;
        struct sockaddr_in v4 = { .sin_family = AF_INET };
        struct sockaddr un = { .sa_family = AF_UNSPEC };
        socklen_t len;
        int a = socket(AF_INET6, SOCK_DGRAM, 0);
        int b = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        int v = socket(AF_INET, SOCK_DGRAM, 0);
        int opt;
        char msg[] = "loopback UDPv6", buf[sizeof(msg)];

        CHECK(a >= 0 && b >= 0 && v >= 0);
        if (a < 0 || b < 0 || v < 0)
                goto out;
        len = sizeof(opt);
        CHECK(getsockopt(a, IPPROTO_IPV6, IPV6_V6ONLY, &opt, &len) == 0 &&
            opt == 1);
        opt = 0;
        CHECK(setsockopt(a, IPPROTO_IPV6, IPV6_V6ONLY, &opt, sizeof(opt)) == -1 &&
            errno == EINVAL);
        CHECK(bind(a, (struct sockaddr *)&to, sizeof(to)) == 0);
        len = sizeof(to);
        CHECK(getsockname(a, (struct sockaddr *)&to, &len) == 0 &&
            len == sizeof(to) && to.sin6_family == AF_INET6 && to.sin6_port != 0);
        v4.sin_port = to.sin6_port;
        CHECK(bind(v, (struct sockaddr *)&v4, sizeof(v4)) == 0);
        CHECK(bind(b, (struct sockaddr *)&to, sizeof(to)) == -1 &&
            errno == EADDRINUSE);

        CHECK(connect(b, (struct sockaddr *)&to, sizeof(to)) == 0);
        len = sizeof(bound);
        CHECK(getpeername(b, (struct sockaddr *)&bound, &len) == 0 &&
            len == sizeof(bound) && bound.sin6_port == to.sin6_port &&
            memcmp(&bound.sin6_addr, loopaddr, 16) == 0);
        CHECK(send(b, msg, sizeof(msg), 0) == sizeof(msg));
        if (wait_packet(a, 2000) != 1) {
                CHECK(0 && "expected UDPv6 on loopback");
                goto out;
        }
        len = sizeof(from);
        CHECK(recvfrom(a, buf, 1, MSG_PEEK | MSG_TRUNC,
            (struct sockaddr *)&from, &len) == sizeof(msg));
        CHECK(len == sizeof(from) && from.sin6_family == AF_INET6 &&
            from.sin6_scope_id == 0 && from.sin6_port != 0 &&
            memcmp(&from.sin6_addr, loopaddr, 16) == 0);
        CHECK(recv(a, buf, sizeof(buf), MSG_DONTWAIT) == sizeof(buf) &&
            memcmp(msg, buf, sizeof(msg)) == 0);
        CHECK(sendto(a, msg, sizeof(msg), 0, (struct sockaddr *)&from,
            sizeof(from)) == sizeof(msg));
        CHECK(wait_packet(b, 2000) == 1);
        CHECK(recv(b, buf, sizeof(buf), MSG_DONTWAIT) == sizeof(buf));
        CHECK(send(b, "", 0, 0) == 0);
        CHECK(wait_packet(a, 2000) == 1);
        CHECK(recv(a, buf, sizeof(buf), MSG_DONTWAIT) == 0);
        CHECK(connect(b, &un, sizeof(un)) == 0);
        CHECK(send(b, msg, sizeof(msg), 0) == -1 && errno == EDESTADDRREQ);
        close(a);
        a = -1;
        CHECK(connect(b, (struct sockaddr *)&to, sizeof(to)) == 0);
        CHECK(send(b, msg, sizeof(msg), 0) == sizeof(msg));
        CHECK(wait_packet(b, 2000) == 1);
        CHECK(socket_error(b) == ECONNREFUSED);
        CHECK(socket_error(b) == 0);

        to.sin6_addr.s6_addr[10] = to.sin6_addr.s6_addr[11] = 0xff;
        CHECK(sendto(b, msg, sizeof(msg), 0, (struct sockaddr *)&to,
            sizeof(to)) == -1 && errno == EAFNOSUPPORT);
out:
        if (v >= 0)
                close(v);
        if (b >= 0)
                close(b);
        if (a >= 0)
                close(a);
}

static void
check_udp_link(int fd, uint32_t scope)
{
        static const char text[] = "fragmented UDPv6 data";
        uint8_t pkt[48 + sizeof(text)] = { 0x60, [5] = 8 + sizeof(text),
            [6] = 17, [7] = 64, [40] = 0x51, [41] = 0x22,
            [45] = 8 + sizeof(text) };
        struct sockaddr_in6 to = socket_address6(unspecified, 0, 0), from;
        int sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        socklen_t len;
        uint16_t sum;
        char data[sizeof(text)] = { 0 };

        CHECK(sock >= 0);
        if (sock < 0)
                return;
        CHECK(bind(sock, (struct sockaddr *)&to, sizeof(to)) == 0);
        len = sizeof(to);
        CHECK(getsockname(sock, (struct sockaddr *)&to, &len) == 0);
        memcpy(pkt + 8, peer, 16);
        memcpy(pkt + 24, local, 16);
        memcpy(pkt + 42, &to.sin6_port, 2);
        memcpy(pkt + 48, text, sizeof(text));

        CHECK(send_packet(fd, learned_mac, pkt, sizeof(pkt)) == 0);
        CHECK(wait_packet(sock, 125) == 0);     /* Zero checksum. */
        sum = checksum_proto(pkt, sizeof(pkt), 17);
        if (sum == 0)
                sum = 0xffff;
        pkt[46] = sum >> 8;
        pkt[47] = (uint8_t)sum ^ 1;
        CHECK(send_packet(fd, learned_mac, pkt, sizeof(pkt)) == 0);
        CHECK(wait_packet(sock, 125) == 0);
        pkt[47] ^= 1;

        /* The offset includes the Destination Options header. */
        send_fragment(fd, pkt, 201, 16, pkt[5] + 8 - 16, 0, 1);
        send_fragment(fd, pkt, 201, 0, 16, 1, 1);
        len = sizeof(from);
        if (wait_packet(sock, 2000) == 1) {
                CHECK(recvfrom(sock, data, sizeof(data), MSG_DONTWAIT,
                    (struct sockaddr *)&from, &len) == sizeof(data));
                CHECK(memcmp(data, text, sizeof(data)) == 0);
                CHECK(len == sizeof(from) && from.sin6_family == AF_INET6 &&
                    from.sin6_scope_id == scope &&
                    memcmp(&from.sin6_addr, peer, 16) == 0);
        } else {
                CHECK(0 && "expected reassembled UDPv6 on the scoped link");
        }
        to = socket_address6(peer, 37851, 0);
        CHECK(sendto(sock, text, sizeof(text), 0, (struct sockaddr *)&to,
            sizeof(to)) == -1 && errno == EINVAL);
        close(sock);
        check_udp_wire(fd, peer, scope, peer_mac);
}

static int
tcp_established(int fd)
{
        struct pollfd p = { fd, POLLOUT, 0 };
        int error;
        socklen_t len = sizeof(error);

        return poll(&p, 1, 2000) == 1 &&
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) == 0 &&
            error == 0 && (p.revents & POLLOUT) != 0;
}

static void
check_tcp_loopback(int control, const struct strioctl *reload)
{
        struct sockaddr_in6 to = socket_address6(loopaddr, 0, 0), from, own;
        struct sockaddr_in v4 = { .sin_family = AF_INET };
        int listener = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, 0);
        int client = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, IPPROTO_TCP);
        int other = socket(AF_INET, SOCK_STREAM, 0), server = -1;
        char msg[3000], buf[sizeof(msg)];
        socklen_t len;
        int opt, result;

        CHECK(listener >= 0 && client >= 0 && other >= 0);
        if (listener < 0 || client < 0 || other < 0)
                goto out;
        len = sizeof(opt);
        CHECK(getsockopt(client, IPPROTO_IPV6, IPV6_V6ONLY, &opt, &len) == 0 &&
            opt == 1);
        opt = 0;
        CHECK(setsockopt(client, IPPROTO_IPV6, IPV6_V6ONLY, &opt,
            sizeof(opt)) == -1 && errno == EINVAL);
        CHECK(bind(listener, (struct sockaddr *)&to, sizeof(to)) == 0);
        CHECK(listen(listener, 2) == 0);
        len = sizeof(to);
        CHECK(getsockname(listener, (struct sockaddr *)&to, &len) == 0 &&
            len == sizeof(to) && to.sin6_family == AF_INET6 && to.sin6_port != 0);
        v4.sin_port = to.sin6_port;
        CHECK(bind(other, (struct sockaddr *)&v4, sizeof(v4)) == 0);

        result = connect(client, (struct sockaddr *)&to, sizeof(to));
        CHECK(result == 0 || (result == -1 && errno == EINPROGRESS));
        CHECK(tcp_established(client));
        CHECK(wait_packet(listener, 2000) == 1);
        len = sizeof(from);
        server = accept(listener, (struct sockaddr *)&from, &len);
        CHECK(server >= 0);
        if (server < 0)
                goto out;
        CHECK(len == sizeof(from) && from.sin6_family == AF_INET6 &&
            from.sin6_port != 0 && from.sin6_scope_id == 0 &&
            memcmp(&from.sin6_addr, loopaddr, 16) == 0);
        len = sizeof(own);
        CHECK(getsockname(client, (struct sockaddr *)&own, &len) == 0 &&
            len == sizeof(own) && own.sin6_family == AF_INET6 &&
            own.sin6_port == from.sin6_port &&
            memcmp(&own.sin6_addr, loopaddr, 16) == 0);
        len = sizeof(own);
        CHECK(getsockname(server, (struct sockaddr *)&own, &len) == 0 &&
            len == sizeof(own) && own.sin6_family == AF_INET6 &&
            own.sin6_port == to.sin6_port &&
            memcmp(&own.sin6_addr, loopaddr, 16) == 0);

        /*
         * The same policy again, with the connection open: under its
         * default block, the data below passes only if the state was
         * carried into the new policy (at the next IPv6 packet).
         */
        {
                struct strioctl again = *reload;

                /* The last load's reply left its length at 0. */
                again.ic_len = sizeof(struct spf_config);
                CHECK(ioctl(control, I_STR, &again) == 0);
        }
        for (size_t i = 0; i < sizeof(msg); i++)
                msg[i] = i % 251;
        CHECK(send(client, msg, sizeof(msg), 0) == sizeof(msg));
        CHECK(shutdown(client, SHUT_WR) == 0);
        for (size_t have = 0; have < sizeof(buf);) {
                ssize_t n = -1;

                if (wait_packet(server, 2000) == 1)
                        n = recv(server, buf + have, sizeof(buf) - have,
                            MSG_DONTWAIT);
                CHECK(n > 0);
                if (n <= 0)
                        goto out;
                have += (size_t)n;
        }
        CHECK(memcmp(buf, msg, sizeof(msg)) == 0);
        CHECK(wait_packet(server, 2000) == 1 &&
            recv(server, buf, sizeof(buf), MSG_DONTWAIT) == 0);
        CHECK(send(server, "ok", 2, MSG_NOSIGNAL) == 2);
        CHECK(wait_packet(client, 2000) == 1 &&
            recv(client, buf, sizeof(buf), MSG_DONTWAIT) == 2 &&
            memcmp(buf, "ok", 2) == 0);
out:
        if (server >= 0)
                close(server);
        if (other >= 0)
                close(other);
        if (client >= 0)
                close(client);
        if (listener >= 0)
                close(listener);
}

static void
tcp_checksum(uint8_t *pkt, size_t len)
{
        uint16_t sum;

        pkt[56] = pkt[57] = 0;
        sum = checksum_proto(pkt, len, IPPROTO_TCP);
        pkt[56] = sum >> 8;
        pkt[57] = sum & 0xff;
}

static int
read_tcp(int fd, uint8_t *frame, int capacity, const uint8_t *mac)
{
        /* Neighbor reachability probes can use the same Ethernet destination. */
        for (int i = 0; i < 4; i++) {
                int size = read_packet(fd, frame, capacity, mac);

                if (size < 40)
                        return -1;
                if (frame[6] == IPPROTO_TCP)
                        return size >= 60 ? size : -1;
        }
        return -1;
}

static int
receive_tcp(int fd, uint8_t *pkt, int len, const uint8_t *mac)
{
        uint8_t frame[1500];

        if (read_tcp(fd, frame, sizeof(frame), mac) != len)
                return -1;
        memcpy(pkt, frame, len);
        return 0;
}

static int
receive_tcp_ack(int fd, uint32_t expected, const uint8_t *mac)
{
        uint8_t frame[1500];

        /* An ACK can ride on a retransmission if the peer's ACK was late. */
        for (int i = 0; i < 4; i++) {
                int size = read_tcp(fd, frame, sizeof(frame), mac);
                uint32_t ack;

                if (size < 0)
                        return -1;
                memcpy(&ack, frame + 48, sizeof(ack));
                if ((frame[53] & 0x10) != 0 && ntohl(ack) == expected)
                        return checksum_proto(frame, size, IPPROTO_TCP) == 0 ?
                            0 : -1;
        }
        return -1;
}

static void
check_tcp_wire(int fd, const uint8_t *addr, uint32_t scope,
    const uint8_t *mac, int stateful)
{
        enum { TCP_BASE = 60, TCP_SYN = 68 };
        const char request[] = "TCPv6", response[] = "reply";
        uint8_t syn[TCP_SYN], ack[TCP_BASE] = { 0 };
        uint8_t sent[TCP_BASE + sizeof(request)];
        uint8_t reply[TCP_BASE + sizeof(response)] = { 0x60, [5] = 20,
            [6] = IPPROTO_TCP, [7] = 64, [52] = 0x50, [53] = 0x12,
            [54] = 0x40 };
        struct sockaddr_in6 to = socket_address6(addr, 37251, scope), name;
        struct linger reset = { 1, 0 };
        socklen_t len = sizeof(name);
        int sock = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, IPPROTO_TCP);
        uint32_t seq, peer_isn = stateful ? UINT32_MAX - 3 : 4000;
        size_t synack = stateful ? TCP_BASE + 4 : TCP_BASE;
        int result;
        char data[sizeof(response)];

        CHECK(sock >= 0);
        if (sock < 0)
                return;
        result = connect(sock, (struct sockaddr *)&to, sizeof(to));
        CHECK(result == -1 && errno == EINPROGRESS);
        if (receive_tcp(fd, syn, sizeof(syn), mac) != 0) {
                CHECK(0 && "expected TCPv6 SYN on Ethernet");
                goto out;
        }
        advertise(fd, scope != 0 ? addr : gateway, mac, scope == 0);
        CHECK(syn[6] == IPPROTO_TCP && syn[53] == 2 &&
            memcmp(syn + 8, local, 16) == 0 && memcmp(syn + 24, addr, 16) == 0 &&
            checksum_proto(syn, sizeof(syn), IPPROTO_TCP) == 0);
        CHECK(syn[60] == 2 && syn[61] == 4 && syn[62] == 4 && syn[63] == 0xc4);
        memcpy(&seq, syn + 44, sizeof(seq));
        seq = ntohl(seq) + 1;
        memcpy(reply + 8, addr, 16);
        memcpy(reply + 24, local, 16);
        memcpy(reply + 40, syn + 42, 2);
        memcpy(reply + 42, syn + 40, 2);
        if (stateful) {
                /* Bad checksum, then bad ACK, each with a different ISN. */
                reply[5] = synack - 40;
                reply[52] = 0x60;
                reply[60] = 1;
                reply[61] = 3;
                reply[62] = 3;
                reply[63] = 4;
                put32(reply + 44, 2000);
                put32(reply + 48, seq);
                tcp_checksum(reply, synack);
                reply[56] ^= 1;
                CHECK(send_packet(fd, learned_mac, reply, synack) == 0);
                put32(reply + 44, 3000);
                put32(reply + 48, seq + 10);
                tcp_checksum(reply, synack);
                CHECK(send_packet(fd, learned_mac, reply, synack) == 0);
        }
        put32(reply + 44, peer_isn);
        put32(reply + 48, seq);
        tcp_checksum(reply, synack);
        CHECK(send_packet(fd, learned_mac, reply, synack) == 0);
        if (receive_tcp(fd, ack, sizeof(ack), mac) != 0) {
                CHECK(0 && "expected TCPv6 handshake ACK");
                goto out;
        }
        CHECK(ack[53] == 0x10 && checksum_proto(ack, sizeof(ack), IPPROTO_TCP) == 0);
        CHECK(tcp_established(sock));
        CHECK(getpeername(sock, (struct sockaddr *)&name, &len) == 0 &&
            len == sizeof(name) && name.sin6_family == AF_INET6 &&
            name.sin6_scope_id == scope && memcmp(&name.sin6_addr, addr, 16) == 0);

        CHECK(send(sock, request, sizeof(request), MSG_NOSIGNAL) == sizeof(request));
        if (receive_tcp(fd, sent, sizeof(sent), mac) != 0) {
                CHECK(0 && "expected TCPv6 data on Ethernet");
                goto out;
        }
        CHECK(checksum_proto(sent, sizeof(sent), IPPROTO_TCP) == 0 &&
            memcmp(sent + TCP_BASE, request, sizeof(request)) == 0);
        reply[5] = sizeof(reply) - 40;
        reply[52] = 0x50;
        reply[53] = 0x18;
        put32(reply + 44, peer_isn + 1);
        put32(reply + 48, seq + sizeof(request));
        memcpy(reply + TCP_BASE, response, sizeof(response));
        tcp_checksum(reply, sizeof(reply));

        reply[57] ^= 1;
        CHECK(send_packet(fd, learned_mac, reply, sizeof(reply)) == 0);
        CHECK(wait_packet(sock, 125) == 0);
        reply[57] ^= 1;
        /* Offset zero contains the complete TCP header and four data bytes. */
        send_fragment(fd, reply, 202, 24, reply[5] - 24, 0, 0);
        send_fragment(fd, reply, 202, 0, 24, 1, 0);
        CHECK(wait_packet(sock, 2000) == 1 &&
            recv(sock, data, sizeof(data), MSG_DONTWAIT) == sizeof(data) &&
            memcmp(data, response, sizeof(data)) == 0);
        CHECK(receive_tcp_ack(fd, peer_isn + 1 + (uint32_t)sizeof(response), mac) == 0);
        CHECK(setsockopt(sock, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0);
        close(sock);
        CHECK(receive_tcp(fd, ack, sizeof(ack), mac) == 0);
        CHECK((ack[53] & 4) != 0 &&
            checksum_proto(ack, sizeof(ack), IPPROTO_TCP) == 0);
        return;
out:
        CHECK(setsockopt(sock, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0);
        close(sock);
}

/* The peer returns a short quote starting at the original IPv6 header. */
static void
send_transport_error(int fd, const uint8_t *quote, uint8_t code, int badsum)
{
        enum { QUOTE_LEN = 48 };
        uint8_t pkt[48 + QUOTE_LEN] = { 0x60, [5] = 8 + QUOTE_LEN,
            [6] = 58, [7] = 64, [40] = 1, [41] = code };

        memcpy(pkt + 8, peer, 16);
        memcpy(pkt + 24, local, 16);
        memcpy(pkt + 48, quote, QUOTE_LEN);
        set_checksum(pkt, sizeof(pkt));
        if (badsum)
                pkt[43] ^= 1;
        CHECK(send_packet(fd, learned_mac, pkt, sizeof(pkt)) == 0);
}

static void
check_udp_errors(int fd, uint32_t scope)
{
        static const char text[] = "UDPv6 error quote";
        struct sockaddr_in6 to = socket_address6(peer, 37851, scope);
        struct sockaddr_in6 closed = socket_address6(local, 0, 0);
        socklen_t len = sizeof(closed);
        uint8_t sent[48 + sizeof(text)], reply[48 + sizeof(sent)];
        int sock = socket(AF_INET6, SOCK_DGRAM, 0);
        int reserve = socket(AF_INET6, SOCK_DGRAM, 0);
        uint16_t sum;

        CHECK(sock >= 0 && reserve >= 0);
        if (sock < 0 || reserve < 0)
                goto out;
        CHECK(bind(reserve, (struct sockaddr *)&closed, sizeof(closed)) == 0);
        CHECK(getsockname(reserve, (struct sockaddr *)&closed, &len) == 0 &&
            closed.sin6_port != 0);
        close(reserve);
        reserve = -1;
        advertise(fd, peer, peer_mac, 0);
        CHECK(connect(sock, (struct sockaddr *)&to, sizeof(to)) == 0);
        CHECK(send(sock, text, sizeof(text), 0) == sizeof(text));
        if (receive_packet(fd, sent, sizeof(sent), peer_mac) != 0) {
                CHECK(0 && "expected connected UDPv6 datagram");
                goto out;
        }
        send_transport_error(fd, sent, 4, 1);
        CHECK(wait_packet(sock, 125) == 0);
        sent[23] ^= 1;                  /* Quote claims a different source. */
        send_transport_error(fd, sent, 4, 0);
        CHECK(wait_packet(sock, 125) == 0);
        sent[23] ^= 1;
        send_transport_error(fd, sent, 4, 0);
        CHECK(wait_packet(sock, 2000) == 1);
        CHECK(socket_error(sock) == ECONNREFUSED);
        CHECK(socket_error(sock) == 0);
        send_transport_error(fd, sent, 0, 0);
        CHECK(wait_packet(sock, 2000) == 1);
        CHECK(socket_error(sock) == ENETUNREACH);

        /* Reverse the datagram and send it to a closed local UDP port. */
        memcpy(sent + 8, peer, 16);
        memcpy(sent + 24, local, 16);
        memcpy(sent + 42, &closed.sin6_port, 2);
        sent[46] = sent[47] = 0;
        sum = checksum_proto(sent, sizeof(sent), IPPROTO_UDP);
        if (sum == 0)
                sum = 0xffff;
        sent[46] = sum >> 8;
        sent[47] = sum & 0xff;
        CHECK(send_packet(fd, learned_mac, sent, sizeof(sent)) == 0);
        if (receive_packet(fd, reply, sizeof(reply), peer_mac) != 0) {
                CHECK(0 && "expected ICMPv6 Port Unreachable");
                goto out;
        }
        CHECK(reply[6] == 58 && reply[40] == 1 && reply[41] == 4 &&
            checksum(reply, sizeof(reply)) == 0 &&
            memcmp(reply + 8, local, 16) == 0 &&
            memcmp(reply + 24, peer, 16) == 0 &&
            memcmp(reply + 48, sent, sizeof(sent)) == 0);
out:
        if (reserve >= 0)
                close(reserve);
        if (sock >= 0)
                close(sock);
}

static void
check_tcp_errors(int fd, uint32_t scope)
{
        struct sockaddr_in6 to = socket_address6(peer, 37252, scope);
        int sock = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, 0);
        struct pollfd p = { sock, POLLOUT, 0 };
        uint8_t syn[68];

        CHECK(sock >= 0);
        if (sock < 0)
                return;
        CHECK(connect(sock, (struct sockaddr *)&to, sizeof(to)) == -1 &&
            errno == EINPROGRESS);
        if (receive_tcp(fd, syn, sizeof(syn), peer_mac) != 0) {
                CHECK(0 && "expected TCPv6 SYN for the ICMPv6 quote");
                goto out;
        }
        syn[47] ^= 1;                   /* Sequence outside the send window. */
        send_transport_error(fd, syn, 4, 0);
        CHECK(poll(&p, 1, 125) == 0 && socket_error(sock) == 0);
        syn[47] ^= 1;
        send_transport_error(fd, syn, 0, 0);
        CHECK(poll(&p, 1, 125) == 0 && socket_error(sock) == 0);
        send_transport_error(fd, syn, 4, 0);
        CHECK(poll(&p, 1, 2000) == 1);
        CHECK(socket_error(sock) == ECONNREFUSED);
out:
        close(sock);
}

static void
check_reassembled_echo(int fd, const uint8_t *echo)
{
        uint8_t wire[REASS_ECHO_LEN];

        if (receive_packet(fd, wire, sizeof(wire), peer_mac) != 0) {
                CHECK(0 && "expected a reply to the reassembled echo");
                return;
        }
        CHECK(wire[0] >> 4 == 6 && wire[6] == 58 && wire[7] > 0);
        CHECK(wire[4] == 0 && wire[5] == REASS_ECHO_LEN - 40);
        CHECK(memcmp(wire + 8, echo + 24, 16) == 0);
        CHECK(memcmp(wire + 24, echo + 8, 16) == 0);
        CHECK(wire[40] == 129 && checksum(wire, sizeof(wire)) == 0);
        CHECK(memcmp(wire + 44, echo + 44, sizeof(wire) - 44) == 0);
}

static void
check_reassembly(int fd)
{
        size_t body = REASS_ECHO_LEN - 40;
        uint8_t echo[REASS_ECHO_LEN] = { 0x60, [5] = REASS_ECHO_LEN - 40,
            [6] = 58, [7] = 64, [40] = 128, [44] = 0x2c, [47] = 1 };

        memcpy(echo + 8, peer, 16);
        memcpy(echo + 24, local, 16);
        for (size_t i = 48; i < sizeof(echo); i++)
                echo[i] = i;
        set_checksum(echo, sizeof(echo));

        /* Last fragment arrives first. Options straddle the Fragment header. */
        send_fragment(fd, echo, 101, 16, body + 8 - 16, 0, 1);
        CHECK(wait_packet(fd, 125) == 0);
        send_fragment(fd, echo, 101, 0, 16, 1, 1);
        check_reassembled_echo(fd, echo);

        /* Atomic fragments are independent of real fragments with that ID. */
        send_fragment(fd, echo, 102, 16, body - 16, 0, 0);
        send_fragment(fd, echo, 102, 0, body, 0, 0);
        check_reassembled_echo(fd, echo);
        send_fragment(fd, echo, 102, 0, 16, 1, 0);
        check_reassembled_echo(fd, echo);

        send_fragment(fd, echo, 103, 0, 16, 1, 0);
        send_fragment(fd, echo, 103, 8, body - 8, 0, 0);
        send_fragment(fd, echo, 103, 0, 16, 1, 0);
        send_fragment(fd, echo, 103, 16, body - 16, 0, 0);
        CHECK(wait_packet(fd, 125) == 0);

        /* The first fragment needs the complete upper-layer header. */
        send_fragment(fd, echo, 104, 0, 8, 1, 1);
        send_fragment(fd, echo, 104, 8, body, 0, 1);
        CHECK(wait_packet(fd, 125) == 0);
        send_fragment(fd, echo, 105, 0, 13, 1, 0);
        send_fragment(fd, echo, 105, 16, body - 16, 0, 0);
        CHECK(wait_packet(fd, 125) == 0);
}

static void
check_fragmented_nd(int fd)
{
        uint8_t ra[RALEN] = { 0x60, [5] = RALEN - 40, [6] = 58,
            [7] = 255, [40] = 134, [44] = 231 };
        uint8_t echo[PKTLEN] = { 0x60, [5] = PKTLEN - 40, [6] = 58,
            [7] = 64, [40] = 128, [44] = 0x4e, [47] = 1 };
        int hops;

        memcpy(echo + 8, peer, 16);
        memcpy(echo + 24, local, 16);
        set_checksum(echo, sizeof(echo));
        CHECK(send_packet(fd, learned_mac, echo, sizeof(echo)) == 0);
        hops = check_reply(fd, echo, peer_mac);

        memcpy(ra + 8, peer, 16);
        memcpy(ra + 24, local, 16);
        set_checksum(ra, sizeof(ra));
        send_fragment(fd, ra, 106, 0, 16, 0, 0);
        send_fragment(fd, ra, 107, 0, 8, 1, 0);
        send_fragment(fd, ra, 107, 8, 8, 0, 0);
        CHECK(send_packet(fd, learned_mac, echo, sizeof(echo)) == 0);
        CHECK(check_reply(fd, echo, peer_mac) == hops);
}

static int
listen_multicast(int fd)
{
        dl_promiscon_req_t req = { DL_PROMISCON_REQ, DL_PROMISC_MULTI };
        dl_ok_ack_t ack;
        struct strbuf ctl = { 0, sizeof(req), (char *)&req };
        int flags = 0;

        if (putmsg(fd, &ctl, NULL, 0) != 0 || wait_packet(fd, 2000) != 1)
                return -1;
        ctl = (struct strbuf){ sizeof(ack), 0, (char *)&ack };
        if (getmsg(fd, &ctl, NULL, &flags) != 0 || ctl.len != (int)sizeof(ack))
                return -1;
        return ack.dl_primitive == DL_OK_ACK &&
            ack.dl_correct_primitive == DL_PROMISCON_REQ ? 0 : -1;
}

static void
send_prefix_advertisement(int fd, const uint8_t *prefix, uint8_t flags,
    uint8_t valid, uint8_t preferred)
{
        uint8_t ra[RALEN + 32] = { 0x60, [5] = RALEN + 32 - 40, [6] = 58,
            [7] = 255, [40] = 134, [56] = 3, [57] = 4, [58] = 64 };

        memcpy(ra + 8, router, 16);
        memcpy(ra + 24, allnodes, 16);
        ra[59] = flags;
        ra[63] = valid;
        ra[67] = preferred;
        memcpy(ra + 72, prefix, 16);
        set_checksum(ra, sizeof(ra));
        CHECK(send_packet(fd, allnodes_mac, ra, sizeof(ra)) == 0);
}

/* The randomized identifier is obtained from the host's DAD solicitation. */
static int
get_auto_dad(int fd, const uint8_t *prefix, uint8_t *dad)
{
        if (receive_packet(fd, dad, NSLEN, NULL) != 0) {
                CHECK(0 && "expected a SLAAC DAD solicitation");
                return -1;
        }
        CHECK(dad[0] >> 4 == 6 && dad[5] == NSLEN - 40 && dad[6] == 58);
        CHECK(dad[7] == 255 && memcmp(dad + 8, unspecified, 16) == 0);
        CHECK(dad[40] == 135 && dad[41] == 0 && checksum(dad, NSLEN) == 0);
        CHECK(memcmp(dad + 48, prefix, 8) == 0);
        CHECK(memcmp(dad + 24, group, 13) == 0);
        CHECK(memcmp(dad + 37, dad + 61, 3) == 0);
        return 0;
}

static void
check_slaac(int fd)
{
        static const uint8_t subnet[16] = { 0xfd, 0x73 };
        static const uint8_t duplicate[16] = { 0xfd, 0x74 };
        uint8_t dad[NSLEN], addr[16], mac[6] = { 0x33, 0x33 };
        uint8_t echo[PKTLEN] = { 0x60, [5] = PKTLEN - 40, [6] = 58,
            [7] = 64, [40] = 128, [46] = 1, [48] = 'S' };
        uint8_t ns[NALEN] = { 0x60, [5] = NALEN - 40, [6] = 58,
            [7] = 255, [40] = 135, [64] = 1, [65] = 1 };
        uint8_t na[NALEN];

        CHECK(bind_peer(fd) == 0);
        CHECK(listen_multicast(fd) == 0);
        send_prefix_advertisement(fd, subnet, 0xc0, 5, 3);
        if (get_auto_dad(fd, subnet, dad) != 0)
                return;
        memcpy(addr, dad + 48, 16);
        memcpy(mac + 2, dad + 36, 4);
        memcpy(echo + 8, router, 16);
        memcpy(echo + 24, addr, 16);
        set_checksum(echo, sizeof(echo));

        CHECK(send_packet(fd, learned_mac, echo, sizeof(echo)) == 0);
        CHECK(wait_packet(fd, 100) == 0);
        CHECK(poll(NULL, 0, 1050) == 0);

        /* Resolve our on-link peer while it resolves the SLAAC address. */
        memcpy(ns + 8, subnet, 16);
        ns[23] = 2;
        memcpy(ns + 24, dad + 24, 16);
        memcpy(ns + 48, addr, 16);
        memcpy(ns + 66, gateway_mac, 6);
        set_checksum(ns, sizeof(ns));
        CHECK(send_packet(fd, mac, ns, sizeof(ns)) == 0);
        if (receive_packet(fd, na, sizeof(na), gateway_mac) != 0) {
                CHECK(0 && "expected a Neighbor Advertisement for SLAAC");
                return;
        }
        CHECK(na[40] == 136 && checksum(na, sizeof(na)) == 0);
        CHECK(memcmp(na + 8, addr, 16) == 0 && memcmp(na + 48, addr, 16) == 0);

        memcpy(echo + 8, ns + 8, 16);
        set_checksum(echo, sizeof(echo));
        CHECK(send_packet(fd, learned_mac, echo, sizeof(echo)) == 0);
        (void)check_reply(fd, echo, gateway_mac);
        advertise(fd, ns + 8, gateway_mac, 0);

        /* Withdraw L. A zero valid lifetime cannot shorten this address. */
        send_prefix_advertisement(fd, subnet, 0xc0, 0, 0);
        CHECK(send_packet(fd, learned_mac, echo, sizeof(echo)) == 0);
        CHECK(wait_packet(fd, 100) == 0);
        memcpy(echo + 8, router, 16);
        set_checksum(echo, sizeof(echo));
        CHECK(send_packet(fd, learned_mac, echo, sizeof(echo)) == 0);
        (void)check_reply(fd, echo, gateway_mac);

        /* A second prefix uses the same IID but runs its own DAD. */
        send_prefix_advertisement(fd, duplicate, 0x40, 30, 30);
        if (get_auto_dad(fd, duplicate, dad) != 0)
                return;
        CHECK(memcmp(dad + 56, addr + 8, 8) == 0);
        CHECK(send_packet(fd, mac, dad, NSLEN) == 0);
        CHECK(poll(NULL, 0, 1100) == 0);
        memcpy(echo + 24, dad + 48, 16);
        set_checksum(echo, sizeof(echo));
        CHECK(send_packet(fd, learned_mac, echo, sizeof(echo)) == 0);
        CHECK(wait_packet(fd, 100) == 0);

        CHECK(poll(NULL, 0, 4000) == 0);
        memcpy(echo + 24, addr, 16);
        set_checksum(echo, sizeof(echo));
        CHECK(send_packet(fd, learned_mac, echo, sizeof(echo)) == 0);
        CHECK(wait_packet(fd, 100) == 0);
}

static void
check_addressless_attach(int ipfd)
{
        static const uint8_t linklocal[16] = { 0xfe, 0x80 };
        static const uint8_t subnet[16] = { 0xfd, 0x75 };
        uint8_t dad[NSLEN], global_dad[NSLEN];
        int32_t muxid;
        struct strioctl sio = { IP6_IFAUTO, 4, sizeof(muxid), (char *)&muxid };
        int fd = open("/dev/e1000g0", O_RDWR);
        int lower = open("/dev/vionet1", O_RDWR);

        CHECK(fd >= 0 && lower >= 0);
        if (fd < 0 || lower < 0)
                goto out;
        CHECK(bind_peer(fd) == 0);
        CHECK(listen_multicast(fd) == 0);
        muxid = ioctl(ipfd, I_LINK, lower);
        CHECK(muxid > 0);
        if (muxid <= 0)
                goto out;
        close(lower);
        lower = -1;
        CHECK(ioctl(ipfd, I_STR, &sio) == 0);
        if (get_auto_dad(fd, linklocal, dad) == 0) {
                check_router_solicitation(fd, dad + 48);
                send_prefix_advertisement(fd, subnet, 0x40, 30, 30);
                if (get_auto_dad(fd, subnet, global_dad) == 0)
                        CHECK(memcmp(dad + 56, global_dad + 56, 8) == 0);
        }
        CHECK(ioctl(ipfd, I_UNLINK, muxid) == 0);
out:
        if (lower >= 0)
                close(lower);
        if (fd >= 0)
                close(fd);
}

static int
bind_loopback(int fd, int32_t proto)
{
        struct strioctl sio = { IP6_BINDPROTO, 2, sizeof(proto),
            (char *)&proto };

        return ioctl(fd, I_STR, &sio);
}

static int
read_local(int fd, uint8_t *pkt, size_t len)
{
        struct strbuf data = { len, 0, (char *)pkt };
        int flags = 0;

        return wait_packet(fd, 2000) == 1 &&
            getmsg(fd, NULL, &data, &flags) == 0 && data.len == (int)len;
}

static void
check_loopback(int control)
{
        enum { LOOPLEN = 2049 };
        uint8_t request[LOOPLEN] = { 0x60, [6] = 58, [7] = 1, [40] = 128,
            [44] = 0x15, [45] = 0x27, [47] = 1 };
        uint8_t reply[LOOPLEN], received[LOOPLEN];
        int sender = open("/dev/ip6", O_RDWR);
        int monitor = open("/dev/ip6", O_RDWR);

        CHECK(sender >= 0 && monitor >= 0);
        if (sender < 0 || monitor < 0)
                goto out;
        CHECK(bind_loopback(monitor, IPPROTO_RAW) == -1 &&
            errno == EPROTONOSUPPORT);
        CHECK(bind_loopback(monitor, 58) == 0);
        request[4] = (LOOPLEN - 40) >> 8;
        request[5] = (LOOPLEN - 40) & 0xff;
        memcpy(request + 8, loopaddr, 16);
        memcpy(request + 24, loopaddr, 16);
        for (size_t i = 48; i < sizeof(request); i++)
                request[i] = (uint8_t)i;
        set_checksum(request, sizeof(request));

        CHECK(write(sender, request, sizeof(request)) == sizeof(request));
        CHECK(wait_packet(monitor, 100) == 0);
        CHECK(bind_loopback(sender, 58) == 0);

        CHECK(write(sender, request, sizeof(request)) == sizeof(request));
        CHECK(read_local(sender, received, sizeof(received)) &&
            memcmp(request, received, sizeof(request)) == 0);
        CHECK(read_local(monitor, received, sizeof(received)) &&
            memcmp(request, received, sizeof(request)) == 0);
        if (!read_local(sender, reply, sizeof(reply))) {
                CHECK(0 && "expected a loopback echo reply");
                goto out;
        }
        CHECK(read_local(monitor, received, sizeof(received)) &&
            memcmp(reply, received, sizeof(reply)) == 0);
        CHECK(reply[0] >> 4 == 6 && reply[4] == request[4] &&
            reply[5] == request[5] && reply[6] == 58 && reply[7] > 0);
        CHECK(memcmp(reply + 8, loopaddr, 16) == 0);
        CHECK(memcmp(reply + 24, loopaddr, 16) == 0);
        CHECK(reply[40] == 129 && reply[41] == 0 &&
            checksum(reply, sizeof(reply)) == 0);
        CHECK(memcmp(reply + 44, request + 44, sizeof(reply) - 44) == 0);
        CHECK(wait_packet(control, 0) == 0);

        request[42] ^= 1;
        CHECK(write(sender, request, sizeof(request)) == sizeof(request));
        CHECK(wait_packet(monitor, 100) == 0);
        request[42] ^= 1;
        CHECK(write(sender, request, sizeof(request) - 1) ==
            sizeof(request) - 1);
        CHECK(wait_packet(monitor, 100) == 0);
        memcpy(request + 8, local, 16);
        set_checksum(request, sizeof(request));
        CHECK(write(sender, request, sizeof(request)) == sizeof(request));
        CHECK(wait_packet(monitor, 100) == 0);
out:
        if (monitor >= 0)
                close(monitor);
        if (sender >= 0)
                close(sender);
}

static void
check_spf(int fd, const uint8_t *pkt, int control, struct spf_config *cfg)
{
        struct strioctl load = { SPF_REPLACE, 0, sizeof(*cfg), (char *)cfg };
        struct spf_status st = { 0 };
        struct strioctl status = { SPF_STATUS, 0, sizeof(st), (char *)&st };
        struct spf_rule echo = { .sr_family = 6, .sr_proto = IPPROTO_ICMPV6,
            .sr_link = SPF_EXTERNAL, .sr_action = SPF_PASS,
            .sr_flags = SPF_ICMP_TYPE };

        /* The active default-deny policy only admits IPv6 control traffic. */
        CHECK(send_packet(fd, learned_mac, pkt, PKTLEN) == 0);
        CHECK(wait_packet(fd, 150) == 0);

        echo.sr_direction = SPF_IN;
        echo.sr_icmp_type = 128;
        cfg->sc_rules[cfg->sc_count++] = echo;
        CHECK(ioctl(control, I_STR, &load) == 0);
        CHECK(send_packet(fd, learned_mac, pkt, PKTLEN) == 0);
        CHECK(wait_packet(fd, 150) == 0);
        CHECK(ioctl(control, I_STR, &status) == 0 && st.ss_fallback >= 1 &&
            st.ss_matches[cfg->sc_count - 1] == 1);

        echo.sr_direction = SPF_OUT;
        echo.sr_icmp_type = 129;
        cfg->sc_rules[cfg->sc_count++] = echo;

        /*
         * Use named ingress and egress on the final echo. A later block
         * on the peer's interface must not override the ingress pass.
         */
        static struct spf_config2 named = { .sc_version = SPF_VERSION2,
            .sc_states = SPF2_STATE_DEFAULT, .sc_syn_evict = 1 };
        static struct spf_status2 counts;
        unsigned int ingress = cfg->sc_count - 2, egress = cfg->sc_count - 1;
        unsigned int wrong = cfg->sc_count;

        named.sc_default = cfg->sc_default;
        named.sc_count = wrong + 1;
        for (unsigned int i = 0; i < cfg->sc_count; i++)
                named.sc_rules[i].sr_base = cfg->sc_rules[i];
        for (unsigned int i = ingress; i <= egress; i++) {
                named.sc_rules[i].sr_base.sr_link = 0;
                strcpy(named.sc_rules[i].sr_ifname, "vionet1");
        }
        named.sc_rules[wrong] = named.sc_rules[ingress];
        named.sc_rules[wrong].sr_base.sr_action = SPF_BLOCK;
        strcpy(named.sc_rules[wrong].sr_ifname, "vionet2");
        load = (struct strioctl){ SPF_REPLACE2, 0, sizeof(named), (char *)&named };
        CHECK(ioctl(control, I_STR, &load) == 0);
        CHECK(send_packet(fd, learned_mac, pkt, PKTLEN) == 0);
        CHECK(check_reply(fd, pkt, peer_mac) > 0);

        status = (struct strioctl){ SPF_STATUS2, 0, sizeof(counts), (char *)&counts };
        CHECK(ioctl(control, I_STR, &status) == 0);
        CHECK(counts.ss_matches[ingress] == 1 && counts.ss_matches[egress] == 1 &&
            counts.ss_matches[wrong] == 0);
        load = (struct strioctl){ SPF_REPLACE, 0, sizeof(*cfg), (char *)cfg };
        CHECK(ioctl(control, I_STR, &load) == 0);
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
        struct spf_config policy = { .sc_version = SPF_VERSION,
            .sc_default = SPF_BLOCK, .sc_count = 1,
            .sc_rules = { { .sr_family = 6, .sr_proto = IPPROTO_ICMPV6,
                .sr_direction = SPF_IN, .sr_action = SPF_PASS,
                .sr_flags = SPF_ICMP_TYPE, .sr_icmp_type = 2 } } };
        struct strioctl load = { SPF_REPLACE, 0, sizeof(policy),
            (char *)&policy };
        int control = open("/dev/ip", O_RDWR);
        int ipfd = open("/dev/ip6", O_RDWR);
        int lower = open("/dev/vionet1", O_RDWR);
        int fd = open("/dev/vionet2", O_RDWR);
        int rsfd = open("/dev/e1000g1", O_RDWR);
        int udpctl = open_ip6_transport("/dev/udp6");
        int tcpctl = open_ip6_transport("/dev/tcp6");

        CHECK(control >= 0 && ipfd >= 0 && lower >= 0 && fd >= 0 &&
            rsfd >= 0 &&
            udpctl >= 0 && tcpctl >= 0);
        if (failures != 0)
                return 1;
        check_loopback(ipfd);
        check_udp_loopback();
        policy.sc_rules[policy.sc_count++] = (struct spf_rule){
            .sr_family = 6, .sr_proto = IPPROTO_TCP, .sr_action = SPF_PASS,
            .sr_link = SPF_LOOPBACK, .sr_flags = SPF_KEEP_STATE };
        CHECK(ioctl(control, I_STR, &load) == 0);
        check_tcp_loopback(control, &load);
        policy.sc_count--;
        load.ic_len = sizeof(policy);
        /* Preserve the ICMPv6 messages needed during interface bring-up. */
        for (unsigned int type = 133; type <= 136; type++) {
                struct spf_rule r = { .sr_family = 6, .sr_proto = IPPROTO_ICMPV6,
                    .sr_action = SPF_PASS, .sr_flags = SPF_ICMP_TYPE,
                    .sr_icmp_type = type };

                policy.sc_rules[policy.sc_count++] = r;
        }
        /* The route checks below also exercise TCP and UDP over the link. */
        policy.sc_rules[policy.sc_count++] = (struct spf_rule){
            .sr_family = 6, .sr_proto = IPPROTO_TCP, .sr_action = SPF_PASS };
        policy.sc_rules[policy.sc_count++] = (struct spf_rule){
            .sr_family = 6, .sr_proto = IPPROTO_UDP, .sr_action = SPF_PASS };
        CHECK(ioctl(control, I_STR, &load) == 0);
        CHECK(bind_peer(fd) == 0);
        CHECK(join_multicast(fd, group_mac) == 0);
        CHECK(bind_peer(rsfd) == 0);
        CHECK(join_multicast(rsfd, allrouters_mac) == 0);
        ia.ia_muxid = ioctl(ipfd, I_LINK, lower);
        CHECK(ia.ia_muxid > 0);
        struct ip6_ifname name = { .in_muxid = ia.ia_muxid, .in_name = "vionet1" };
        struct strioctl naming = { IP6_IFNAME, 0, sizeof(name), (char *)&name };

        CHECK(ioctl(ipfd, I_STR, &naming) == 0);
        close(lower);
        CHECK(ioctl(ipfd, I_STR, &sio) == -1 && errno == EINVAL);
        memcpy(ia.ia_addr, local, sizeof(local));
        CHECK(ioctl(ipfd, I_STR, &sio) == 0);
        sio.ic_len = sizeof(ia);
        CHECK(ioctl(ipfd, I_STR, &sio) == -1 && errno == EBUSY);
        if (failures != 0)
                return 1;

        check_dad_probe(fd);
        check_router_solicitation(rsfd, local);
        resolve_neighbor(fd);
        check_duplicate(ipfd);
        if (failures != 0)
                return 1;

        memcpy(pkt + 8, peer, sizeof(peer));
        memcpy(pkt + 24, local, sizeof(local));
        set_checksum(pkt, PKTLEN);
        check_spf(fd, pkt, control, &policy);

        check_router(fd, pkt);
        memcpy(pkt + 8, peer, 16);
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

        /* Neither end of an Ethernet datagram may be the loopback address. */
        memcpy(pkt + 8, loopaddr, 16);
        set_checksum(pkt, PKTLEN);
        CHECK(send_packet(fd, learned_mac, pkt, PKTLEN) == 0);
        CHECK(wait_packet(fd, 100) == 0);
        memcpy(pkt + 8, peer, 16);
        memcpy(pkt + 24, loopaddr, 16);
        set_checksum(pkt, PKTLEN);
        CHECK(send_packet(fd, learned_mac, pkt, PKTLEN) == 0);
        CHECK(wait_packet(fd, 100) == 0);
        memcpy(pkt + 24, local, 16);

        check_cold_neighbor(fd, pkt);
        check_route(ipfd, ia.ia_muxid, fd, pkt);
        check_mtu(fd);
        policy.sc_count = 0;
        policy.sc_default = SPF_DISABLED;
        load.ic_len = sizeof(policy);
        CHECK(ioctl(control, I_STR, &load) == 0);
        check_extension_headers(fd);
        check_reassembly(fd);
        check_fragmented_nd(fd);
        check_udp_link(fd, ia.ia_muxid);
        CHECK(wait_packet(rsfd, 0) == 0);
        close(rsfd);
        int slaacfd = open("/dev/e1000g0", O_RDWR);
        CHECK(slaacfd >= 0);
        if (slaacfd >= 0) {
                check_slaac(slaacfd);
                close(slaacfd);
        }
        check_udp_errors(fd, ia.ia_muxid);
        policy.sc_default = SPF_BLOCK;
        policy.sc_count = 2;
        policy.sc_rules[0] = (struct spf_rule){ .sr_family = 6,
            .sr_proto = IPPROTO_ICMPV6, .sr_action = SPF_PASS };
        policy.sc_rules[1] = (struct spf_rule){ .sr_family = 6,
            .sr_proto = IPPROTO_TCP, .sr_action = SPF_PASS,
            .sr_direction = SPF_OUT, .sr_dport = 37251,
            .sr_flags = SPF_DPORT | SPF_KEEP_STATE };
        load.ic_len = sizeof(policy);
        CHECK(ioctl(control, I_STR, &load) == 0);
        check_tcp_wire(fd, peer, ia.ia_muxid, peer_mac, 1);
        policy.sc_default = SPF_DISABLED;
        policy.sc_count = 0;
        load.ic_len = sizeof(policy);
        CHECK(ioctl(control, I_STR, &load) == 0);
        close(control);
        check_tcp_errors(fd, ia.ia_muxid);
        CHECK(ioctl(ipfd, I_UNLINK, ia.ia_muxid) == 0);
        close(fd);
        check_addressless_attach(ipfd);
        close(tcpctl);
        close(udpctl);
        close(ipfd);
        printf("ip6test: %d failures\n", failures);
        return failures != 0;
}
