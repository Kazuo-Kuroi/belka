/* SPDX-License-Identifier: MIT */
/*
 * uk_session.h - access to the seat's devices for the KMS backend.
 *
 * With systemd-logind (over D-Bus), the server takes control of its
 * session and has logind open the GPU and input devices for it; logind
 * pauses them when the user switches to another VT and resumes them on
 * return, and switches VTs on request. Without logind ("direct"), devices
 * are opened as files, which needs root or membership of the video and
 * input groups, and VT switching is not available.
 */
#ifndef UKIYOE_UK_SESSION_H
#define UKIYOE_UK_SESSION_H

#include <stdbool.h>

typedef struct uk_session_events {
    void *ud;
    /* The session became active (our VT is shown) or inactive. While
     * inactive, the GPU must not be used and input is paused. */
    void (*active)(void *ud, bool active);
} uk_session_events;

typedef struct uk_session uk_session;

/* Try logind, then direct device access. Returns NULL only if neither
 * is possible (reason on stderr). */
uk_session *uk_session_create(const uk_session_events *ev);
void        uk_session_destroy(uk_session *s);

const char *uk_session_kind(const uk_session *s); /* "logind" or "direct" */
const char *uk_session_seat(const uk_session *s); /* e.g. "seat0" */
bool        uk_session_active(const uk_session *s);

/* Open / close a device node (flags as for open(2)). Returns an fd or -1. */
int  uk_session_open(uk_session *s, const char *path, int flags);
void uk_session_close(uk_session *s, int fd);

/* Switch to another VT (1-based). Returns 0, or -1 if not possible. */
int  uk_session_switch_vt(uk_session *s, unsigned vt);

/* Descriptor to poll (the D-Bus connection), or -1; dispatch when ready. */
int  uk_session_fd(uk_session *s);
void uk_session_dispatch(uk_session *s);

#endif /* UKIYOE_UK_SESSION_H */
