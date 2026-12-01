/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-30
 * SPDX-License-Identifier: MIT
 */

/*
 * dlpromisc: hold an Ethernet DLPI device in promiscuous mode for a
 * while, as a packet capture would.
 *
 *      dlpromisc /dev/<interface> seconds
 *
 * Opens the device, asks for every frame (DL_PROMISCON_REQ,
 * DL_PROMISC_PHYS), waits for the acknowledgment, sleeps, and closes
 * it, which ends the mode. Exits 0 if the device took the request.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <stropts.h>
#include <sys/dlpi.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
        dl_promiscon_req_t pon = { DL_PROMISCON_REQ, DL_PROMISC_PHYS };
        union {
                t_uscalar_t     prim;
                dl_ok_ack_t     ok;
                char            buf[256];
        } ack;
        struct strbuf c = { 0, (int)sizeof(pon), (char *)&pon };
        struct strbuf r = { sizeof(ack.buf), 0, ack.buf };
        struct pollfd p;
        int fd, flags = 0;

        if (argc != 3) {
                fprintf(stderr, "usage: dlpromisc device seconds\n");
                return 2;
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
