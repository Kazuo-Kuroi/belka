/* SPDX-License-Identifier: MIT */
/*
 * uk_session.c - logind (sd-bus) and direct device access.
 */
#if defined(__linux__)
#define _GNU_SOURCE
#endif

#include "uk_session.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#if UKIYOE_HAVE_LOGIND
#include <systemd/sd-bus.h>
#include <systemd/sd-login.h>
#endif

#define DRM_MAJOR 226
#define MAX_DEVICES 64

typedef struct {
    int   fd;
    dev_t rdev;
} device;

struct uk_session {
    uk_session_events ev;
    bool              logind;
    bool              active;
    char              seat[64];
    device            devices[MAX_DEVICES];
    unsigned          ndevices;
#if UKIYOE_HAVE_LOGIND
    sd_bus           *bus;
    char             *session_path;
    char              seat_path[128];
    sd_bus_slot      *pause_slot, *resume_slot;
#endif
};

static void set_active(uk_session *s, bool active)
{
    if (s->active == active)
        return;
    s->active = active;
    if (s->ev.active)
        s->ev.active(s->ev.ud, active);
}

static void remember(uk_session *s, int fd, dev_t rdev)
{
    if (s->ndevices < MAX_DEVICES)
        s->devices[s->ndevices++] = (device){ fd, rdev };
}

/* Forget fd; returns its device number (0 if unknown). */
static dev_t forget(uk_session *s, int fd)
{
    for (unsigned i = 0; i < s->ndevices; i++)
        if (s->devices[i].fd == fd) {
            dev_t d = s->devices[i].rdev;
            s->devices[i] = s->devices[--s->ndevices];
            return d;
        }
    return 0;
}

/* ---- logind ------------------------------------------------------------- */

#if UKIYOE_HAVE_LOGIND

static int on_pause(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    (void)err;
    uk_session *s = ud;
    uint32_t maj, min;
    const char *type;
    if (sd_bus_message_read(m, "uus", &maj, &min, &type) < 0)
        return 0;
    if (maj == DRM_MAJOR)
        set_active(s, false); /* stop using the GPU first... */
    if (!strcmp(type, "pause")) /* ...then let logind take it */
        sd_bus_call_method(s->bus, "org.freedesktop.login1", s->session_path,
                           "org.freedesktop.login1.Session",
                           "PauseDeviceComplete", NULL, NULL, "uu", maj, min);
    return 0;
}

static int on_resume(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    (void)err;
    uk_session *s = ud;
    uint32_t maj, min;
    int fd;
    if (sd_bus_message_read(m, "uuh", &maj, &min, &fd) < 0)
        return 0;
    /* For the GPU, logind hands back the same open device; ours stays. */
    if (maj == DRM_MAJOR)
        set_active(s, true);
    return 0;
}

static bool logind_start(uk_session *s)
{
    char *id = NULL, *seat = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    const char *path;
    bool ok = false;

    if (sd_pid_get_session(getpid(), &id) < 0) {
        const char *env = getenv("XDG_SESSION_ID");
        if (!env || !(id = strdup(env)))
            goto out;
    }
    if (sd_session_get_seat(id, &seat) < 0 || !seat) {
        fprintf(stderr, "ukiyoe: logind session %s has no seat\n", id);
        goto out;
    }
    snprintf(s->seat, sizeof s->seat, "%s", seat);
    snprintf(s->seat_path, sizeof s->seat_path, "/org/freedesktop/login1/seat/%s",
             seat);
    if (sd_bus_open_system(&s->bus) < 0)
        goto out;
    if (sd_bus_call_method(s->bus, "org.freedesktop.login1",
                           "/org/freedesktop/login1",
                           "org.freedesktop.login1.Manager", "GetSession",
                           &err, &reply, "s", id) < 0 ||
        sd_bus_message_read(reply, "o", &path) < 0)
        goto out;
    s->session_path = strdup(path);
    if (!s->session_path)
        goto out;
    sd_bus_error_free(&err);
    if (sd_bus_call_method(s->bus, "org.freedesktop.login1", s->session_path,
                           "org.freedesktop.login1.Session", "TakeControl",
                           &err, NULL, "b", 0) < 0) {
        fprintf(stderr, "ukiyoe: logind TakeControl: %s\n",
                err.message ? err.message : "failed");
        goto out;
    }
    sd_bus_match_signal(s->bus, &s->pause_slot, "org.freedesktop.login1",
                        s->session_path, "org.freedesktop.login1.Session",
                        "PauseDevice", on_pause, s);
    sd_bus_match_signal(s->bus, &s->resume_slot, "org.freedesktop.login1",
                        s->session_path, "org.freedesktop.login1.Session",
                        "ResumeDevice", on_resume, s);
    ok = true;

out:
    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
    free(id);
    free(seat);
    if (!ok && s->bus) {
        s->bus = sd_bus_flush_close_unref(s->bus);
        free(s->session_path);
        s->session_path = NULL;
    }
    return ok;
}

