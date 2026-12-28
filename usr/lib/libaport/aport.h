/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * libaport: a client of audiod(8). A connection (struct aport) may
 * open one port, a stream of frames the server mixes and plays, and
 * may list the devices and set their levels.
 *
 * Playing: ap_open with a format and a ring of frames; then either
 * ap_play, which writes all it is given, starting the port once the
 * ring is full and waiting for room as it plays, then ap_drain; or, for
 * a program with a poll loop of its own, ap_write what ap_fillable
 * allows, ap_start, and poll ap_fd: when it is readable, ap_event
 * gives what the server said (AP_EV_WAKE: there is room again).
 *
 * Recording (root and the group AP_GROUP only, else EACCES):
 * ap_record_open; then ap_record, which starts the port and waits for
 * all the frames it is asked for; or ap_start, and ap_read what
 * ap_readable has, at each AP_EV_WAKE (frames to read). Frames the
 * client is too slow for are lost and counted (ap_dropped, and
 * AP_EV_DROPOUT): an overrun. ap_stop stops it.
 *
 * The calls return -1 with errno (the server's error, or EPIPE once
 * it has gone) unless they say otherwise. A connection is for one
 * thread at a time.
 */

#ifndef _APORT_H_
#define _APORT_H_

#include <stddef.h>
#include <stdint.h>

#include "aport_proto.h"

/* The socket, if set and no path is given. */
#define AP_SOCKET_ENV   "AUDIOD_SOCKET"

struct aport;

struct ap_event {
        uint32_t        type;           /* AP_EV_* */
        struct ap_dropout dropout;      /* AP_EV_DROPOUT's */
};

/* Connected to the server at path (NULL: as above), or NULL. */
struct aport *ap_connect(const char *path);
void ap_close(struct aport *);
int ap_fd(const struct aport *);        /* to poll for events */

/*
 * The port: format, the ring's frames (AP_MINFRAMES to AP_MAXFRAMES),
 * and the fill point (frames free when the server wakes us; 0: half).
 */
int ap_open(struct aport *, const struct ap_format *, uint32_t,
    uint32_t);
/* A recording port, the same way. */
int ap_record_open(struct aport *, const struct ap_format *, uint32_t,
    uint32_t);
uint32_t ap_frames(const struct aport *);
uint32_t ap_framebytes(const struct aport *);

/* Frames that may be written now. */
uint32_t ap_fillable(struct aport *);
/* At most n frames, as many as there is room for: how many. */
uint32_t ap_write(struct aport *, const void *, uint32_t);
/* All n frames, waiting for room; the port started when it fills. */
int ap_play(struct aport *, const void *, uint32_t);

/* Recording: frames that may be read now; at most n read: how many. */
uint32_t ap_readable(struct aport *);
uint32_t ap_read(struct aport *, void *, uint32_t);
/* All n frames, waiting for them; the port started if it is not. */
int ap_record(struct aport *, void *, uint32_t);

int ap_start(struct aport *);
int ap_stop(struct aport *);            /* where it is; frames kept */
int ap_flush(struct aport *);           /* stopped: frames dropped */
/* What is written played, then stopped: waits for it. */
int ap_drain(struct aport *);
/* The port's level, hundredths of a dB (at most 0), and mute. */
int ap_setvol(struct aport *, int32_t, int);

/*
 * Frames written (recording: read), and played as silence for want of
 * them (recording: lost to overruns).
 */
uint64_t ap_written(const struct aport *);
uint64_t ap_dropped(const struct aport *);
/*
 * Frame *frame of the stream was or will be heard at *ns
 * (CLOCK_MONOTONIC), as the server last said: 0, or -1 before it has
 * said.
 */
int ap_position(struct aport *, uint64_t *, int64_t *);

/*
 * The next event: 1 with it in *ev; 0 if none came within ms
 * milliseconds (-1: wait for one); -1 if the server has gone.
 */
int ap_event(struct aport *, struct ap_event *, int);

/* The devices, the one to play on, and a device's level and mute. */
int ap_devices(struct aport *, struct ap_devices *);
int ap_setdevice(struct aport *, uint32_t);
int ap_devvol(struct aport *, uint32_t, int32_t, int);

#endif /* _APORT_H_ */
