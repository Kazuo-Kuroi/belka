/* SPDX-License-Identifier: MIT */
/*
 * uk_spawn.h - how the shell and the desktop programs start programs.
 *
 * A command runs as `/bin/sh -c COMMAND`, so it may be any shell command
 * line, in a session of its own (it outlives the caller and gets none of
 * its terminal's signals), in the home folder, with UKIYOE_DISPLAY naming
 * the server's socket if given, stdin from /dev/null, no blocked or
 * ignored signals, and none of the caller's descriptors but stdout and
 * stderr.
 *
 * In the server only the shell uses this, for commands from the user's
 * own files and command line: no client request leads here.
 */
#ifndef UKIYOE_UK_SPAWN_H
#define UKIYOE_UK_SPAWN_H

#include <sys/types.h>

/* Start command; display is the socket path for UKIYOE_DISPLAY (NULL:
 * the environment as it is). Returns the child's pid, or -1 with errno
 * set (EINVAL: no command; else why fork or exec failed). The caller
 * reaps it. */
pid_t uk_spawn(const char *command, const char *display);

/* The same, but the command runs as a grandchild that the caller never
 * sees (init reaps it): for programs with no loop to reap children in.
 * Returns 0, or -1 with errno set. */
int   uk_spawn_detached(const char *command, const char *display);

#endif /* UKIYOE_UK_SPAWN_H */