static int logind_open(uk_session *s, const char *path, int flags)
{
    struct stat st;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int fd = -1, bfd, inactive = 0;
    if (stat(path, &st) < 0 || !S_ISCHR(st.st_mode))
        return -1;
    if (sd_bus_call_method(s->bus, "org.freedesktop.login1", s->session_path,
                           "org.freedesktop.login1.Session", "TakeDevice",
                           &err, &reply, "uu", major(st.st_rdev),
                           minor(st.st_rdev)) < 0 ||
        sd_bus_message_read(reply, "hb", &bfd, &inactive) < 0) {
        fprintf(stderr, "ukiyoe: logind TakeDevice %s: %s\n", path,
                err.message ? err.message : "failed");
        goto out;
    }
    fd = fcntl(bfd, F_DUPFD_CLOEXEC, 0); /* the message owns bfd */
    if (fd >= 0 && (flags & O_NONBLOCK))
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    if (fd >= 0) {
        remember(s, fd, st.st_rdev);
        if (major(st.st_rdev) == DRM_MAJOR)
            set_active(s, !inactive);
    }
out:
    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
    return fd;
}

static void logind_release(uk_session *s, dev_t d)
{
    sd_bus_call_method(s->bus, "org.freedesktop.login1", s->session_path,
                       "org.freedesktop.login1.Session", "ReleaseDevice",
                       NULL, NULL, "uu", major(d), minor(d));
}

#endif /* UKIYOE_HAVE_LOGIND */

/* ---- Common ---------------------------------------------------------------- */

uk_session *uk_session_create(const uk_session_events *ev)
{
    uk_session *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    if (ev)
        s->ev = *ev;
    s->active = true;
#if UKIYOE_HAVE_LOGIND
    s->logind = logind_start(s);
#endif
    if (!s->logind) {
        const char *seat = getenv("XDG_SEAT");
        snprintf(s->seat, sizeof s->seat, "%s", seat && *seat ? seat : "seat0");
        fprintf(stderr, "ukiyoe: no logind session control; opening devices "
                        "directly (needs the video and input groups)\n");
    }
    return s;
}

void uk_session_destroy(uk_session *s)
{
    if (!s)
        return;
    while (s->ndevices)
        uk_session_close(s, s->devices[0].fd);
#if UKIYOE_HAVE_LOGIND
    if (s->bus) {
        sd_bus_call_method(s->bus, "org.freedesktop.login1", s->session_path,
                           "org.freedesktop.login1.Session", "ReleaseControl",
                           NULL, NULL, "");
        sd_bus_slot_unref(s->pause_slot);
        sd_bus_slot_unref(s->resume_slot);
        sd_bus_flush_close_unref(s->bus);
    }
    free(s->session_path);
#endif
    free(s);
}

const char *uk_session_kind(const uk_session *s)
{
    return s->logind ? "logind" : "direct";
}

const char *uk_session_seat(const uk_session *s) { return s->seat; }
bool uk_session_active(const uk_session *s) { return s->active; }

int uk_session_open(uk_session *s, const char *path, int flags)
{
#if UKIYOE_HAVE_LOGIND
    if (s->logind)
        return logind_open(s, path, flags);
#endif
    int fd = open(path, flags | O_CLOEXEC);
    if (fd >= 0) {
        struct stat st;
        remember(s, fd, fstat(fd, &st) == 0 ? st.st_rdev : 0);
    }
    return fd;
}

void uk_session_close(uk_session *s, int fd)
{
    dev_t d = forget(s, fd);
#if UKIYOE_HAVE_LOGIND
    if (s->logind && d)
        logind_release(s, d);
#else
    (void)d;
#endif
    close(fd);
}

int uk_session_switch_vt(uk_session *s, unsigned vt)
{
#if UKIYOE_HAVE_LOGIND
    if (s->logind)
        return sd_bus_call_method(s->bus, "org.freedesktop.login1",
                                  s->seat_path, "org.freedesktop.login1.Seat",
                                  "SwitchTo", NULL, NULL, "u", vt) < 0 ? -1 : 0;
#endif
    (void)s;
    (void)vt;
    return -1;
}

int uk_session_fd(uk_session *s)
{
#if UKIYOE_HAVE_LOGIND
    if (s->logind)
        return sd_bus_get_fd(s->bus);
#endif
    (void)s;
    return -1;
}

void uk_session_dispatch(uk_session *s)
{
#if UKIYOE_HAVE_LOGIND
    if (s->logind)
        while (sd_bus_process(s->bus, NULL) > 0)
            ;
#else
    (void)s;
#endif
}
