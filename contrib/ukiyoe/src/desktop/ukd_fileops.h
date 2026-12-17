/* SPDX-License-Identifier: MIT */
/*
 * ukd_fileops.h - the file manager's operations: copying, moving,
 * deleting, the freedesktop Trash, and file:// URIs for the clipboard.
 *
 * An operation is a job run in steps (ukd_job_step) so a program with an
 * event loop can show progress and cancel between them. Each step does
 * about `budget` bytes of work. A job first measures what it will do
 * (for the progress), then works through a stack of tasks.
 *
 * When an item's destination already exists the job stops in
 * UKD_JOB_CLASH until ukd_job_resolve says what to do: replace it (the
 * existing item is deleted first), skip the item, or keep both (the new
 * one takes a name like "notes copy.txt"). Clashes are about the items
 * named, not what is inside folders: a folder is copied whole or not.
 * Copying an item onto itself keeps both; moving it onto itself does
 * nothing.
 *
 * Errors do not stop a job: they are collected and the item is left as
 * it was. A move between file systems copies and then deletes the
 * original, only if all of it was copied. Cancelling removes the file
 * being copied; what was finished stays.
 *
 * The Trash is the freedesktop.org one in the home folder
 * ($XDG_DATA_HOME/Trash: files/ and info/NAME.trashinfo), so other
 * desktops see the same Trash. Only items on its file system can go
 * there; ukd_trash_check says which.
 *
 * Nothing newer than POSIX.1-2001 is used.
 */
#ifndef UKIYOE_UKD_FILEOPS_H
#define UKIYOE_UKD_FILEOPS_H

#include <stdbool.h>
#include <stddef.h>

typedef enum ukd_op {
    UKD_OP_COPY,     /* paths into dest */
    UKD_OP_MOVE,     /* paths into dest */
    UKD_OP_DELETE,   /* paths, for good */
    UKD_OP_TRASH,    /* paths to the Trash */
    UKD_OP_RESTORE   /* names in the Trash back where they were */
} ukd_op;

typedef enum ukd_job_state {
    UKD_JOB_RUNNING,  /* call ukd_job_step again */
    UKD_JOB_CLASH,    /* call ukd_job_resolve */
    UKD_JOB_DONE      /* finished or cancelled */
} ukd_job_state;

typedef enum ukd_clash {
    UKD_CLASH_ASK,
    UKD_CLASH_REPLACE,
    UKD_CLASH_SKIP,
    UKD_CLASH_KEEP_BOTH
} ukd_clash;

typedef struct ukd_job ukd_job;

/* paths: absolute. dest: the folder for COPY and MOVE (else NULL).
 * trash: the Trash folder for TRASH and RESTORE. NULL without memory or
 * on bad arguments. */
ukd_job      *ukd_job_new(ukd_op op, const char *const *paths, size_t n,
                          const char *dest, const char *trash);
void          ukd_job_free(ukd_job *j);
ukd_op        ukd_job_op(const ukd_job *j);
/* What to do with every clash (default: ask). */
void          ukd_job_set_clash(ukd_job *j, ukd_clash how);
ukd_job_state ukd_job_step(ukd_job *j, size_t budget);
/* During UKD_JOB_CLASH: the item and what is in its way. */
const char   *ukd_job_clash_source(const ukd_job *j);
const char   *ukd_job_clash_target(const ukd_job *j);
/* how: REPLACE, SKIP or KEEP_BOTH; for_all: for later clashes too. */
void          ukd_job_resolve(ukd_job *j, ukd_clash how, bool for_all);
void          ukd_job_cancel(ukd_job *j);
bool          ukd_job_cancelled(const ukd_job *j);
/* 0..1, and the path being worked on ("" when none). */
double        ukd_job_progress(const ukd_job *j);
const char   *ukd_job_current(const ukd_job *j);
/* Per path given: where it ended up (NULL: it did not). For DELETE,
 * the path itself once deleted; for TRASH, its name in the Trash. */
size_t        ukd_job_count(const ukd_job *j);
const char   *ukd_job_result(const ukd_job *j, size_t i);
/* "path: reason" for each failure (at most 100 kept; the count is all). */
size_t        ukd_job_error_count(const ukd_job *j);
const char   *ukd_job_error(const ukd_job *j, size_t i);

/* A free name for a copy of `name` in folder: "notes copy.txt", then
 * "notes copy 2.txt"... (folders: "Sub copy"). The full path, malloc'd. */
char *ukd_copy_name(const char *folder, const char *name, bool is_folder);

/* ---- URIs ------------------------------------------------------------------------ */

/* "file:///a%20b" for "/a b": bytes other than letters, digits and
 * -._~/ are escaped. malloc'd. */
char  *ukd_path_to_uri(const char *path);
/* The path of a file:// URI (host empty or localhost), or NULL. */
char  *ukd_uri_to_path(const char *uri);
/* The paths in clipboard text: lines of file:// URIs or absolute paths
 * (text/uri-list; '#' lines and others are ignored). *n: how many;
 * NULL when none. Free with ukd_paths_free. */
char **ukd_uri_list_parse(const char *text, size_t *n);
void   ukd_paths_free(char **paths, size_t n);

/* ---- The Trash ---------------------------------------------------------------- */

/* $XDG_DATA_HOME/Trash ($HOME/.local/share/Trash when that is unset or
 * relative). NULL if there is no home folder or it does not fit. */
char *ukd_trash_dir(char *buf, size_t cap);
/* Make the Trash's files/ and info/ folders if they are missing. */
bool  ukd_trash_ensure(const char *trash);
/* 0 if path can go to the Trash; EXDEV if it is on another file system;
 * EINVAL if it is the Trash or holds it; else why it cannot be seen. */
int   ukd_trash_check(const char *trash, const char *path);

typedef struct ukd_trash_item {
    char *name;   /* in files/ */
    char *path;   /* where it was; NULL if not known */
    char *date;   /* "YYYY-MM-DD hh:mm", or NULL */
} ukd_trash_item;

/* The items in files/ (sorted by name). NULL with *n 0 when empty or
 * missing. */
ukd_trash_item *ukd_trash_list(const char *trash, size_t *n);
void            ukd_trash_list_free(ukd_trash_item *items, size_t n);

#endif /* UKIYOE_UKD_FILEOPS_H */
