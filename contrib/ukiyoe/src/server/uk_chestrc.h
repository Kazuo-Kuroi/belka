/* SPDX-License-Identifier: MIT */
/*
 * uk_chestrc.h - the toolchest's menus, read from a chestrc file: an
 * IRIX-like subset, so most 4Dwm files load.
 *
 *     Menu ToolChest            # the top menu: the toolchest's titles
 *     {
 *         "&Applications"  f.menu Apps
 *     }
 *     Menu Apps
 *     {
 *         "Gallery"   _G    f.checkexec "ukiyoe-gallery"
 *         no-label          f.separator
 *         "Log Out..."      f.quit
 *     }
 *
 * An item is a label (quoted, a bare word, or no-label), an optional mwm
 * mnemonic (_X) and accelerator (ignored: the toolchest has none), then a
 * function. A '&' in the label marks the mnemonic letter ("&&" is a '&').
 * Lines whose first character is '#' or '!' are comments, '#' also ends a
 * line after a token, and a '\' at the end of a line joins the next one.
 * In quoted strings \" is a quote and \\ a backslash.
 *
 * Functions: f.exec and f.checkexec (also .sh) run a command through
 * /bin/sh -c, the rest of the line or one quoted string; f.checkexec's item
 * is disabled while the command's first word is not found. f.menu NAME,
 * f.separator, f.title (a disabled heading), f.quit (f.quit_mwm), f.restart
 * (reload the file) and f.nop (disabled). Other f. functions load as
 * disabled items, with a warning. "! command" is f.exec.
 *
 * Errors (with line numbers) refuse the whole file; warnings do not. Pure
 * code but for uk_chest_check_exec and the loaders, which read files.
 */
#ifndef UKIYOE_UK_CHESTRC_H
#define UKIYOE_UK_CHESTRC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "uk_menu.h"

#define UK_CHEST_TOP          "ToolChest"  /* the top menu's name */
#define UK_CHEST_FILE_MAX     (1u << 20)   /* bytes */
#define UK_CHEST_LINE_MAX     8192         /* bytes, joined lines included */
#define UK_CHEST_NAME_MAX     128          /* bytes in a menu's name */
#define UK_CHEST_COMMAND_MAX  4096         /* bytes */
#define UK_CHEST_ERRORS_MAX   20           /* reported before giving up */
/* Menus, items and nesting are the menu engine's: UK_MENUS_MAX menus,
 * UK_MENU_ITEMS_MAX items, labels under UK_MENU_LABEL_MAX bytes, and the
 * top's menus at most UK_MENU_NEST deep (the top itself is not a level,
 * as a menu bar is not). */

typedef enum uk_chest_fn {
    UK_CHEST_EXEC,
    UK_CHEST_CHECKEXEC,
    UK_CHEST_MENU,
    UK_CHEST_SEPARATOR,
    UK_CHEST_TITLE,
    UK_CHEST_QUIT,
    UK_CHEST_RESTART,
    UK_CHEST_NOP,
    UK_CHEST_UNSUPPORTED   /* another f. function: shown disabled */
} uk_chest_fn;

typedef struct uk_chest_action {
    uk_chest_fn fn;
    const char *command;   /* EXEC, CHECKEXEC; else NULL */
    uint32_t    line;      /* where the item is in the file */
} uk_chest_action;

typedef struct uk_chest uk_chest;

/* Problems found while reading. line 0: the file as a whole. */
typedef void (*uk_chest_log_fn)(void *ud, const char *source, uint32_t line,
                                bool error, const char *msg);

/* Parse text (not NUL-terminated). source names it in messages. Returns
 * NULL if there were errors (all reported, up to UK_CHEST_ERRORS_MAX) or
 * memory ran out. log may be NULL. */
uk_chest *uk_chest_parse(const char *text, size_t len, const char *source,
                         uk_chest_log_fn log, void *ud);
/* Read and parse a file (at most UK_CHEST_FILE_MAX bytes). NULL on any
 * failure, reported; errno is ENOENT if the file does not exist. */
uk_chest *uk_chest_parse_file(const char *path, uk_chest_log_fn log,
                              void *ud);
void      uk_chest_free(uk_chest *c);

/* The menus. Each item's id (1..) names its action. Pointers stay valid
 * until uk_chest_free. */
const uk_menu         *uk_chest_top(const uk_chest *c);
const uk_chest_action *uk_chest_get_action(const uk_chest *c, uint32_t id);
uint32_t               uk_chest_menu_count(const uk_chest *c);
uint32_t               uk_chest_item_count(const uk_chest *c);
/* What the menus were read from: a path, or "(built-in)". */
const char            *uk_chest_source(const uk_chest *c);

/* Enable each f.checkexec item whose command's first word (past any
 * NAME=value words) is an executable file: the word itself if it has a
 * '/', else found on path (a PATH value; NULL or empty: not found). The
 * others are disabled. Returns how many are disabled. */
uint32_t uk_chest_check_exec(uk_chest *c, const char *path);

/* The default chestrc, built in (the installed default is a copy). */
extern const char   uk_chest_default_text[];
extern const size_t uk_chest_default_text_len;

/* The user's own chestrc: $XDG_CONFIG_HOME/ukiyoe/chestrc ($XDG_CONFIG_HOME
 * if absolute, else ~/.config). Returns buf, or NULL with no HOME either
 * or if it does not fit. */
char *uk_chest_user_path(char *buf, size_t cap);

/* Load the menus: path if given, else the user's chestrc, else
 * system_path (may be NULL), skipping files that do not exist; the
 * built-in default last. A file that fails is reported; then previous is
 * kept if given, else the next one is tried. Returns the menus loaded
 * (previous is freed if replaced), never NULL unless memory ran out.
 * f.checkexec items are checked against $PATH. */
uk_chest *uk_chest_load(const char *path, const char *system_path,
                        uk_chest *previous, uk_chest_log_fn log, void *ud);

#endif /* UKIYOE_UK_CHESTRC_H */
