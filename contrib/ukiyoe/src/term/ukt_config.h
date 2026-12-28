/* SPDX-License-Identifier: MIT */
/*
 * ukt_config.h - ukiyoe-term's settings and the termrc files that set
 * them.
 *
 * A termrc is lines of a key and a value; '#' starts a comment:
 *
 *   background   #1D2B5C
 *   foreground   white
 *   color1       rgb:cc/33/33
 *   scrollback   2000
 *
 * Files are read in turn over the built-in defaults, each setting only
 * the keys it names. A bad line is reported and skipped; the rest of
 * the file still counts. docs/DESKTOP.md lists the keys.
 */
#ifndef UKIYOE_UKT_CONFIG_H
#define UKIYOE_UKT_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UKT_PATH_MAX 1024

typedef struct ukt_config {
    uint32_t background, foreground;   /* 0xRRGGBB */
    uint32_t cursor, cursor_text;
    uint32_t selection, selection_text;
    uint32_t bold;                     /* bold text in the default color */
    bool     has_bold;                 /* else bold keeps its color */
    bool     bold_bright;              /* bold colors 0-7 drawn as 8-15 */
    uint32_t palette[16];              /* color0 .. color15 */
    int      columns, rows;
    int      scrollback;               /* lines */
    char     shell[UKT_PATH_MAX];      /* "" : $SHELL */
    bool     login_shell;
    char     term[64];                 /* TERM */
    bool     backspace_del;            /* Backspace sends DEL, else BS */
    bool     visual_bell;              /* flash on BEL, else nothing */
} ukt_config;

/* Problems found while reading: line is 0 for the file as a whole. */
typedef void (*ukt_config_report)(void *ud, const char *source,
                                  unsigned line, bool error,
                                  const char *msg);

void ukt_config_defaults(ukt_config *c);

/* Apply the settings in text (named source in reports). Returns the
 * number of errors (bad lines, skipped). Unknown keys are warnings. */
int  ukt_config_parse(ukt_config *c, const char *text, const char *source,
                      ukt_config_report report, void *ud);
/* The same from a file. Returns -1 if it cannot be read (errno set),
 * else the number of errors. */
int  ukt_config_load(ukt_config *c, const char *path,
                     ukt_config_report report, void *ud);

/* One color as termrc writes them: #RGB, #RRGGBB, rgb:RR/GG/BB (one to
 * four hex digits a channel, scaled) or a name (black, red, green,
 * yellow, blue, magenta, cyan, white, gray or gray, with a "bright"
 * prefix for the bright ones, and indigo and cream, the desktop's).
 * Returns false if s is none of these. */
bool ukt_parse_color(const char *s, uint32_t *rgb);

/* The user's termrc: $XDG_CONFIG_HOME/ukiyoe/termrc, else
 * ~/.config/ukiyoe/termrc. false if neither variable is set. */
bool ukt_config_user_path(char *buf, size_t cap);

/* The color of a cell color (UKT_COLOR_*) as drawn: the default
 * colors, the palette, the 6x6x6 cube and gray ramp, or RGB. fg tells
 * which default to use. */
uint32_t ukt_config_rgb(const ukt_config *c, uint32_t color, bool fg);

#endif /* UKIYOE_UKT_CONFIG_H */
