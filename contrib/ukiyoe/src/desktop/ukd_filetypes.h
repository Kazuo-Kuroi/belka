/* SPDX-License-Identifier: MIT */
/*
 * ukd_filetypes.h - file types for the desktop: what a file is called,
 * its icon and the command that opens it, read from `filetypes` files.
 *
 *     Type Text
 *     {
 *         Label  "Text"
 *         Icon   text
 *         Name   "*.txt" "*.md" "README*"
 *         Open   "ukiyoe-demo %f"
 *     }
 *
 * A file's type is the first Type whose Kind and Name both match it.
 *   - Kind: file (a regular file, executable or not; the default),
 *     program (an executable regular file), folder, special (devices,
 *     pipes, sockets, broken links) or any.
 *   - Name: patterns for the file's name (not its folder), any of which
 *     may match; none means every name. '*' is any run of characters, '?'
 *     one, [abc], [a-z] and [!abc] sets; '\' makes the next character
 *     plain. Letters match either case: "*.jpg" matches "PHOTO.JPG".
 *   - Label: what the file manager calls it (default: the type's name).
 *   - Icon: one of the built-in icons (ukd_icons.h; default document).
 *   - Open: a command for /bin/sh -c. %f is the file's path, quoted for
 *     the shell; %% is a '%'. Without %f the path is added at the end. No
 *     Open (or "") means files of this type cannot be opened.
 *
 * Values are quoted strings or bare words; in quoted strings \" is a
 * quote and \\ a backslash. '#' starts a comment outside quotes, and a
 * '\' at the end of a line joins the next one. Errors (with line numbers)
 * refuse the whole file; warnings (an unknown icon) do not.
 *
 * Several files can be read into one set: their types are tried in the
 * order read, so the user's own file comes first and the default's types
 * catch the rest. Pure code but for the loaders and ukd_file_kind_of.
 */
#ifndef UKIYOE_UKD_FILETYPES_H
#define UKIYOE_UKD_FILETYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UKD_FT_FILE_MAX     (1u << 20)  /* bytes */
#define UKD_FT_LINE_MAX     8192        /* bytes, joined lines included */
#define UKD_FT_TYPES_MAX    512         /* in a set */
#define UKD_FT_NAMES_MAX    64          /* patterns in a type */
#define UKD_FT_VALUE_MAX    4096        /* bytes in a value */
#define UKD_FT_ERRORS_MAX   20          /* reported before giving up */

/* What a file is, as far as types care. */
typedef enum ukd_kind {
    UKD_KIND_FILE,      /* rule: any regular file; a file: not executable */
    UKD_KIND_PROGRAM,   /* an executable regular file */
    UKD_KIND_FOLDER,
    UKD_KIND_SPECIAL,   /* anything else, or a link to nothing */
    UKD_KIND_ANY        /* rules only */
} ukd_kind;

typedef struct ukd_type {
    const char *name;    /* from the file */
    const char *label;
    const char *icon;    /* a built-in icon's name */
    const char *open;    /* the command, or NULL */
    ukd_kind    kind;
    const char *source;  /* where it was read: a path or "(built-in)" */
    uint32_t    line;    /* 0 for the fallbacks */
} ukd_type;

typedef struct ukd_filetypes ukd_filetypes;

/* Problems found while reading. line 0: the file as a whole. */
typedef void (*ukd_log_fn)(void *ud, const char *source, uint32_t line,
                           bool error, const char *msg);

ukd_filetypes *ukd_filetypes_new(void);
void           ukd_filetypes_free(ukd_filetypes *ft);

/* Read text (not NUL-terminated) and add its types after those already
 * in ft. source names it in messages. Returns false, adding nothing, if
 * there were errors (all reported, up to UKD_FT_ERRORS_MAX) or memory
 * ran out. log may be NULL. */
bool ukd_filetypes_parse(ukd_filetypes *ft, const char *text, size_t len,
                         const char *source, ukd_log_fn log, void *ud);
/* The same from a file (at most UKD_FT_FILE_MAX bytes). False on any
 * failure, reported; errno is ENOENT if the file does not exist. */
bool ukd_filetypes_parse_file(ukd_filetypes *ft, const char *path,
                              ukd_log_fn log, void *ud);

uint32_t        ukd_filetypes_count(const ukd_filetypes *ft);
const ukd_type *ukd_filetypes_get(const ukd_filetypes *ft, uint32_t i);

/* The type of a file called name (a name, not a path) of the given kind
 * (not UKD_KIND_ANY). Never NULL: when no type matches, a built-in
 * "Folder", "Special file" or "Document" with no Open. */
const ukd_type *ukd_filetypes_match(const ukd_filetypes *ft,
                                    const char *name, ukd_kind kind);

/* Whether name matches a pattern, as Name does. */
bool ukd_glob(const char *pattern, const char *name);

/* The kind of the file at path, following links; *link (may be NULL) is
 * set if path itself is a symbolic link. */
ukd_kind ukd_file_kind_of(const char *path, bool *link);

/* The command that opens path with type t: malloc'd, or NULL if t has
 * no Open or memory ran out. */
char *ukd_open_command(const ukd_type *t, const char *path);

/* The default filetypes, built in (the installed default is a copy). */
extern const char   ukd_filetypes_default_text[];
extern const size_t ukd_filetypes_default_text_len;

/* $XDG_CONFIG_HOME/ukiyoe/NAME ($XDG_CONFIG_HOME if absolute, else
 * ~/.config). Returns buf, or NULL with no HOME either or if it does not
 * fit. */
char *ukd_config_path(const char *name, char *buf, size_t cap);

/* Load the types: path if given, else the user's filetypes; then
 * system_path (may be NULL) if it reads without errors, else the
 * built-in default. Files that do not exist are skipped quietly, others
 * that fail are reported and skipped. NULL only if memory ran out. */
ukd_filetypes *ukd_filetypes_load(const char *path, const char *system_path,
                                  ukd_log_fn log, void *ud);

#endif /* UKIYOE_UKD_FILETYPES_H */
