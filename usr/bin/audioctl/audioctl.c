/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * audioctl: audiod's devices listed, the one played on chosen, and a
 * device's level and mute set.
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../lib/libaport/aport.h"

static void
usage(void)
{
        fprintf(stderr,
            "usage: audioctl\n"
            "       audioctl -d unit\n"
            "       audioctl [-u unit] [-l dB] [-m | -M]\n");
        exit(2);
}

static long
number(const char *s, const char *opt)
{
        char *end;
        long n = strtol(s, &end, 10);

        if (*end != '\0' || end == s || n < 0 || n >= AP_MAXDEVICES) {
                fprintf(stderr, "audioctl: %s %s: not a unit\n", opt, s);
                exit(2);
        }
        return n;
}

static void
list(const struct ap_devices *d)
{
        if (d->n == 0)
                printf("no devices\n");
        for (uint32_t i = 0; i < d->n && i < AP_MAXDEVICES; i++) {
                const struct ap_device *e = &d->dev[i];

                int in = (e->flags & AP_DEV_CAPTURE) != 0;

                printf("%u %s %.2f dB%s (%.2f to %.2f dB%s)%s%s%s\n", e->unit,
                    e->name[0] != '\0' ? e->name : "?",
                    e->volume.level / 100.0, e->volume.mute ? " muted" : "",
                    e->volmin / 100.0, e->volmax / 100.0,
                    (e->flags & AP_DEV_HWVOL) != 0 ? "" : ", in the mix",
                    in ? " input" : "",
                    (e->flags & AP_DEV_CURRENT) != 0 ?
                    (in ? " recording" : " playing") : "",
                    (e->flags & AP_DEV_BUSY) != 0 ? " busy" : "");
        }
}

int
main(int argc, char **argv)
{
        struct ap_devices d;
        struct aport *ap;
        long unit = -1, dev = -1;
        int ch, mute = -1, setlevel = 0;
        int32_t level = 0;

        while ((ch = getopt(argc, argv, "d:l:mMu:")) != -1) {
                switch (ch) {
                case 'd':
                        dev = number(optarg, "-d");
                        break;
                case 'l': {
                        char *end;
                        double db = strtod(optarg, &end);

                        if (*end != '\0' || end == optarg || !(fabs(db) <
                            1000)) {
                                fprintf(stderr, "audioctl: -l %s: not a "
                                    "level in dB\n", optarg);
                                return 2;
                        }
                        level = (int32_t)lround(db * 100);
                        setlevel = 1;
                        break;
                }
                case 'm':
                        mute = 1;
                        break;
                case 'M':
                        mute = 0;
                        break;
                case 'u':
                        unit = number(optarg, "-u");
                        break;
                default:
                        usage();
                }
        }
        if (optind != argc || (dev >= 0 && (unit >= 0 || setlevel ||
            mute >= 0)) || (unit >= 0 && !setlevel && mute < 0))
                usage();
        if ((ap = ap_connect(NULL)) == NULL) {
                fprintf(stderr, "audioctl: the server: %s\n",
                    strerror(errno));
                return 1;
        }
        if (dev >= 0) {
                if (ap_setdevice(ap, (uint32_t)dev) != 0) {
                        fprintf(stderr, "audioctl: unit %ld: %s\n", dev,
                            strerror(errno));
                        return 1;
                }
                ap_close(ap);
                return 0;
        }
        if (ap_devices(ap, &d) != 0) {
                fprintf(stderr, "audioctl: %s\n", strerror(errno));
                return 1;
        }
        if (!setlevel && mute < 0) {
                list(&d);
                ap_close(ap);
                return 0;
        }
        /* The unit: as given, else the one playing, else the first output. */
        {
                const struct ap_device *e = NULL;

                for (uint32_t i = 0; i < d.n && i < AP_MAXDEVICES; i++)
                        if (unit >= 0 ? d.dev[i].unit == (uint32_t)unit :
                            (d.dev[i].flags & (AP_DEV_CURRENT |
                            AP_DEV_CAPTURE)) == AP_DEV_CURRENT)
                                e = &d.dev[i];
                for (uint32_t i = 0; e == NULL && unit < 0 && i < d.n &&
                    i < AP_MAXDEVICES; i++)
                        if ((d.dev[i].flags & AP_DEV_CAPTURE) == 0)
                                e = &d.dev[i];
                if (e == NULL) {
                        fprintf(stderr, unit >= 0 ? "audioctl: unit %ld: "
                            "no such device\n" : "audioctl: no devices\n",
                            unit);
                        return 1;
                }
                if (ap_devvol(ap, e->unit, setlevel ? level : e->volume.level,
                    mute >= 0 ? mute : e->volume.mute) != 0) {
                        fprintf(stderr, "audioctl: unit %u: %s\n", e->unit,
                            strerror(errno));
                        return 1;
                }
        }
        ap_close(ap);
        return 0;
}
