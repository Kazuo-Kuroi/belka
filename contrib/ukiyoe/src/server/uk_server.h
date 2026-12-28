/* SPDX-License-Identifier: MIT */
/*
 * uk_server.h - the Ukiyo-e server: one single-threaded event loop that
 * accepts clients, keeps window and display-list state, and redraws the
 * whole desktop on every dirty frame.
 */
#ifndef UKIYOE_UK_SERVER_H
#define UKIYOE_UK_SERVER_H

#include <stdbool.h>
#include <stdint.h>

#include "../common/uk_text.h"
#include "uk_backend.h"
#include "uk_chestrc.h"
#include "uk_im.h"

/* The default size when the configuration names none and offers it. The
 * server's own title bars, menus, taskbar and tooltips use the default
 * size, growing with it (uk_chrome.h). */
#define UK_CHROME_PX      13

/* One font size: the regular and bold chains at that size. */
typedef struct uk_font_size_config {
    uint32_t    px;                          /* its name: 1..UK_FONT_PX_MAX */
    const char *font_paths[UK_FONTSET_MAX];  /* fallback chain, in order */
    uint32_t    font_count;
    /* The bold face: these fonts, then the regular chain (all of it when
     * there are none). */
    const char *bold_font_paths[UK_FONTSET_MAX];
    uint32_t    bold_font_count;
} uk_font_size_config;

typedef struct uk_server_config {
    const char *socket_path;                 /* full path to listen on */
    /* The sizes clients may use, each named by its pixel size (unique).
     * With none, the single size below is used instead. */
    uk_font_size_config sizes[UK_FONT_SIZES_MAX];
    uint32_t    size_count;
    /* The size announced as the default, and used for display lists that
     * choose none: 0 means UK_CHROME_PX if configured, else the smallest. */
    uint32_t    default_px;
    /* Shorthand for one size, named default_px (or UK_CHROME_PX). */
    const char *font_paths[UK_FONTSET_MAX];
    uint32_t    font_count;
    const char *bold_font_paths[UK_FONTSET_MAX];
    uint32_t    bold_font_count;
    /* The monospace chain (LK_FACE_MONO), one size for all; with none,
     * the default size's regular chain stands in. */
    const char *mono_font_paths[UK_FONTSET_MAX];
    uint32_t    mono_font_count;
    uint32_t    frame_interval_us;           /* 0 = default (60 Hz) */
    uint32_t    ping_interval_ms;            /* 0 = default (5 s) */
    uint32_t    max_clients;                 /* 0 = default (64) */
    uint32_t    max_windows_per_client;      /* 0 = default (64) */
    uint32_t    cost_factor;                 /* list budget, in screens of
                                                pixels; 0 = default (16) */
    bool        quiet;                       /* no log output */
    bool        show_clock;                  /* clock on the taskbar */
    uk_im_create_fn im_create;               /* NULL: pass-through */
    bool        focus_follows_pointer;       /* else click to focus */
    uint32_t    tooltip_delay_ms;            /* rest before a tooltip
                                                shows; 0 = default (600) */
    /* Shell commands started once the server listens (uk_server_spawn). */
    const char *const *exec_commands;
    uint32_t    exec_count;
    /* The toolchest's menus (uk_chestrc.h): this file, else the user's
     * chestrc; then the system's (may be NULL); then the built-in. */
    const char *chestrc_path;
    const char *chestrc_system;
    bool        show_toolchest;              /* the toolchest, top-left */
} uk_server_config;

typedef struct uk_server uk_server;

/* Takes ownership of backend. Returns NULL on failure (logged). */
uk_server *uk_server_create(const uk_server_config *cfg, uk_backend *backend);
void       uk_server_destroy(uk_server *s);

/* Run until uk_server_stop(). Returns 0, or -1 on a fatal error. */
int  uk_server_run(uk_server *s);
/* One loop iteration, waiting at most timeout_ms (-1 = until something
 * happens). Returns 0, or -1 on a fatal error. */
int  uk_server_dispatch(uk_server *s, int timeout_ms);
/* Ask the loop to return. Safe from signal handlers and other threads. */
void uk_server_stop(uk_server *s);

/* Start a shell command as the shell starts programs (uk_spawn.h): with
 * UKIYOE_DISPLAY naming this server. The server reaps it and logs how it
 * ended if it failed. Returns 0, or -1 (logged) if it could not start or
 * UK_CHILDREN_MAX are still running. */
#define UK_CHILDREN_MAX 256
int  uk_server_spawn(uk_server *s, const char *command);

/* The toolchest's menus, and reading them again (f.restart): a file with
 * errors is logged and the menus stay as they were. */
const uk_chest *uk_server_chest(uk_server *s);
void            uk_server_reload_chest(uk_server *s);

uk_backend *uk_server_backend(uk_server *s);
/* The most recently rendered desktop (the render buffer). */
const uk_surface *uk_server_last_frame(uk_server *s);

#endif /* UKIYOE_UK_SERVER_H */
