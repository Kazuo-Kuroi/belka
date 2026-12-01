/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-30
 * SPDX-License-Identifier: MIT
 */

/*
 * dlpromisc: hold an Ethernet DLPI device in promiscuous mode, or one
 * multicast group enabled, for a while, as a packet capture or a
 * protocol that listens on a group would.
 *
 *      dlpromisc /dev/<interface> seconds [group]
 *
 * Opens the device, asks for every frame (DL_PROMISCON_REQ,
 * DL_PROMISC_PHYS), or for the group's (DL_ENABMULTI_REQ, the group as
 * six hexadecimal bytes separated by colons), waits for the
 * acknowledgment, sleeps, and closes it, which ends the mode or
 * disables the group. Exits 0 if the device took the request.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stropts.h>
#include <sys/dlpi.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
        dl_promiscon_req_t pon = { DL_PROMISCON_REQ, DL_PROMISC_PHYS };
        struct {
                dl_enabmulti_req_t req;
                unsigned char addr[6];
        } em;
        union {
                t_uscalar_t     prim;
                dl_ok_ack_t     ok;
                char            buf[256];
        } ack;
        struct strbuf c = { 0, (int)sizeof(pon), (char *)&pon };
        struct strbuf r = { sizeof(ack.buf), 0, ack.buf };
        struct pollfd p;
        int fd, flags = 0;

        if (argc != 3 && argc != 4) {
                fprintf(stderr, "usage: dlpromisc device seconds [group]\n");
                return 2;
        }
        if (argc == 4) {
                unsigned int b[6];

                if (sscanf(argv[3], "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2],
                    &b[3], &b[4], &b[5]) != 6) {
                        fprintf(stderr, "dlpromisc: %s: not an address\n",
                            argv[3]);
                        return 2;
                }
                memset(&em, 0, sizeof(em));
                em.req.dl_primitive = DL_ENABMULTI_REQ;
                em.req.dl_addr_length = 6;
                em.req.dl_addr_offset = sizeof(em.req);
                for (int i = 0; i < 6; i++)
                        em.addr[i] = (unsigned char)b[i];
                c.len = (int)sizeof(em);
                c.buf = (char *)&em;
        }
        if ((fd = open(argv[1], O_RDWR)) < 0) {
                perror(argv[1]);
                return 1;
        }
        p.fd = fd;
        p.events = POLLIN | POLLPRI;
        if (putmsg(fd, &c, NULL, 0) != 0 || poll(&p, 1, 2000) != 1 ||
            getmsg(fd, &r, NULL, &flags) < 0 ||
            r.len < (int)sizeof(t_uscalar_t) || ack.prim != DL_OK_ACK) {
                fprintf(stderr, "dlpromisc: %s: not taken\n", argv[1]);
                return 1;
        }
        sleep((unsigned int)atoi(argv[2]));
        close(fd);
        return 0;
}
