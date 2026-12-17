/* SPDX-License-Identifier: MIT */
/*
 * uk_transport.h - the byte-stream transport under the protocol.
 *
 * The default implementation is Unix domain sockets (uk_transport_unix.c).
 * A STREAMS implementation can provide the same functions and be selected
 * at build time (UKIYOE_TRANSPORT=streams); it is not written yet.
 *
 * All descriptors returned are non-blocking and close-on-exec.
 */
#ifndef UKIYOE_UK_TRANSPORT_H
#define UKIYOE_UK_TRANSPORT_H

#include <stddef.h>
#include <sys/types.h>

#define UK_DEFAULT_DISPLAY "ukiyoe-0"

/* Resolve a display name to a socket path. name may be NULL (use
 * $UKIYOE_DISPLAY, else UK_DEFAULT_DISPLAY). A name containing '/' is a
 * path; otherwise it is relative to $XDG_RUNTIME_DIR, or without it to
 * /tmp/ukiyoe-UID (which the server makes, mode 0700, and which server
 * and clients refuse unless it is the user's own and closed to others).
 * Returns 0, or -1 if the path cannot be formed. */
int uk_transport_path(const char *name, char *out, size_t cap);

/* Server: create the listening endpoint. Takes a lock (<path>.lock) so a
 * second server fails instead of stealing the socket, and removes a stale
 * socket left by a dead server. Returns the listen fd or -1. *lock_fd
 * receives the lock's descriptor; keep it open while listening. */
int uk_transport_listen(const char *path, int *lock_fd);
/* Accept one connection; -1 if none or on error. */
int uk_transport_accept(int listen_fd);
/* Client: connect. Returns the fd or -1. */
int uk_transport_connect(const char *path);

/* Send bytes with optional descriptors attached. Returns bytes sent, or
 * -1 with errno set (EAGAIN if it would block). */
ssize_t uk_transport_send(int fd, const void *buf, size_t len,
                          const int *fds, unsigned nfds);
/* Receive bytes and any descriptors that arrive with them (at most
 * maxfds; extra ones are closed and reported as an error). Returns bytes
 * read, 0 on EOF, or -1 with errno set. */
ssize_t uk_transport_recv(int fd, void *buf, size_t cap, int *fds,
                          unsigned *nfds, unsigned maxfds);

/* The peer's user id. Returns 0, or -1 if the platform cannot tell. */
int uk_transport_peer_uid(int fd, uid_t *uid);

#endif /* UKIYOE_UK_TRANSPORT_H */
