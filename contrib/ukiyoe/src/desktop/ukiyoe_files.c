/* SPDX-License-Identifier: MIT */
/*
 * ukiyoe-files - the file manager: browse folders, open files by type.
 *
 *   ukiyoe-files [--display NAME] [--filetypes PATH] [FOLDER...]
 *   ukiyoe-files [--display NAME] --trash
 *   ukiyoe-files [--display NAME] --selftest FOLDER
 *
 * One window per folder, browser-style: opening a folder moves the
 * window there, Back and Up return, the path field goes anywhere (with
 * ~ for the home folder), and Open in New Window keeps both. Each
 * window shows its folder as icons (IRIX fm-like) or as a list (name,
 * size, modified, type; sorted from the header), chosen from View;
 * names starting with '.' show only with View > Show Hidden Files.
 * Files open with their type's command from the filetypes files, as
 * ukiyoe-open does. A window notices changes made by other programs by
 * checking its folder's modification time every two seconds.
 *
 * Files are managed from the Edit menu: Cut, Copy and Paste (the
 * clipboard holds file:// URIs, one per line, so they paste as text
 * elsewhere), Duplicate, Rename (F2, in place in the icon view), New
 * Folder, Move to Trash (Delete) and Delete Permanently. Long operations
 * run in steps with a progress window that can cancel; a name already
 * taken asks Replace, Skip or Keep Both. The Trash window (Go > Trash,
 * or --trash) restores items and empties the Trash, the freedesktop.org
 * one that other desktops share. Items on another file system than the
 * Trash cannot go there: they are deleted permanently after a question.
 *
 * With no FOLDER the home folder opens. A FOLDER that is a file opens
 * its folder with the file selected. The program ends when its last
 * window closes.
 *
 * --selftest opens FOLDER, checks the listing against the folder and
 * both views, and exits (used by the test suite).
 *
 * Defining FILES_NO_MAIN leaves out main() so a test can include this
 * file and drive the file manager offline.
 */
/* Nothing newer than POSIX.1-2001 is used. */
#define _POSIX_C_SOURCE 200112L

#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "uk_spawn.h"
#include "uk_utf8.h"
#include "ukd_fileops.h"
#include "ukd_filetypes.h"
#include "ukd_icons.h"
#include "ukiyoe/lkw.h"

#ifndef UKIYOE_INSTALLED_FILETYPES
#define UKIYOE_INSTALLED_FILETYPES NULL
#endif

#define HISTORY_MAX   64      /* Back steps kept per window */
#define CHECK_MS      2000    /* how often a window checks its folder */
#define RACY_S        2       /* a folder changed this recently is read again */
#define TICK_MS       10      /* operations run every TICK_MS... */
#define TICK_STEPS    16      /* ...this many steps of... */
#define STEP_BYTES    262144  /* ...this many bytes */
#define PROGRESS_MS   500     /* an operation this long shows its progress */

#define KEY(c) (LK_KEY_A + ((c) - 'a'))

enum {
    CMD_NEW_WINDOW = 1,
    CMD_OPEN,
    CMD_OPEN_NEW,
    CMD_CLOSE,
    CMD_QUIT,
    CMD_SELECT_ALL,
    CMD_ICONS,
    CMD_LIST,
    CMD_HIDDEN,
    CMD_REFRESH,
    CMD_BACK,
    CMD_UP,
    CMD_HOME,
    CMD_LOCATION,
    CMD_NEW_FOLDER,
    CMD_CUT,
    CMD_COPY,
    CMD_PASTE,
    CMD_DUPLICATE,
    CMD_RENAME,
    CMD_TRASH,
    CMD_DELETE,
    CMD_GO_TRASH,
    CMD_RESTORE,
    CMD_EMPTY
};

/* Table columns */
enum { COL_NAME, COL_SIZE, COL_MODIFIED, COL_TYPE, NCOLS };

typedef struct entry {
    char           *name;   /* as the file system has it */
    char           *label;  /* the name made fit to show */
    ukd_kind        kind;
    bool            link;
    const ukd_type *type;
    int64_t         size;
    time_t          mtime;
    char           *orig;    /* in the Trash: where it was, shown */
    char           *deleted; /* ...and when */
} entry;

/* What a folder looked like when read, to notice changes. */
typedef struct stamp {
    time_t mtime, ctime, read_at;
    dev_t  dev;
    ino_t  ino;
    nlink_t nlink;
    off_t  size;
} stamp;

typedef struct files files;
typedef struct op op;

typedef struct fwin {
    files       *fs;
    struct fwin *next;
    lkw_window  *win;
    lkw_widget  *back, *up, *field, *status;
    lkw_widget  *icons_sv, *icons, *table_sv, *table;
    lk_menus    *menus;
    int          item_menu, space_menu; /* pop-up menus */
    char        *path;                  /* absolute, normalized */
    char        *history[HISTORY_MAX];  /* for Back, oldest first */
    int          nhistory;
    entry       *ents;
    int          nents, nhidden;
    int         *vis;                   /* icon index -> entry index */
    int          nvis;
    bool         list_view, show_hidden;
    stamp        st;
    lkw_timer    timer;
    unsigned     reloads;               /* changes picked up, for tests */
    int          last_popup;            /* for tests */
    bool         trash;                 /* the Trash window */
    lkw_widget  *bar, *restore, *empty, *picture;
    lkw_timer    soon;                  /* a reload asked for */
    char        *select_after;          /* ...selecting this name */
} fwin;

struct files {
    lkw_app       *app;
    const char    *display;
    ukd_filetypes *ft;
    lkw_image     *img[UKD_ICON_COUNT][2][2]; /* [icon][32 px][link] */
    fwin          *wins;
    /* How a command is run: uk_spawn_detached, or a test's hook. */
    int          (*run)(files *fs, const char *cmd);
    lkw_window    *dialog;     /* the last dialog opened */
    char           message[4096]; /* ...and its text, for tests */
    char           trash[1024];   /* the Trash ("" if none) */
    char           trash_files[1040];
    char          *cut;        /* the clipboard text of the last Cut */
    op            *op;         /* the operation running */
    /* A question pending before an operation (Move to Trash). */
    char         **ask_near, **ask_far;
    size_t         nask_near, nask_far;
    fwin          *ask_from;
};

/* ---- Small helpers --------------------------------------------------------- */

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d)
        memcpy(d, s, n);
    return d;
}

/* a + b + c, malloc'd. */
static char *concat3(const char *a, const char *b, const char *c)
{
    size_t na = strlen(a), nb = strlen(b), nc = strlen(c);
    char *s = malloc(na + nb + nc + 1);
    if (s) {
        memcpy(s, a, na);
        memcpy(s + na, b, nb);
        memcpy(s + na + nb, c, nc + 1);
    }
    return s;
}

static char *child_path(const char *folder, const char *name)
{
    return concat3(folder, strcmp(folder, "/") ? "/" : "", name);
}

/* A file name made fit to show: invalid UTF-8 and control characters
 * become U+FFFD. */
static char *display_name(const char *s)
{
    size_t n = strlen(s);
    char *d = malloc(n * 3 + 1), *o = d;
    if (!d)
        return NULL;
    static const char rep[] = "\xEF\xBF\xBD";
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        bool ok;
        if (c < 0x80)
            ok = c >= 0x20 && c != 0x7F;
        else
            ok = i + len <= n && uk_utf8_valid((const uint8_t *)s + i, len) &&
                 !(c == 0xC2 && (unsigned char)s[i + 1] < 0xA0); /* C1 */
        if (ok) {
            memcpy(o, s + i, len);
            o += len;
            i += len;
        } else {
            memcpy(o, rep, 3);
            o += 3;
            i++;
        }
    }
    *o = '\0';
    return d;
}

/* The path with "." and ".." resolved and no doubled or trailing '/'
 * (lexically: Up from a link to a folder goes to the link's folder).
 * `in` may be absolute, start with ~ (the home folder), or be relative
 * to `base`. malloc'd. */
static char *resolve(const char *base, const char *in)
{
    const char *home = getenv("HOME");
    char *raw;
    if (in[0] == '~' && (in[1] == '\0' || in[1] == '/') && home && *home)
        raw = concat3(home, "/", in + 1);
    else if (in[0] == '/' || !base)
        raw = xstrdup(in);
    else
        raw = concat3(base, "/", in);
    if (!raw)
        return NULL;
    size_t cap = strlen(raw) + 2;
    char *out = malloc(cap);
    if (!out) {
        free(raw);
        return NULL;
    }
    size_t n = 0;
    out[n++] = '/';
    for (char *p = raw; *p;) {
        while (*p == '/')
            p++;
        char *e = p;
        while (*e && *e != '/')
            e++;
        size_t len = (size_t)(e - p);
        if (len == 0 || (len == 1 && p[0] == '.')) {
            /* nothing */
        } else if (len == 2 && p[0] == '.' && p[1] == '.') {
            while (n > 1 && out[n - 1] != '/')
                n--;
            if (n > 1)
                n--; /* the '/' before it */
        } else {
            if (n > 1)
                out[n++] = '/';
            memcpy(out + n, p, len);
            n += len;
        }
        p = e;
    }
    out[n] = '\0';
    free(raw);
    return out;
}

/* The path as shown: the home folder as ~. malloc'd, displayable. */
static char *shown_path(const char *path)
{
    const char *home = getenv("HOME");
    char *h = home && home[0] == '/' ? resolve(NULL, home) : NULL;
    char *s;
    size_t hn = h ? strlen(h) : 0;
    if (h && hn > 1 && !strncmp(path, h, hn) &&
        (path[hn] == '\0' || path[hn] == '/'))
        s = concat3("~", path + hn, "");
    else
        s = xstrdup(path);
    free(h);
    char *d = s ? display_name(s) : NULL;
    free(s);
    return d;
}

static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s && s[1] ? s + 1 : path;
}

/* Names in order as people expect: letters ignoring case, runs of
 * digits by value ("file2" before "file10"); bytes break ties. */
static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static bool digit(int c) { return c >= '0' && c <= '9'; }

static int name_cmp(const char *a, const char *b)
{
    const unsigned char *p = (const unsigned char *)a;
    const unsigned char *q = (const unsigned char *)b;
    while (*p && *q) {
        if (digit(*p) && digit(*q)) {
            while (*p == '0' && digit(p[1]))
                p++;
            while (*q == '0' && digit(q[1]))
                q++;
            size_t np = 0, nq = 0;
            while (digit(p[np]))
                np++;
            while (digit(q[nq]))
                nq++;
            if (np != nq)
                return np < nq ? -1 : 1;
            int c = memcmp(p, q, np);
            if (c)
                return c;
            p += np;
            q += nq;
            continue;
        }
        int c = lower(*p) - lower(*q);
        if (c)
            return c;
        p++;
        q++;
    }
    if (*p || *q)
        return *p ? 1 : -1;
    return strcmp(a, b);
}

static int entry_cmp(const void *x, const void *y)
{
    const entry *a = x, *b = y;
    bool fa = a->kind == UKD_KIND_FOLDER, fb = b->kind == UKD_KIND_FOLDER;
    if (fa != fb)
        return fa ? -1 : 1;
    return name_cmp(a->name, b->name);
}

static void size_text(int64_t n, char *buf, size_t cap)
{
    static const char *const units[] = { "KB", "MB", "GB", "TB", "PB" };
    if (n < 1024) {
        snprintf(buf, cap, n == 1 ? "%lld byte" : "%lld bytes", (long long)n);
        return;
    }
    double v = (double)n / 1024;
    int u = 0;
    while (v >= 1024 && u < 4) {
        v /= 1024;
        u++;
    }
    if (v < 10)
        snprintf(buf, cap, "%.1f %s", v, units[u]);
    else
        snprintf(buf, cap, "%.0f %s", v, units[u]);
}

static void date_text(time_t t, char *buf, size_t cap)
{
    struct tm tm;
    if (!localtime_r(&t, &tm) || !strftime(buf, cap, "%Y-%m-%d %H:%M", &tm))
        snprintf(buf, cap, "?");
}

/* ---- Reading folders --------------------------------------------------------- */

static void free_entries(entry *e, int n)
{
    for (int i = 0; i < n; i++) {
        free(e[i].name);
        free(e[i].label);
        free(e[i].orig);
        free(e[i].deleted);
    }
    free(e);
}

static void take_stamp(stamp *s, const struct stat *st)
{
    s->mtime = st->st_mtime;
    s->ctime = st->st_ctime;
    s->dev = st->st_dev;
    s->ino = st->st_ino;
    s->nlink = st->st_nlink;
    s->size = st->st_size;
    s->read_at = time(NULL);
}


static int trash_item_cmp(const void *key, const void *item)
{
    return strcmp(key, ((const ukd_trash_item *)item)->name);
}

/* Where the Trash's items came from, and when. */
static void annotate_trash(files *fs, entry *ents, int n)
{
    size_t count;
    ukd_trash_item *items = ukd_trash_list(fs->trash, &count);
    for (int i = 0; i < n; i++) {
        ukd_trash_item *it = items ? bsearch(ents[i].name, items, count,
                                             sizeof *items, trash_item_cmp)
                                   : NULL;
        if (it && it->path) {
            char *slash = strrchr(it->path, '/');
            if (slash) {
                *slash = '\0';
                ents[i].orig = shown_path(slash == it->path ? "/" : it->path);
            }
        }
        if (it && it->date)
            ents[i].deleted = xstrdup(it->date);
    }
    ukd_trash_list_free(items, count);
}

/* Read a folder, sorted (folders first). False with errno set. */
static bool read_folder(files *fs, const char *path, entry **out, int *nout,
                        stamp *sp)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return false;
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return false;
    }
    DIR *dir = opendir(path);
    if (!dir)
        return false;
    take_stamp(sp, &st);
    entry *ents = NULL;
    int n = 0, cap = 0, err = 0;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) {
            err = errno;
            break;
        }
        const char *name = de->d_name;
        if (!strcmp(name, ".") || !strcmp(name, ".."))
            continue;
        if (n == cap) {
            int nc = cap ? cap * 2 : 64;
            entry *ne = nc > cap ? realloc(ents, (size_t)nc * sizeof *ne)
                                 : NULL;
            if (!ne) {
                err = ENOMEM;
                break;
            }
            ents = ne;
            cap = nc;
        }
        entry *e = &ents[n];
        memset(e, 0, sizeof *e);
        e->name = xstrdup(name);
        e->label = display_name(name);
        char *full = child_path(path, name);
        if (!e->name || !e->label || !full) {
            free(e->name);
            free(e->label);
            free(full);
            err = ENOMEM;
            break;
        }
        struct stat fst;
        e->link = lstat(full, &fst) == 0 && S_ISLNK(fst.st_mode);
        bool found = stat(full, &fst) == 0 || lstat(full, &fst) == 0;
        free(full);
        if (!found) {
            /* Gone since readdir. */
            free(e->name);
            free(e->label);
            continue;
        }
        if (S_ISDIR(fst.st_mode))
            e->kind = UKD_KIND_FOLDER;
        else if (S_ISREG(fst.st_mode))
            e->kind = fst.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)
                          ? UKD_KIND_PROGRAM : UKD_KIND_FILE;
        else
            e->kind = UKD_KIND_SPECIAL; /* also a link to nothing */
        e->size = (int64_t)fst.st_size;
        e->mtime = fst.st_mtime;
        e->type = ukd_filetypes_match(fs->ft, name, e->kind);
        n++;
    }
    closedir(dir);
    if (err) {
        free_entries(ents, n);
        errno = err;
        return false;
    }
    if (n)
        qsort(ents, (size_t)n, sizeof *ents, entry_cmp);
    if (fs->trash[0] && !strcmp(path, fs->trash_files))
        annotate_trash(fs, ents, n);
    *out = ents;
    *nout = n;
    return true;
}

static bool same_entries(const entry *a, int na, const entry *b, int nb)
{
    if (na != nb)
        return false;
    for (int i = 0; i < na; i++)
        if (strcmp(a[i].name, b[i].name) || a[i].kind != b[i].kind ||
            a[i].link != b[i].link || a[i].size != b[i].size ||
            a[i].mtime != b[i].mtime || a[i].type != b[i].type ||
            !a[i].orig != !b[i].orig || (a[i].orig && strcmp(a[i].orig, b[i].orig)))
            return false;
    return true;
}

static bool is_hidden(const entry *e) { return e->name[0] == '.'; }

/* ---- Icons ---------------------------------------------------------------------- */

static lkw_image *icon_for(files *fs, const entry *e, bool big)
{
    int i = ukd_icon_find(e->type->icon);
    if (i < 0)
        i = UKD_ICON_DOCUMENT;
    lkw_image **slot = &fs->img[i][big][e->link];
    if (!*slot) {
        int size = big ? 32 : 16;
        uint32_t px[32 * 32];
        uint8_t mask[32 * 4];
        if (ukd_icon_paint((ukd_icon)i, size, e->link, px, mask))
            *slot = lkw_image_new(fs->app, size, size, px, mask);
    }
    return *slot;
}

static lkw_image *icon_image(files *fs, ukd_icon i, bool big)
{
    lkw_image **slot = &fs->img[i][big][0];
    if (!*slot) {
        int size = big ? 32 : 16;
        uint32_t px[32 * 32];
        uint8_t mask[32 * 4];
        if (ukd_icon_paint(i, size, false, px, mask))
            *slot = lkw_image_new(fs->app, size, size, px, mask);
    }
    return *slot;
}

/* The Trash window's can: full or empty, as the Trash is. */
typedef struct picture {
    lkw_widget   base;
    const struct fwin *w;
} picture;

static void picture_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    (void)w;
    *mn = *nat = (lkw_size){ 32, 32 };
}

static void picture_draw(lkw_widget *wd, lkw_painter *p);

static const lkw_class picture_class = {
    "files-picture", sizeof(picture), NULL, picture_measure, NULL,
    picture_draw, NULL, NULL,
};

/* ---- Messages --------------------------------------------------------------------- */

static void box_done(lkw_window *box, uint32_t button, void *ud)
{
    (void)button;
    files *fs = ud;
    if (fs->dialog == box)
        fs->dialog = NULL;
}

static void tell(fwin *w, lkw_msg_kind kind, const char *title,
                 const char *text)
{
    files *fs = w->fs;
    snprintf(fs->message, sizeof fs->message, "%s", text);
    fs->dialog = lkw_message_box(w->win, kind, title, text, 0, box_done, fs);
}

/* ---- The window's state shown ------------------------------------------------------- */

static lkw_widget *view_of(const fwin *w)
{
    return w->list_view ? w->table : w->icons;
}

/* The selected entries' indexes, in the view's order. Returns the count;
 * *out is malloc'd (NULL when none). */
static int selected(const fwin *w, int **out)
{
    *out = NULL;
    int n = 0;
    if (w->list_view) {
        int rows = lkw_table_count(w->table);
        for (int r = 0; r < rows; r++)
            n += lkw_table_is_selected(w->table, r);
        if (!n || !(*out = malloc((size_t)n * sizeof **out)))
            return 0;
        n = 0;
        for (int r = 0; r < rows; r++)
            if (lkw_table_is_selected(w->table, r))
                (*out)[n++] = (int)lkw_table_tag(w->table, r);
    } else {
        for (int i = 0; i < w->nvis; i++)
            n += lkw_icon_view_is_selected(w->icons, i);
        if (!n || !(*out = malloc((size_t)n * sizeof **out)))
            return 0;
        n = 0;
        for (int i = 0; i < w->nvis; i++)
            if (lkw_icon_view_is_selected(w->icons, i))
                (*out)[n++] = w->vis[i];
    }
    return n;
}

/* Select these entries in the current view (others are deselected). */
static void select_entries(fwin *w, const int *idx, int n)
{
    if (w->list_view) {
        lkw_table_select(w->table, -1, false);
        int rows = lkw_table_count(w->table);
        int *row_of = calloc((size_t)(w->nents ? w->nents : 1), sizeof *row_of);
        if (!row_of)
            return;
        for (int r = 0; r < rows; r++)
            row_of[lkw_table_tag(w->table, r)] = r + 1;
        int first = -1;
        for (int i = 0; i < n; i++)
            if (idx[i] >= 0 && idx[i] < w->nents && row_of[idx[i]]) {
                int r = row_of[idx[i]] - 1;
                lkw_table_select(w->table, r, true);
                if (first < 0 || r < first)
                    first = r;
            }
        if (first >= 0)
            lkw_widget_scroll_into_view(w->table,
                                        lkw_table_row_rect(w->table, first));
        free(row_of);
    } else {
        lkw_icon_view_select(w->icons, -1, false);
        int *pos = calloc((size_t)(w->nents ? w->nents : 1), sizeof *pos);
        if (!pos)
            return;
        for (int i = 0; i < w->nvis; i++)
            pos[w->vis[i]] = i + 1;
        int first = -1;
        for (int i = 0; i < n; i++)
            if (idx[i] >= 0 && idx[i] < w->nents && pos[idx[i]]) {
                int v = pos[idx[i]] - 1;
                lkw_icon_view_select(w->icons, v, true);
                if (first < 0 || v < first)
                    first = v;
            }
        if (first >= 0)
            lkw_widget_scroll_into_view(w->icons,
                                        lkw_icon_view_item_rect(w->icons,
                                                                first));
        free(pos);
    }
}

static int find_entry(const fwin *w, const char *name)
{
    for (int i = 0; i < w->nents; i++)
        if (!strcmp(w->ents[i].name, name))
            return i;
    return -1;
}

static void update_status(fwin *w)
{
    int *sel;
    int nsel = selected(w, &sel);
    free(sel);
    int shown = w->show_hidden ? w->nents : w->nents - w->nhidden;
    char buf[128];
    if (nsel)
        snprintf(buf, sizeof buf, "%d of %d selected", nsel, shown);
    else if (!w->show_hidden && w->nhidden)
        snprintf(buf, sizeof buf, "%d item%s (%d hidden)", shown,
                 shown == 1 ? "" : "s", w->nhidden);
    else if (w->trash && !shown)
        snprintf(buf, sizeof buf, "The Trash is empty");
    else
        snprintf(buf, sizeof buf, "%d item%s%s", shown, shown == 1 ? "" : "s",
                 w->trash ? " in the Trash" : "");
    lkw_label_set_text(w->status, buf);
}

static void set_flag(fwin *w, uint32_t id, uint32_t flag, bool on)
{
    lk_menus_set_flags(w->menus, id, on ? flag : 0, flag);
}

static void update_menus(fwin *w)
{
    int *sel;
    int nsel = selected(w, &sel);
    free(sel);
    bool top = !strcmp(w->path, "/");
    set_flag(w, CMD_OPEN, LK_MENU_DISABLED, !nsel);
    set_flag(w, CMD_OPEN_NEW, LK_MENU_DISABLED, !nsel);
    set_flag(w, CMD_BACK, LK_MENU_DISABLED, !w->nhistory);
    set_flag(w, CMD_UP, LK_MENU_DISABLED, top);
    set_flag(w, CMD_ICONS, LK_MENU_CHECKED, !w->list_view);
    set_flag(w, CMD_LIST, LK_MENU_CHECKED, w->list_view);
    set_flag(w, CMD_HIDDEN, LK_MENU_CHECKED, w->show_hidden);
    static const uint32_t need_sel[] = { CMD_CUT, CMD_COPY, CMD_DUPLICATE,
                                         CMD_TRASH, CMD_DELETE, CMD_RESTORE };
    for (size_t i = 0; i < sizeof need_sel / sizeof need_sel[0]; i++)
        set_flag(w, need_sel[i], LK_MENU_DISABLED, !nsel);
    set_flag(w, CMD_RENAME, LK_MENU_DISABLED, nsel != 1);
    set_flag(w, CMD_EMPTY, LK_MENU_DISABLED, !w->nents);
    lkw_window_set_menus(w->win, w->menus);
    if (w->trash) {
        lkw_widget_set_enabled(w->restore, nsel > 0);
        lkw_widget_set_enabled(w->empty, w->nents > 0);
        lkw_widget_redraw(w->picture);
    }
    lkw_widget_set_enabled(w->back, w->nhistory > 0);
    lkw_widget_set_enabled(w->up, !top);
}

/* The path field, title, status and menus, for the folder shown. */
static void show_place(fwin *w)
{
    char *shown = shown_path(w->path);
    char *title = w->trash ? xstrdup("Trash")
                           : display_name(base_name(w->path));
    if (shown)
        lkw_text_field_set(w->field, shown);
    if (title)
        lkw_window_set_title(w->win, title);
    free(shown);
    free(title);
    update_status(w);
    update_menus(w);
}

/* Put the entries in both views. */
static void fill(fwin *w)
{
    files *fs = w->fs;
    bool desc;
    int sort_col = lkw_table_sort_column(w->table, &desc);
    lkw_icon_view_clear(w->icons);
    lkw_table_clear(w->table);
    free(w->vis);
    w->vis = malloc((size_t)(w->nents ? w->nents : 1) * sizeof *w->vis);
    w->nvis = 0;
    w->nhidden = 0;
    if (!w->vis)
        return;
    for (int i = 0; i < w->nents; i++) {
        entry *e = &w->ents[i];
        if (is_hidden(e)) {
            w->nhidden++;
            if (!w->show_hidden)
                continue;
        }
        w->vis[w->nvis++] = i;
        lkw_icon_view_add(w->icons, e->label, icon_for(fs, e, true));
        char size[32] = "", date[32];
        if (e->kind != UKD_KIND_FOLDER)
            size_text(e->size, size, sizeof size);
        date_text(e->mtime, date, sizeof date);
        const char *cells[NCOLS] = { e->label, size, date, e->type->label };
        if (w->trash) {
            /* Where it was and when it was deleted, in their place. */
            cells[COL_SIZE] = e->orig ? e->orig : "";
            cells[COL_MODIFIED] = e->deleted ? e->deleted : "";
        }
        int r = lkw_table_add(w->table, cells, icon_for(fs, e, false));
        if (r < 0)
            continue;
        lkw_table_set_tag(w->table, r, i);
        if (w->trash)
            continue; /* sorted by text */
        if (e->kind != UKD_KIND_FOLDER)
            lkw_table_set_key(w->table, r, COL_SIZE, e->size);
        lkw_table_set_key(w->table, r, COL_MODIFIED, (int64_t)e->mtime);
    }
    if (sort_col >= 0)
        lkw_table_sort(w->table, sort_col, desc);
}

/* Show a new listing of the window's folder (path already set). */
static void install(fwin *w, entry *ents, int n)
{
    free_entries(w->ents, w->nents);
    w->ents = ents;
    w->nents = n;
    fill(w);
}

/* ---- Moving between folders ------------------------------------------------------ */

static void folder_error(fwin *w, const char *path, int err)
{
    char *shown = shown_path(path);
    char text[1024];
    snprintf(text, sizeof text, "Cannot open the folder \"%s\":\n%s.",
             shown ? shown : path, strerror(err));
    free(shown);
    tell(w, LKW_MSG_ERROR, "Files", text);
}

static void push_history(fwin *w, const char *path)
{
    char *p = xstrdup(path);
    if (!p)
        return;
    if (w->nhistory == HISTORY_MAX) {
        free(w->history[0]);
        memmove(w->history, w->history + 1,
                (HISTORY_MAX - 1) * sizeof *w->history);
        w->nhistory--;
    }
    w->history[w->nhistory++] = p;
}

/* Show folder `path` (absolute, normalized), selecting `select` if it is
 * there. push: remember the folder left, for Back. On failure the window
 * stays as it was and an error is shown. */
static bool show_folder(fwin *w, const char *path, bool push,
                        const char *select, bool quiet)
{
    entry *ents;
    int n;
    stamp st;
    char *p = xstrdup(path);
    if (!p || !read_folder(w->fs, path, &ents, &n, &st)) {
        if (!quiet)
            folder_error(w, path, p ? errno : ENOMEM);
        free(p);
        return false;
    }
    if (push && w->path && strcmp(w->path, path))
        push_history(w, w->path);
    free(w->path);
    w->path = p;
    w->st = st;
    install(w, ents, n);
    lkw_scrolled_scroll_to(w->icons_sv, 0, 0);
    lkw_scrolled_scroll_to(w->table_sv, 0, 0);
    int e = select ? find_entry(w, select) : -1;
    if (e >= 0)
        select_entries(w, &e, 1);
    show_place(w);
    return true;
}

static bool go(fwin *w, const char *path, bool push, const char *select)
{
    return show_folder(w, path, push, select, false);
}

static void go_up(fwin *w)
{
    if (!strcmp(w->path, "/"))
        return;
    char *child = xstrdup(base_name(w->path));
    char *up = resolve(w->path, "..");
    if (child && up)
        go(w, up, true, child);
    free(child);
    free(up);
}

static void go_back(fwin *w)
{
    while (w->nhistory) {
        char *p = w->history[--w->nhistory];
        /* Back out of a folder below: select the one we came out of. */
        size_t n = strlen(p);
        char *sel = NULL;
        if (!strncmp(w->path, p, n) && (w->path[n] == '/' || n == 1) &&
            w->path[n + (n > 1)]) {
            const char *c = w->path + n + (n > 1);
            const char *e = strchr(c, '/');
            size_t len = e ? (size_t)(e - c) : strlen(c);
            if ((sel = malloc(len + 1))) {
                memcpy(sel, c, len);
                sel[len] = '\0';
            }
        }
        bool ok = go(w, p, false, sel);
        free(sel);
        free(p);
        if (ok)
            break;
    }
    update_menus(w);
}

static void go_typed(lkw_widget *field, void *ud)
{
    fwin *w = ud;
    const char *text = lkw_text_field_get(field);
    char *p = *text ? resolve(w->path, text) : NULL;
    if (p && go(w, p, true, NULL))
        lkw_widget_focus(view_of(w));
    else {
        char *shown = shown_path(w->path);
        if (shown)
            lkw_text_field_set(field, shown);
        free(shown);
    }
    free(p);
}

/* ---- Noticing changes ------------------------------------------------------------- */

/* Read the folder again; show it if it changed, keeping the selection
 * and the scroll position. */
static void reload(fwin *w)
{
    entry *ents;
    int n;
    stamp st;
    if (!read_folder(w->fs, w->path, &ents, &n, &st))
        return; /* unreadable for now: keep what is shown */
    w->st = st;
    if (same_entries(w->ents, w->nents, ents, n)) {
        free_entries(ents, n);
        if (w->select_after) {
            int e = find_entry(w, w->select_after);
            free(w->select_after);
            w->select_after = NULL;
            if (e >= 0)
                select_entries(w, &e, 1);
            update_status(w);
            update_menus(w);
        }
        return;
    }
    int *sel;
    int nsel = selected(w, &sel);
    char **names = nsel ? calloc((size_t)nsel, sizeof *names) : NULL;
    for (int i = 0; names && i < nsel; i++)
        names[i] = w->ents[sel[i]].name; /* moved below, not copied */
    lkw_size io = lkw_scrolled_offset(w->icons_sv);
    lkw_size to = lkw_scrolled_offset(w->table_sv);
    entry *old = w->ents;
    int nold = w->nents;
    w->ents = ents;
    w->nents = n;
    fill(w);
    int k = 0;
    for (int i = 0; names && i < nsel; i++) {
        int e = find_entry(w, names[i]);
        if (e >= 0)
            sel[k++] = e;
    }
    if (w->select_after) {
        int e = find_entry(w, w->select_after);
        free(w->select_after);
        w->select_after = NULL;
        k = 0;
        if (e >= 0 && sel)
            sel[k++] = e;
        else if (e >= 0)
            select_entries(w, &e, 1);
    }
    if (k)
        select_entries(w, sel, k);
    free(names);
    free(sel);
    free_entries(old, nold);
    lkw_scrolled_scroll_to(w->icons_sv, io.w, io.h);
    lkw_scrolled_scroll_to(w->table_sv, to.w, to.h);
    w->reloads++;
    update_status(w);
    update_menus(w);
}

/* The folder is gone: show the nearest folder above it that is not. */
static void folder_gone(fwin *w)
{
    char *p = xstrdup(w->path);
    struct stat st;
    while (p && strcmp(p, "/")) {
        char *up = resolve(p, "..");
        free(p);
        p = up;
        if (p && stat(p, &st) == 0 && S_ISDIR(st.st_mode) &&
            show_folder(w, p, false, NULL, true)) {
            char *shown = shown_path(p);
            char buf[512];
            snprintf(buf, sizeof buf, "The folder was removed; this is %s",
                     shown ? shown : p);
            free(shown);
            lkw_label_set_text(w->status, buf);
            break;
        }
    }
    free(p);
}

static void check_folder(void *ud)
{
    fwin *w = ud;
    struct stat st;
    if (w->trash && stat(w->path, &st) != 0) {
        /* Someone removed the Trash: make it again, empty. */
        if (ukd_trash_ensure(w->fs->trash))
            reload(w);
        return;
    }
    if (stat(w->path, &st) != 0) {
        if (errno == ENOENT || errno == ENOTDIR)
            folder_gone(w);
        return; /* else (no permission, say) keep what is shown */
    }
    if (!S_ISDIR(st.st_mode)) {
        folder_gone(w);
        return;
    }
    const stamp *s = &w->st;
    /* A change in the same second as the last read leaves the time as it
     * was, so a folder changed that recently is read again regardless. */
    bool racy = s->read_at - s->mtime <= RACY_S;
    if (racy || st.st_mtime != s->mtime || st.st_ctime != s->ctime ||
        st.st_ino != s->ino || st.st_dev != s->dev ||
        st.st_nlink != s->nlink || st.st_size != s->size)
        reload(w);
}

/* ---- Opening ------------------------------------------------------------------------ */

static fwin *fwin_new(files *fs, const char *path, const fwin *like,
                      const char *select);
static fwin *trash_window(files *fs, const fwin *like);

static int run_detached(files *fs, const char *cmd)
{
    return uk_spawn_detached(cmd, fs->display);
}

/* Open the selection. Folders: a single one moves this window there,
 * otherwise (or with new_window) each opens in a new window. Files run
 * their type's command. */
static void open_selection(fwin *w, bool new_window)
{
    if (w->trash) {
        lkw_label_set_text(w->status, "Restore an item to open it");
        return;
    }
    int *sel;
    int n = selected(w, &sel);
    if (!n)
        return;
    files *fs = w->fs;
    char *here = xstrdup(w->path);
    char none[1024] = "", failed[1024] = "";
    int nnone = 0, nfailed = 0, err = 0;
    for (int i = 0; i < n && here; i++) {
        /* w->ents may change below (moving to a folder), so copy first. */
        const entry *e = &w->ents[sel[i]];
        char *full = child_path(here, e->name);
        if (!full)
            break;
        if (e->kind == UKD_KIND_FOLDER) {
            if (n == 1 && !new_window) {
                go(w, full, true, NULL);
                free(full);
                break;
            }
            fwin_new(fs, full, w, NULL);
        } else {
            char *cmd = ukd_open_command(e->type, full);
            if (!cmd) {
                if (!nnone++)
                    snprintf(none, sizeof none, "\"%s\" (%s)", e->label,
                             e->type->label);
            } else if (fs->run(fs, cmd) != 0) {
                err = errno;
                if (!nfailed++)
                    snprintf(failed, sizeof failed, "\"%s\"", e->label);
            }
            free(cmd);
        }
        free(full);
    }
    free(here);
    free(sel);
    char text[2600];
    if (nfailed) {
        snprintf(text, sizeof text, "Cannot open %s%s:\n%s.", failed,
                 nfailed > 1 ? " and others" : "", strerror(err));
        tell(w, LKW_MSG_ERROR, "Files", text);
    } else if (nnone) {
        snprintf(text, sizeof text,
                 "Nothing opens %s%s.\nAn Open command for the type can be "
                 "added in ~/.config/ukiyoe/filetypes.",
                 none, nnone > 1 ? " and others like it" : "");
        tell(w, LKW_MSG_WARNING, "Files", text);
    }
}

/* ---- Selections as paths ------------------------------------------------------------ */

static void free_list(char **v, size_t n)
{
    for (size_t i = 0; i < n; i++)
        free(v[i]);
    free(v);
}

/* The selected items' full paths (names: just their names). NULL when
 * none or without memory. */
static char **selected_list(const fwin *w, size_t *n, bool names)
{
    int *sel;
    int k = selected(w, &sel);
    *n = 0;
    char **v = k ? calloc((size_t)k, sizeof *v) : NULL;
    for (int i = 0; v && i < k; i++) {
        const char *name = w->ents[sel[i]].name;
        v[i] = names ? xstrdup(name) : child_path(w->path, name);
        if (!v[i]) {
            free_list(v, (size_t)i);
            v = NULL;
            break;
        }
        *n = (size_t)i + 1;
    }
    free(sel);
    if (!v)
        *n = 0;
    return v;
}

static bool alive(files *fs, const fwin *w)
{
    for (fwin *x = fs->wins; x; x = x->next)
        if (x == w)
            return true;
    return false;
}

static void say(fwin *w, const char *text)
{
    lkw_label_set_text(w->status, text);
}

/* ---- Running operations ------------------------------------------------------------- */

/* A dialog's tie to its operation, which may end before the dialog is
 * freed (windows are freed after the event that closes them). */
typedef struct op_link {
    files *fs;
    op    *o;   /* NULL once the operation is gone */
} op_link;

struct op {
    files      *fs;
    op_link    *progress_link, *clash_link;
    ukd_job    *job;
    fwin       *origin;     /* check with alive() */
    char       *dest;       /* the folder results go to, or NULL */
    char        title[64];  /* "Copying" */
    char        what[512];  /* "Copying 3 items to ~/x" */
    char      **then;       /* to delete for good afterwards */
    size_t      nthen;
    lkw_timer   tick, show;
    lkw_window *progress;
    lkw_widget *bar, *now;
    lkw_window *clash;
    lkw_widget *for_all;
    bool        waiting;    /* for the clash's answer */
};

static void op_pump(op *o);
static void op_start(fwin *w, ukd_op kind, char **paths, size_t n,
                     const char *dest, ukd_clash policy, char **then,
                     size_t nthen);

static void op_free(op *o)
{
    files *fs = o->fs;
    if (o->tick)
        lkw_timer_remove(fs->app, o->tick);
    if (o->show)
        lkw_timer_remove(fs->app, o->show);
    if (o->progress)
        lkw_window_destroy(o->progress);
    if (o->clash)
        lkw_window_destroy(o->clash);
    if (o->progress_link)
        o->progress_link->o = NULL;
    if (o->clash_link)
        o->clash_link->o = NULL;
    ukd_job_free(o->job);
    free(o->dest);
    free_list(o->then, o->nthen);
    if (fs->op == o)
        fs->op = NULL;
    free(o);
}

/* Some window to put a dialog on. */
static lkw_window *any_window(op *o)
{
    if (o->progress)
        return o->progress;
    if (alive(o->fs, o->origin))
        return o->origin->win;
    return o->fs->wins ? o->fs->wins->win : NULL;
}

static fwin *any_fwin(op *o)
{
    return alive(o->fs, o->origin) ? o->origin : o->fs->wins;
}

static void op_finish(op *o)
{
    files *fs = o->fs;
    ukd_job *j = o->job;
    fwin *w = any_fwin(o);
    /* Every window shows the change at once. */
    for (fwin *x = fs->wins; x; x = x->next)
        reload(x);
    if (alive(fs, o->origin) && o->dest && !strcmp(o->origin->path, o->dest)) {
        int *idx = calloc(ukd_job_count(j) + 1, sizeof *idx);
        int k = 0;
        for (size_t i = 0; idx && i < ukd_job_count(j); i++) {
            const char *r = ukd_job_result(j, i);
            int e = r ? find_entry(o->origin, base_name(r)) : -1;
            if (e >= 0)
                idx[k++] = e;
        }
        if (k)
            select_entries(o->origin, idx, k);
        free(idx);
        update_status(o->origin);
        update_menus(o->origin);
    }
    size_t nerr = ukd_job_error_count(j);
    if (ukd_job_cancelled(j)) {
        if (w)
            say(w, "Cancelled");
    } else if (nerr && w) {
        char text[3000];
        int len = snprintf(text, sizeof text, "%s: %zu problem%s:\n",
                           o->title, nerr, nerr == 1 ? "" : "s");
        for (size_t i = 0; i < nerr && i < 3 && len > 0 &&
                           (size_t)len < sizeof text; i++) {
            char *e = display_name(ukd_job_error(j, i));
            len += snprintf(text + len, sizeof text - (size_t)len, "%s\n",
                            e ? e : "?");
            free(e);
        }
        if (nerr > 3 && len > 0 && (size_t)len < sizeof text)
            snprintf(text + len, sizeof text - (size_t)len,
                     "and %zu more.", nerr - 3);
        tell(w, LKW_MSG_ERROR, o->title, text);
    }
    /* A deletion asked for along with it (items the Trash could not
     * take). */
    char **then = o->then;
    size_t nthen = o->nthen;
    bool go_on = then && !ukd_job_cancelled(j) && w;
    o->then = NULL;
    o->nthen = 0;
    op_free(o);
    if (go_on)
        op_start(w, UKD_OP_DELETE, then, nthen, NULL, UKD_CLASH_ASK, NULL, 0);
    else
        free_list(then, nthen);
}

static void op_tick(void *ud) { op_pump(ud); }

static void progress_cancel(lkw_widget *b, void *ud)
{
    (void)b;
    op *o = ud;
    ukd_job_cancel(o->job);
    op_pump(o);
}

static void progress_close(lkw_window *win, void *ud)
{
    (void)win;
    progress_cancel(NULL, ud);
}

static void progress_gone(lkw_widget *root, void *ud)
{
    (void)root;
    op_link *l = ud;
    if (l->o) {
        l->o->progress = NULL;
        l->o->bar = l->o->now = NULL;
        l->o->progress_link = NULL;
    }
    free(l);
}

static void op_update(op *o)
{
    if (!o->progress)
        return;
    lkw_progress_set(o->bar, (int32_t)(ukd_job_progress(o->job) * 1000),
                     1000);
    char *n = display_name(base_name(ukd_job_current(o->job)));
    if (n)
        lkw_label_set_text(o->now, n);
    free(n);
}

static void show_progress(void *ud)
{
    op *o = ud;
    o->show = 0;
    lkw_window *win = lkw_window_create(o->fs->app, o->title, 420, 0, NULL);
    if (!win)
        return;
    lkw_widget *root = lkw_window_root(win);
    op_link *l = malloc(sizeof *l);
    if (!l || !lkw_widget_on_destroy(root, progress_gone, l)) {
        free(l);
        lkw_window_destroy(win);
        return;
    }
    l->fs = o->fs;
    l->o = o;
    o->progress_link = l;
    o->progress = win;
    lkw_container_set_padding(root, 12);
    lkw_container_set_spacing(root, 8);
    lkw_label_set_justify(lkw_label_new(root, o->what), LKW_ALIGN_START);
    o->now = lkw_label_new(root, "");
    lkw_label_set_justify(o->now, LKW_ALIGN_START);
    o->bar = lkw_progress_new(root);
    lkw_widget *row = lkw_hbox_new(root, 6);
    lkw_widget_set_stretch(lkw_spacer_new(row, 0, 0), 1, 0);
    lkw_widget *cancel = lkw_button_new(row, "Cancel", progress_cancel, o);
    lkw_window_set_cancel(win, cancel);
    lkw_window_on_close(win, progress_close, o);
    op_update(o);
}

/* ---- Clashes ---- */

static void clash_answer(op *o, ukd_clash how)
{
    bool all = o->for_all && lkw_check_get(o->for_all);
    if (how == UKD_CLASH_ASK)
        ukd_job_cancel(o->job);
    else
        ukd_job_resolve(o->job, how, all);
    if (o->clash)
        lkw_window_destroy(o->clash);
    if (o->fs->dialog == o->clash)
        o->fs->dialog = NULL;
    o->clash = NULL;
    o->for_all = NULL;
    o->waiting = false;
    op_pump(o); /* go on at once, not a tick later */
}

static void on_replace(lkw_widget *b, void *ud) { (void)b; clash_answer(ud, UKD_CLASH_REPLACE); }
static void on_skip(lkw_widget *b, void *ud) { (void)b; clash_answer(ud, UKD_CLASH_SKIP); }
static void on_keep(lkw_widget *b, void *ud) { (void)b; clash_answer(ud, UKD_CLASH_KEEP_BOTH); }
static void on_stop(lkw_widget *b, void *ud) { (void)b; clash_answer(ud, UKD_CLASH_ASK); }
static void clash_close(lkw_window *win, void *ud) { (void)win; clash_answer(ud, UKD_CLASH_ASK); }

static void clash_gone(lkw_widget *root, void *ud)
{
    op_link *l = ud;
    if (l->fs->dialog == root->window)
        l->fs->dialog = NULL;
    if (l->o) {
        if (l->o->clash == root->window) {
            l->o->clash = NULL;
            l->o->for_all = NULL;
        }
        if (l->o->clash_link == l)
            l->o->clash_link = NULL;
    }
    free(l);
}

static void ask_clash(op *o)
{
    lkw_window *parent = any_window(o);
    if (!parent) {
        ukd_job_cancel(o->job);
        return;
    }
    o->waiting = true;
    const char *target = ukd_job_clash_target(o->job);
    char *name = display_name(base_name(target));
    char *folder = xstrdup(target);
    char *slash = folder ? strrchr(folder, '/') : NULL;
    if (slash)
        *slash = '\0';
    char *where = folder ? shown_path(folder[0] ? folder : "/") : NULL;
    char text[1200];
    snprintf(text, sizeof text, "\"%s\" is already in %s.", name ? name : "?",
             where ? where : "?");
    free(name);
    free(folder);
    free(where);

    lkw_window *win = lkw_window_create(o->fs->app, "Name Taken", 0, 0, parent);
    if (!win) {
        ukd_job_cancel(o->job);
        o->waiting = false;
        return;
    }
    lkw_widget *root = lkw_window_root(win);
    op_link *l = malloc(sizeof *l);
    if (!l || !lkw_widget_on_destroy(root, clash_gone, l)) {
        free(l);
        lkw_window_destroy(win);
        ukd_job_cancel(o->job);
        o->waiting = false;
        return;
    }
    l->fs = o->fs;
    l->o = o;
    if (o->clash_link)
        o->clash_link->o = NULL; /* an earlier one, closing */
    o->clash_link = l;
    o->clash = win;
    o->fs->dialog = win;
    snprintf(o->fs->message, sizeof o->fs->message, "%s", text);
    lkw_container_set_padding(root, 12);
    lkw_container_set_spacing(root, 10);
    lkw_widget *t = lkw_label_new(root, text);
    lkw_label_set_justify(t, LKW_ALIGN_START);
    lkw_label_set_justify(lkw_label_new(root, "Replace it, skip this item, "
                                              "or keep both?"),
                          LKW_ALIGN_START);
    o->for_all = ukd_job_count(o->job) > 1
                     ? lkw_check_new(root, "Do the same for the rest", false,
                                     NULL, NULL)
                     : NULL;
    lkw_widget *row = lkw_hbox_new(root, 6);
    lkw_widget_set_stretch(lkw_spacer_new(row, 0, 0), 1, 0);
    lkw_button_new(row, "Replace", on_replace, o);
    lkw_button_new(row, "Skip", on_skip, o);
    lkw_widget *keep = lkw_button_new(row, "Keep Both", on_keep, o);
    lkw_widget *stop = lkw_button_new(row, "Cancel", on_stop, o);
    lkw_window_set_default(win, keep);
    lkw_window_set_cancel(win, stop);
    lkw_widget_focus(keep);
    lkw_window_on_close(win, clash_close, o);
    lkw_window_set_resizable(win, false);
    lkw_window_set_modal(win, true);
}

static void op_pump(op *o)
{
    if (o->waiting)
        return;
    for (int i = 0; i < TICK_STEPS; i++) {
        ukd_job_state s = ukd_job_step(o->job, STEP_BYTES);
        if (s == UKD_JOB_DONE) {
            op_finish(o);
            return;
        }
        if (s == UKD_JOB_CLASH) {
            ask_clash(o);
            if (!o->waiting) { /* could not ask: cancelled */
                op_pump(o);
                return;
            }
            break;
        }
    }
    if (!o->tick)
        o->tick = lkw_timer_add(o->fs->app, TICK_MS, true, op_tick, o);
    op_update(o);
}

static const char *const op_titles[] = {
    [UKD_OP_COPY] = "Copying", [UKD_OP_MOVE] = "Moving",
    [UKD_OP_DELETE] = "Deleting", [UKD_OP_TRASH] = "Moving to the Trash",
    [UKD_OP_RESTORE] = "Restoring",
};

/* Start an operation on paths (taken), with then (taken) deleted for
 * good once it is done. One at a time. */
static void op_start(fwin *w, ukd_op kind, char **paths, size_t n,
                     const char *dest, ukd_clash policy, char **then,
                     size_t nthen)
{
    files *fs = w->fs;
    if (fs->op) {
        say(w, "Another operation is still running");
        free_list(paths, n);
        free_list(then, nthen);
        return;
    }
    if (!n) {
        free_list(paths, n);
        if (nthen)
            op_start(w, UKD_OP_DELETE, then, nthen, NULL, UKD_CLASH_ASK,
                     NULL, 0);
        return;
    }
    op *o = calloc(1, sizeof *o);
    ukd_job *j = o ? ukd_job_new(kind, (const char *const *)paths, n, dest,
                                 fs->trash[0] ? fs->trash : NULL)
                   : NULL;
    free_list(paths, n);
    if (!j) {
        free(o);
        free_list(then, nthen);
        tell(w, LKW_MSG_ERROR, "Files", "Out of memory.");
        return;
    }
    ukd_job_set_clash(j, policy);
    o->fs = fs;
    o->job = j;
    o->origin = w;
    o->dest = dest ? xstrdup(dest) : NULL;
    o->then = then;
    o->nthen = nthen;
    snprintf(o->title, sizeof o->title, "%s", op_titles[kind]);
    char *where = dest ? shown_path(dest) : NULL;
    snprintf(o->what, sizeof o->what, "%s %zu item%s%s%s", o->title, n,
             n == 1 ? "" : "s", where ? " to " : "", where ? where : "");
    free(where);
    fs->op = o;
    o->show = lkw_timer_add(fs->app, PROGRESS_MS, false, show_progress, o);
    op_pump(o); /* small ones finish here */
}

/* ---- Edit commands ------------------------------------------------------------------ */

/* The field has the focus: give it the key instead. */
static bool to_field(fwin *w, uint32_t key, uint32_t mods)
{
    if (w->trash || lkw_window_focus(w->win) != w->field)
        return false;
    lk_event e;
    memset(&e, 0, sizeof e);
    e.type = LK_EVENT_KEY;
    e.key = key;
    e.mods = mods;
    e.pressed = 1;
    lkw_window_dispatch(w->win, &e);
    e.pressed = 0;
    lkw_window_dispatch(w->win, &e);
    return true;
}

static void copy_or_cut(fwin *w, bool cut)
{
    size_t n;
    char **paths = selected_list(w, &n, false);
    if (!n)
        return;
    size_t len = 0;
    char **uris = calloc(n, sizeof *uris);
    for (size_t i = 0; uris && i < n; i++) {
        uris[i] = ukd_path_to_uri(paths[i]);
        len += uris[i] ? strlen(uris[i]) + 1 : 0;
    }
    char *text = uris ? malloc(len + 1) : NULL;
    if (text) {
        char *o = text;
        for (size_t i = 0; i < n; i++)
            if (uris[i]) {
                size_t l = strlen(uris[i]);
                memcpy(o, uris[i], l);
                o[l] = '\n';
                o += l + 1;
            }
        *o = '\0';
    }
    if (uris)
        free_list(uris, n);
    free_list(paths, n);
    files *fs = w->fs;
    char msg[96];
    if (!text || lkw_clipboard_set(w->win, text) != LK_OK) {
        say(w, "Could not use the clipboard");
        free(text);
        return;
    }
    free(fs->cut);
    fs->cut = cut ? text : NULL;
    if (!cut)
        free(text);
    snprintf(msg, sizeof msg, "%zu item%s %s: paste to %s", n,
             n == 1 ? "" : "s", cut ? "cut" : "copied",
             cut ? "move" : "copy");
    say(w, msg);
}

static void paste(fwin *w)
{
    files *fs = w->fs;
    char *text = lkw_clipboard_get(w->win);
    size_t n = 0;
    char **paths = text ? ukd_uri_list_parse(text, &n) : NULL;
    if (!n) {
        say(w, "Nothing to paste: the clipboard holds no files");
        free(text);
        return;
    }
    bool move = fs->cut && !strcmp(fs->cut, text);
    free(text);
    if (move) {
        free(fs->cut);
        fs->cut = NULL;
    }
    op_start(w, move ? UKD_OP_MOVE : UKD_OP_COPY, paths, n, w->path,
             UKD_CLASH_ASK, NULL, 0);
}

static void duplicate(fwin *w)
{
    size_t n;
    char **paths = selected_list(w, &n, false);
    if (n)
        op_start(w, UKD_OP_COPY, paths, n, w->path, UKD_CLASH_KEEP_BOTH, NULL,
                 0);
}

/* ---- Renaming ---- */

static void soon_reload(void *ud)
{
    fwin *w = ud;
    w->soon = 0;
    reload(w);
}

/* Rename entry e to name. False (with the reason in the status line)
 * if it cannot be. */
static bool do_rename(fwin *w, int e, const char *name)
{
    if (e < 0 || e >= w->nents)
        return false;
    const char *why = NULL;
    if (!*name)
        why = "A name cannot be empty";
    else if (strchr(name, '/'))
        why = "A name cannot hold a '/'";
    else if (!strcmp(name, ".") || !strcmp(name, ".."))
        why = "That name is reserved";
    else if (strlen(name) > 255)
        why = "That name is too long";
    if (why) {
        say(w, why);
        return false;
    }
    if (!strcmp(name, w->ents[e].name))
        return true;
    char *from = child_path(w->path, w->ents[e].name);
    char *to = child_path(w->path, name);
    struct stat st;
    bool ok = false;
    char msg[600];
    if (!from || !to)
        say(w, "Out of memory");
    else if (lstat(to, &st) == 0) {
        char *n = display_name(name);
        snprintf(msg, sizeof msg, "\"%s\" is already taken", n ? n : name);
        free(n);
        say(w, msg);
    } else if (rename(from, to) != 0) {
        snprintf(msg, sizeof msg, "Cannot rename: %s", strerror(errno));
        say(w, msg);
    } else {
        ok = true;
        free(w->select_after);
        w->select_after = xstrdup(name);
        /* The view is still renaming: reload once it is done. */
        if (!w->soon)
            w->soon = lkw_timer_add(w->fs->app, 0, false, soon_reload, w);
    }
    free(from);
    free(to);
    return ok;
}

static bool on_rename(lkw_widget *v, int index, const char *name, void *ud)
{
    (void)v;
    fwin *w = ud;
    return index >= 0 && index < w->nvis && do_rename(w, w->vis[index], name);
}

typedef struct rename_box {
    files      *fs;
    fwin       *w;
    char       *name;   /* the entry's name when asked */
    lkw_window *win;
    lkw_widget *field, *msg;
} rename_box;

static void rename_box_gone(lkw_widget *root, void *ud)
{
    (void)root;
    rename_box *r = ud;
    if (r->fs->dialog == r->win)
        r->fs->dialog = NULL;
    free(r->name);
    free(r);
}

static void rename_ok(lkw_widget *b, void *ud)
{
    (void)b;
    rename_box *r = ud;
    if (do_rename(r->w, find_entry(r->w, r->name),
                  lkw_text_field_get(r->field)))
        lkw_window_destroy(r->win);
    else
        lkw_label_set_text(r->msg, lkw_label_get(r->w->status));
}

static void rename_cancel(lkw_widget *b, void *ud)
{
    (void)b;
    lkw_window_destroy(((rename_box *)ud)->win);
}

static void rename_field_done(lkw_widget *f, void *ud) { rename_ok(f, ud); }

/* The list view has no names to edit in place: a small dialog. */
static void rename_dialog(fwin *w, int e)
{
    rename_box *r = calloc(1, sizeof *r);
    lkw_window *win = r ? lkw_window_create(w->fs->app, "Rename", 0, 0, w->win)
                        : NULL;
    if (!win || !(r->name = xstrdup(w->ents[e].name)) ||
        !lkw_widget_on_destroy(lkw_window_root(win), rename_box_gone, r)) {
        if (win)
            lkw_window_destroy(win);
        if (r)
            free(r->name);
        free(r);
        return;
    }
    r->fs = w->fs;
    r->w = w;
    r->win = win;
    lkw_widget *root = lkw_window_root(win);
    lkw_container_set_padding(root, 12);
    lkw_container_set_spacing(root, 8);
    char text[600];
    snprintf(text, sizeof text, "A new name for \"%s\":", w->ents[e].label);
    lkw_label_set_justify(lkw_label_new(root, text), LKW_ALIGN_START);
    r->field = lkw_text_field_new(root, w->ents[e].name);
    r->msg = lkw_label_new(root, "");
    lkw_label_set_justify(r->msg, LKW_ALIGN_START);
    lkw_widget *row = lkw_hbox_new(root, 6);
    lkw_widget_set_stretch(lkw_spacer_new(row, 0, 0), 1, 0);
    lkw_widget *ok = lkw_button_new(row, "Rename", rename_ok, r);
    lkw_widget *cancel = lkw_button_new(row, "Cancel", rename_cancel, r);
    lkw_window_set_cancel(win, cancel);
    lkw_window_set_default(win, ok);
    lkw_text_field_on_activate(r->field, rename_field_done, r);
    /* The name selected without its extension, as people mostly keep
     * that. */
    const char *dot = strrchr(w->ents[e].name, '.');
    int32_t end = dot && dot != w->ents[e].name && w->ents[e].kind != UKD_KIND_FOLDER
                      ? (int32_t)(dot - w->ents[e].name) : INT32_MAX;
    lkw_widget_focus(r->field);
    lkw_text_field_select(r->field, 0, end);
    lkw_window_set_resizable(win, false);
    lkw_window_set_modal(win, true);
    w->fs->dialog = win;
}

static void start_rename(fwin *w)
{
    int *sel;
    int n = selected(w, &sel);
    int e = n == 1 ? sel[0] : -1;
    free(sel);
    if (e < 0 || w->trash)
        return;
    if (w->list_view) {
        rename_dialog(w, e);
        return;
    }
    for (int i = 0; i < w->nvis; i++)
        if (w->vis[i] == e) {
            lkw_widget_focus(w->icons);
            lkw_icon_view_rename(w->icons, i);
        }
}

static void new_folder(fwin *w)
{
    char name[64];
    char *full = NULL;
    struct stat st;
    for (int k = 1; k < 10000; k++) {
        if (k == 1)
            snprintf(name, sizeof name, "New Folder");
        else
            snprintf(name, sizeof name, "New Folder %d", k);
        free(full);
        full = child_path(w->path, name);
        if (!full || lstat(full, &st) != 0)
            break;
    }
    if (!full || mkdir(full, 0777) != 0) {
        char text[600];
        snprintf(text, sizeof text, "Cannot make a folder here:\n%s.",
                 strerror(full ? errno : ENOMEM));
        tell(w, LKW_MSG_ERROR, "New Folder", text);
        free(full);
        return;
    }
    free(full);
    reload(w);
    int e = find_entry(w, name);
    if (e >= 0) {
        select_entries(w, &e, 1);
        update_status(w);
        update_menus(w);
        start_rename(w);
    }
}

/* ---- The Trash ---- */

static void ask_free(files *fs)
{
    free_list(fs->ask_near, fs->nask_near);
    free_list(fs->ask_far, fs->nask_far);
    fs->ask_near = fs->ask_far = NULL;
    fs->nask_near = fs->nask_far = 0;
    fs->ask_from = NULL;
}

static void trash_answer(lkw_window *box, uint32_t b, void *ud)
{
    files *fs = ud;
    if (fs->dialog == box)
        fs->dialog = NULL;
    fwin *w = fs->ask_from;
    if (!alive(fs, w)) {
        ask_free(fs);
        return;
    }
    char **near = fs->ask_near, **far = fs->ask_far;
    size_t nn = fs->nask_near, nf = fs->nask_far;
    fs->ask_near = fs->ask_far = NULL;
    fs->nask_near = fs->nask_far = 0;
    if (b != LKW_MSG_YES) {
        free_list(far, nf);
        far = NULL;
        nf = 0;
    }
    if (nn)
        op_start(w, UKD_OP_TRASH, near, nn, NULL, UKD_CLASH_ASK, far, nf);
    else {
        free_list(near, nn);
        if (nf)
            op_start(w, UKD_OP_DELETE, far, nf, NULL, UKD_CLASH_ASK, NULL, 0);
    }
    ask_free(fs);
}

static void ask(fwin *w, const char *title, const char *text)
{
    files *fs = w->fs;
    snprintf(fs->message, sizeof fs->message, "%s", text);
    fs->ask_from = w;
    fs->dialog = lkw_message_box(w->win, LKW_MSG_WARNING, title, text,
                                 LKW_MSG_YES | LKW_MSG_NO, trash_answer, fs);
    if (!fs->dialog)
        ask_free(fs);
}

static void move_to_trash(fwin *w)
{
    files *fs = w->fs;
    size_t n;
    char **paths = selected_list(w, &n, false);
    if (!n)
        return;
    if (fs->op || fs->ask_from) {
        say(w, "Another operation is still running");
        free_list(paths, n);
        return;
    }
    char **near = calloc(n, sizeof *near), **far = calloc(n, sizeof *far);
    size_t nn = 0, nf = 0;
    for (size_t i = 0; near && far && i < n; i++) {
        int err = fs->trash[0] ? ukd_trash_check(fs->trash, paths[i]) : EXDEV;
        if (err == EXDEV)
            far[nf++] = paths[i];
        else
            near[nn++] = paths[i]; /* other problems: the job reports them */
        paths[i] = NULL;
    }
    free_list(paths, n);
    if (!near || !far) {
        free_list(near, nn);
        free_list(far, nf);
        return;
    }
    if (!nf) {
        free(far);
        op_start(w, UKD_OP_TRASH, near, nn, NULL, UKD_CLASH_ASK, NULL, 0);
        return;
    }
    fs->ask_near = near;
    fs->nask_near = nn;
    fs->ask_far = far;
    fs->nask_far = nf;
    char text[1200];
    if (nf == 1) {
        char *s = display_name(base_name(far[0]));
        snprintf(text, sizeof text,
                 "\"%s\" is on another file system than the Trash, so it "
                 "cannot be moved there.\nDelete it permanently? This cannot "
                 "be undone.", s ? s : "?");
        free(s);
    } else
        snprintf(text, sizeof text,
                 "%zu items are on another file system than the Trash, so "
                 "they cannot be moved there.\nDelete them permanently? This "
                 "cannot be undone.", nf);
    ask(w, "Delete Permanently?", text);
}

/* The Trash's own paths for its items: files/NAME and info/NAME.trashinfo. */
static char **trash_paths(files *fs, char **names, size_t n, size_t *out)
{
    char **v = calloc(n * 2 + 1, sizeof *v);
    *out = 0;
    char info[1100];
    snprintf(info, sizeof info, "%s/info", fs->trash);
    for (size_t i = 0; v && i < n; i++) {
        char *in = concat3(names[i], ".trashinfo", "");
        v[(*out)++] = child_path(fs->trash_files, names[i]);
        v[(*out)++] = in ? child_path(info, in) : NULL;
        free(in);
    }
    /* Drop info files that are not there (and failed allocations). */
    size_t k = 0;
    struct stat st;
    for (size_t i = 0; v && i < *out; i++) {
        if (v[i] && (i % 2 == 0 || lstat(v[i], &st) == 0))
            v[k++] = v[i];
        else
            free(v[i]);
    }
    *out = k;
    return v;
}

static void delete_answer(lkw_window *box, uint32_t b, void *ud)
{
    files *fs = ud;
    if (fs->dialog == box)
        fs->dialog = NULL;
    fwin *w = fs->ask_from;
    if (b == LKW_MSG_YES && alive(fs, w) && fs->nask_far) {
        char **far = fs->ask_far;
        size_t nf = fs->nask_far;
        fs->ask_far = NULL;
        fs->nask_far = 0;
        op_start(w, UKD_OP_DELETE, far, nf, NULL, UKD_CLASH_ASK, NULL, 0);
    }
    ask_free(fs);
}

/* Delete paths (taken) for good, after asking. */
static void ask_delete(fwin *w, char **paths, size_t n, const char *text)
{
    files *fs = w->fs;
    if (fs->op || fs->ask_from) {
        say(w, "Another operation is still running");
        free_list(paths, n);
        return;
    }
    fs->ask_far = paths;
    fs->nask_far = n;
    fs->ask_from = w;
    snprintf(fs->message, sizeof fs->message, "%s", text);
    fs->dialog = lkw_message_box(w->win, LKW_MSG_WARNING, "Delete Permanently?",
                                 text, LKW_MSG_YES | LKW_MSG_NO, delete_answer,
                                 fs);
    if (!fs->dialog)
        ask_free(fs);
}

static void delete_selection(fwin *w)
{
    size_t n;
    char **sel = selected_list(w, &n, w->trash);
    if (!n)
        return;
    char text[600];
    if (n == 1) {
        char *s = display_name(base_name(sel[0]));
        snprintf(text, sizeof text,
                 "Delete \"%s\" permanently? This cannot be undone.",
                 s ? s : "?");
        free(s);
    } else
        snprintf(text, sizeof text,
                 "Delete %zu items permanently? This cannot be undone.", n);
    if (w->trash) {
        size_t m;
        char **paths = trash_paths(w->fs, sel, n, &m);
        free_list(sel, n);
        ask_delete(w, paths, m, text);
    } else
        ask_delete(w, sel, n, text);
}

static void empty_trash(fwin *w)
{
    files *fs = w->fs;
    if (!fs->trash[0])
        return;
    size_t count;
    ukd_trash_item *items = ukd_trash_list(fs->trash, &count);
    char **names = count ? calloc(count, sizeof *names) : NULL;
    for (size_t i = 0; names && i < count; i++) {
        names[i] = items[i].name;
        items[i].name = NULL;
    }
    ukd_trash_list_free(items, count);
    /* Stray info files go too. */
    size_t n = 0;
    char **paths = names ? trash_paths(fs, names, count, &n) : NULL;
    free_list(names, names ? count : 0);
    char info[1100];
    snprintf(info, sizeof info, "%s/info", fs->trash);
    DIR *d = opendir(info);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        char *p = child_path(info, de->d_name);
        bool have = false;
        for (size_t i = 0; p && i < n; i++)
            have = have || !strcmp(paths[i], p);
        char **np = p && !have ? realloc(paths, (n + 1) * sizeof *np) : NULL;
        if (np) {
            paths = np;
            paths[n++] = p;
        } else
            free(p);
    }
    if (d)
        closedir(d);
    if (!n) {
        free(paths);
        say(w, "The Trash is empty");
        return;
    }
    char text[300];
    if (count)
        snprintf(text, sizeof text,
                 "Empty the Trash? The %zu item%s in it will be deleted "
                 "permanently.", count, count == 1 ? "" : "s");
    else
        snprintf(text, sizeof text, "Empty the Trash? It holds only "
                                    "leftover information files.");
    ask_delete(w, paths, n, text);
}

static void restore(fwin *w)
{
    size_t n;
    char **names = selected_list(w, &n, true);
    if (n)
        op_start(w, UKD_OP_RESTORE, names, n, NULL, UKD_CLASH_ASK, NULL, 0);
}

/* ---- Views ---------------------------------------------------------------------------- */

static void set_view(fwin *w, bool list)
{
    if (w->list_view == list)
        return;
    int *sel;
    int n = selected(w, &sel);
    bool had_focus = lkw_window_focus(w->win) == view_of(w);
    w->list_view = list;
    lkw_widget_set_visible(w->icons_sv, !list);
    lkw_widget_set_visible(w->table_sv, list);
    select_entries(w, sel, n);
    free(sel);
    if (had_focus)
        lkw_widget_focus(view_of(w));
    update_status(w);
    update_menus(w);
}

static void set_hidden(fwin *w, bool show)
{
    if (w->show_hidden == show)
        return;
    int *sel;
    int n = selected(w, &sel);
    w->show_hidden = show;
    fill(w);
    select_entries(w, sel, n);
    free(sel);
    update_status(w);
    update_menus(w);
}

static void select_all(fwin *w)
{
    if (lkw_window_focus(w->win) == w->field) {
        lkw_text_field_select(w->field, 0, INT32_MAX);
        return;
    }
    if (w->list_view)
        for (int r = 0; r < lkw_table_count(w->table); r++)
            lkw_table_select(w->table, r, true);
    else
        for (int i = 0; i < w->nvis; i++)
            lkw_icon_view_select(w->icons, i, true);
    update_status(w);
    update_menus(w);
}

static void selection_changed(lkw_widget *v, void *ud)
{
    (void)v;
    update_status(ud);
    update_menus(ud);
}

static void activated(lkw_widget *v, void *ud)
{
    (void)v;
    open_selection(ud, false);
}

static void context(lkw_widget *v, int index, int32_t x, int32_t y, void *ud)
{
    (void)v;
    fwin *w = ud;
    update_status(w);
    update_menus(w);
    w->last_popup = index >= 0 ? w->item_menu : w->space_menu;
    lkw_window_popup_menu(w->win, w->last_popup, x, y);
}

/* ---- Commands ---------------------------------------------------------------------------- */

static void close_window(fwin *w)
{
    if (w->timer) {
        lkw_timer_remove(w->fs->app, w->timer);
        w->timer = 0;
    }
    lkw_window_destroy(w->win);
}

static void command(lkw_window *win, uint32_t id, void *ud)
{
    (void)win;
    fwin *w = ud;
    files *fs = w->fs;
    switch (id) {
    case CMD_NEW_WINDOW: fwin_new(fs, w->path, w, NULL); break;
    case CMD_OPEN: open_selection(w, false); break;
    case CMD_OPEN_NEW: open_selection(w, true); break;
    case CMD_CLOSE: close_window(w); break;
    case CMD_QUIT:
        for (fwin *x = fs->wins; x; x = x->next)
            close_window(x);
        lkw_app_quit(fs->app);
        break;
    case CMD_SELECT_ALL: select_all(w); break;
    case CMD_ICONS: set_view(w, false); break;
    case CMD_LIST: set_view(w, true); break;
    case CMD_HIDDEN: set_hidden(w, !w->show_hidden); break;
    case CMD_REFRESH: reload(w); break;
    case CMD_BACK: go_back(w); break;
    case CMD_UP: go_up(w); break;
    case CMD_HOME: {
        const char *home = getenv("HOME");
        char *p = resolve(w->path, home && *home ? home : "/");
        if (p)
            go(w, p, true, NULL);
        free(p);
        break;
    }
    case CMD_LOCATION:
        lkw_widget_focus(w->field);
        lkw_text_field_select(w->field, 0, INT32_MAX);
        break;
    case CMD_NEW_FOLDER:
        if (!w->trash)
            new_folder(w);
        break;
    case CMD_CUT:
        if (!to_field(w, KEY('x'), LK_MOD_CTRL) && !w->trash)
            copy_or_cut(w, true);
        break;
    case CMD_COPY:
        if (!to_field(w, KEY('c'), LK_MOD_CTRL) && !w->trash)
            copy_or_cut(w, false);
        break;
    case CMD_PASTE:
        if (!to_field(w, KEY('v'), LK_MOD_CTRL) && !w->trash)
            paste(w);
        break;
    case CMD_DUPLICATE:
        if (!w->trash)
            duplicate(w);
        break;
    case CMD_RENAME: start_rename(w); break;
    case CMD_TRASH:
        if (!to_field(w, LK_KEY_DELETE, 0) && !w->trash)
            move_to_trash(w);
        break;
    case CMD_DELETE:
        if (!to_field(w, LK_KEY_DELETE, LK_MOD_SHIFT))
            delete_selection(w);
        break;
    case CMD_GO_TRASH: trash_window(fs, w); break;
    case CMD_RESTORE:
        if (w->trash)
            restore(w);
        break;
    case CMD_EMPTY: empty_trash(w); break;
    }
}

static void on_back(lkw_widget *b, void *ud) { (void)b; go_back(ud); }
static void on_up(lkw_widget *b, void *ud) { (void)b; go_up(ud); }
static void on_restore(lkw_widget *b, void *ud) { (void)b; restore(ud); }
static void on_empty(lkw_widget *b, void *ud) { (void)b; empty_trash(ud); }

static bool build_menus(fwin *w)
{
    lk_menus *m = w->menus = lk_menus_create();
    if (!m)
        return false;
    bool t = w->trash;
    int file = lk_menus_add_menu(m), edit = lk_menus_add_menu(m);
    int view = lk_menus_add_menu(m), gom = t ? 0 : lk_menus_add_menu(m);
    w->item_menu = lk_menus_add_menu(m);
    w->space_menu = lk_menus_add_menu(m);
    if (w->space_menu < 0)
        return false;
    lk_menus_add_item(m, 0, 0, "&File", 0, file, 0, 0);
    lk_menus_add_item(m, 0, 0, "&Edit", 0, edit, 0, 0);
    lk_menus_add_item(m, 0, 0, "&View", 0, view, 0, 0);
    if (!t)
        lk_menus_add_item(m, 0, 0, "&Go", 0, gom, 0, 0);

    if (t) {
        lk_menus_add_item(m, file, CMD_RESTORE, "&Restore", 0, -1, 0, 0);
        lk_menus_add_item(m, file, CMD_EMPTY, "&Empty Trash...", 0, -1, 0, 0);
    } else {
        lk_menus_add_item(m, file, CMD_NEW_WINDOW, "&New Window", 0, -1,
                          KEY('n'), LK_MOD_CTRL);
        lk_menus_add_item(m, file, CMD_NEW_FOLDER, "New &Folder", 0, -1,
                          KEY('n'), LK_MOD_CTRL | LK_MOD_SHIFT);
        lk_menus_add_separator(m, file);
        lk_menus_add_item(m, file, CMD_OPEN, "&Open", 0, -1, KEY('o'),
                          LK_MOD_CTRL);
        lk_menus_add_item(m, file, CMD_OPEN_NEW, "Open in New &Window", 0, -1,
                          KEY('o'), LK_MOD_CTRL | LK_MOD_SHIFT);
    }
    lk_menus_add_separator(m, file);
    lk_menus_add_item(m, file, CMD_CLOSE, "&Close", 0, -1, KEY('w'),
                      LK_MOD_CTRL);
    lk_menus_add_item(m, file, CMD_QUIT, "&Quit", 0, -1, KEY('q'),
                      LK_MOD_CTRL);

    if (!t) {
        lk_menus_add_item(m, edit, CMD_CUT, "Cu&t", 0, -1, KEY('x'),
                          LK_MOD_CTRL);
        lk_menus_add_item(m, edit, CMD_COPY, "&Copy", 0, -1, KEY('c'),
                          LK_MOD_CTRL);
        lk_menus_add_item(m, edit, CMD_PASTE, "&Paste", 0, -1, KEY('v'),
                          LK_MOD_CTRL);
        lk_menus_add_separator(m, edit);
        lk_menus_add_item(m, edit, CMD_DUPLICATE, "&Duplicate", 0, -1,
                          KEY('d'), LK_MOD_CTRL);
        lk_menus_add_item(m, edit, CMD_RENAME, "&Rename", 0, -1,
                          LK_KEY_F1 + 1, 0);
        lk_menus_add_item(m, edit, CMD_TRASH, "Move to T&rash", 0, -1,
                          LK_KEY_DELETE, 0);
    }
    lk_menus_add_item(m, edit, CMD_DELETE, "D&elete Permanently...", 0, -1,
                      LK_KEY_DELETE, LK_MOD_SHIFT);
    lk_menus_add_separator(m, edit);
    lk_menus_add_item(m, edit, CMD_SELECT_ALL, "Select &All", 0, -1, KEY('a'),
                      LK_MOD_CTRL);

    lk_menus_add_item(m, view, CMD_ICONS, "As &Icons", LK_MENU_RADIO, -1,
                      LK_KEY_1, LK_MOD_CTRL);
    lk_menus_add_item(m, view, CMD_LIST, "As &List", LK_MENU_RADIO, -1,
                      LK_KEY_1 + 1, LK_MOD_CTRL);
    lk_menus_add_separator(m, view);
    if (!t)
        lk_menus_add_item(m, view, CMD_HIDDEN, "Show &Hidden Files",
                          LK_MENU_CHECK, -1, KEY('h'), LK_MOD_CTRL);
    lk_menus_add_item(m, view, CMD_REFRESH, "&Refresh", 0, -1, KEY('r'),
                      LK_MOD_CTRL);

    if (!t) {
        lk_menus_add_item(m, gom, CMD_BACK, "&Back", 0, -1, LK_KEY_LEFT,
                          LK_MOD_ALT);
        lk_menus_add_item(m, gom, CMD_UP, "&Up", 0, -1, LK_KEY_UP,
                          LK_MOD_ALT);
        lk_menus_add_item(m, gom, CMD_HOME, "&Home Folder", 0, -1,
                          LK_KEY_HOME, LK_MOD_ALT);
        lk_menus_add_item(m, gom, CMD_GO_TRASH, "&Trash", 0, -1, 0, 0);
        lk_menus_add_separator(m, gom);
        lk_menus_add_item(m, gom, CMD_LOCATION, "&Location...", 0, -1,
                          KEY('l'), LK_MOD_CTRL);
    }

    int it = w->item_menu, sp = w->space_menu;
    if (t) {
        lk_menus_add_item(m, it, CMD_RESTORE, "&Restore", 0, -1, 0, 0);
        lk_menus_add_item(m, it, CMD_DELETE, "D&elete Permanently...", 0, -1,
                          0, 0);
        lk_menus_add_item(m, sp, CMD_EMPTY, "&Empty Trash...", 0, -1, 0, 0);
        lk_menus_add_separator(m, sp);
    } else {
        lk_menus_add_item(m, it, CMD_OPEN, "&Open", 0, -1, 0, 0);
        lk_menus_add_item(m, it, CMD_OPEN_NEW, "Open in New &Window", 0, -1,
                          0, 0);
        lk_menus_add_separator(m, it);
        lk_menus_add_item(m, it, CMD_CUT, "Cu&t", 0, -1, 0, 0);
        lk_menus_add_item(m, it, CMD_COPY, "&Copy", 0, -1, 0, 0);
        lk_menus_add_item(m, it, CMD_DUPLICATE, "&Duplicate", 0, -1, 0, 0);
        lk_menus_add_item(m, it, CMD_RENAME, "&Rename", 0, -1, 0, 0);
        lk_menus_add_separator(m, it);
        lk_menus_add_item(m, it, CMD_TRASH, "Move to T&rash", 0, -1, 0, 0);
        lk_menus_add_item(m, sp, CMD_NEW_FOLDER, "New &Folder", 0, -1, 0, 0);
        lk_menus_add_item(m, sp, CMD_PASTE, "&Paste", 0, -1, 0, 0);
        lk_menus_add_separator(m, sp);
    }
    lk_menus_add_item(m, sp, CMD_ICONS, "As &Icons", LK_MENU_RADIO, -1, 0, 0);
    lk_menus_add_item(m, sp, CMD_LIST, "As &List", LK_MENU_RADIO, -1, 0, 0);
    lk_menus_add_separator(m, sp);
    if (!t)
        lk_menus_add_item(m, sp, CMD_HIDDEN, "Show &Hidden Files",
                          LK_MENU_CHECK, -1, 0, 0);
    lk_menus_add_item(m, sp, CMD_REFRESH, "&Refresh", 0, -1, 0, 0);
    lkw_window_on_menu(w->win, command, w);
    return true;
}

static void picture_draw(lkw_widget *wd, lkw_painter *p)
{
    const fwin *w = ((picture *)wd)->w;
    lkw_image *img = icon_image(w->fs, w->nents ? UKD_ICON_TRASH_FULL
                                                : UKD_ICON_TRASH_EMPTY, true);
    if (img)
        lkw_draw_image(p, img, wd->rect.x, wd->rect.y);
}

/* ---- Windows ---------------------------------------------------------------------------- */

static void fwin_gone(lkw_widget *root, void *ud)
{
    (void)root;
    fwin *w = ud;
    files *fs = w->fs;
    for (fwin **p = &fs->wins; *p; p = &(*p)->next)
        if (*p == w) {
            *p = w->next;
            break;
        }
    if (w->timer)
        lkw_timer_remove(fs->app, w->timer);
    if (w->soon)
        lkw_timer_remove(fs->app, w->soon);
    free(w->select_after);
    if (fs->ask_from == w)
        fs->ask_from = NULL;
    for (int i = 0; i < w->nhistory; i++)
        free(w->history[i]);
    free_entries(w->ents, w->nents);
    free(w->vis);
    free(w->path);
    lk_menus_destroy(w->menus);
    free(w);
}

static bool fwin_build(fwin *w)
{
    lkw_widget *root = lkw_window_root(w->win);
    if (w->trash) {
        /* A heading with the can and the Trash's buttons. */
        lkw_widget *head = lkw_hbox_new(root, 10);
        if (!head)
            return false;
        lkw_container_set_padding(head, 8);
        picture *pic = (picture *)lkw_widget_new(&picture_class, head);
        if (!pic)
            return false;
        pic->w = w;
        w->picture = &pic->base;
        lkw_widget *col = lkw_vbox_new(head, 2);
        lkw_widget *t = lkw_label_new(col, "Trash");
        lkw_label_set_bold(t, true);
        lkw_label_set_justify(t, LKW_ALIGN_START);
        lkw_label_set_justify(lkw_label_new(col, "Items stay here until the "
                                                 "Trash is emptied."),
                              LKW_ALIGN_START);
        lkw_widget_set_stretch(col, 1, 0);
        lkw_widget_set_align(col, LKW_ALIGN_FILL, LKW_ALIGN_CENTER);
        w->restore = lkw_button_new(head, "Restore", on_restore, w);
        w->empty = lkw_button_new(head, "Empty Trash...", on_empty, w);
        if (!w->restore || !w->empty)
            return false;
        lkw_widget_set_align(w->restore, LKW_ALIGN_FILL, LKW_ALIGN_CENTER);
        lkw_widget_set_align(w->empty, LKW_ALIGN_FILL, LKW_ALIGN_CENTER);
        lkw_widget_set_tooltip(w->restore, "Put the selected items back "
                                           "where they were");
    }
    lkw_widget *bar = w->bar = lkw_hbox_new(root, 4);
    if (!bar)
        return false;
    lkw_container_set_padding(bar, 4);
    if (w->trash)
        lkw_widget_set_visible(bar, false);
    w->back = lkw_button_new(bar, "Back", on_back, w);
    w->up = lkw_button_new(bar, "Up", on_up, w);
    w->field = lkw_text_field_new(bar, "");
    if (!w->back || !w->up || !w->field)
        return false;
    lkw_widget_set_tooltip(w->back, "The folder shown before (Alt+Left)");
    lkw_widget_set_tooltip(w->up, "The folder this one is in (Alt+Up)");
    lkw_widget_set_tooltip(w->field, "Type a folder and press Return "
                                     "(Ctrl+L)");
    lkw_widget_set_stretch(w->field, 1, 0);
    lkw_text_field_on_activate(w->field, go_typed, w);

    w->icons_sv = lkw_scrolled_new(root);
    w->table_sv = lkw_scrolled_new(root);
    if (!w->icons_sv || !w->table_sv)
        return false;
    lkw_widget_set_stretch(w->icons_sv, 1, 1);
    lkw_widget_set_stretch(w->table_sv, 1, 1);
    lkw_scrolled_set_natural_size(w->icons_sv, 520, 300);
    lkw_scrolled_set_natural_size(w->table_sv, 520, 300);
    w->icons = lkw_icon_view_new(w->icons_sv, selection_changed, w);
    w->table = lkw_table_new(w->table_sv, NCOLS, true, selection_changed, w);
    if (!w->icons || !w->table)
        return false;
    lkw_icon_view_on_activate(w->icons, activated, w);
    lkw_icon_view_on_context(w->icons, context, w);
    if (!w->trash)
        lkw_icon_view_on_rename(w->icons, on_rename, w);
    lkw_table_set_column(w->table, COL_NAME, "Name", 0, LKW_TABLE_LEFT);
    if (w->trash) {
        lkw_table_set_column(w->table, COL_SIZE, "Original Location", 0,
                             LKW_TABLE_LEFT);
        lkw_table_set_column(w->table, COL_MODIFIED, "Deleted", 0,
                             LKW_TABLE_LEFT);
    } else {
        lkw_table_set_column(w->table, COL_SIZE, "Size", 0, LKW_TABLE_RIGHT);
        lkw_table_set_column(w->table, COL_MODIFIED, "Modified", 0,
                             LKW_TABLE_LEFT);
    }
    lkw_table_set_column(w->table, COL_TYPE, "Type", 0, LKW_TABLE_LEFT);
    lkw_table_on_activate(w->table, activated, w);
    lkw_table_on_context(w->table, context, w);
    lkw_widget_set_visible(w->list_view ? w->icons_sv : w->table_sv, false);

    lkw_widget *foot = lkw_hbox_new(root, 4);
    if (!foot)
        return false;
    lkw_container_set_padding(foot, 3);
    w->status = lkw_label_new(foot, "");
    if (!w->status)
        return false;
    lkw_widget_set_stretch(w->status, 1, 0);
    lkw_label_set_justify(w->status, LKW_ALIGN_START);
    return build_menus(w);
}

/* A window on the folder `full` (absolute, normalized; taken). */
static fwin *fwin_create(files *fs, char *full, const fwin *like,
                         const char *select, bool trash)
{
    entry *ents;
    int n;
    stamp st;
    if (!read_folder(fs, full, &ents, &n, &st)) {
        int err = errno;
        if (like)
            folder_error((fwin *)like, full, err);
        else
            fprintf(stderr, "ukiyoe-files: %s: %s\n", full, strerror(err));
        free(full);
        return NULL;
    }
    fwin *w = calloc(1, sizeof *w);
    lkw_window *win = w ? lkw_window_create(fs->app, "Files", 0, 0, NULL)
                        : NULL;
    if (!win || !lkw_widget_on_destroy(lkw_window_root(win), fwin_gone, w)) {
        if (win)
            lkw_window_destroy(win);
        free(w);
        free(full);
        free_entries(ents, n);
        return NULL;
    }
    w->fs = fs;
    w->win = win;
    w->path = full;
    w->st = st;
    w->ents = ents;
    w->nents = n;
    w->last_popup = -1;
    w->trash = trash;
    if (like && !like->trash) {
        w->list_view = like->list_view;
        w->show_hidden = like->show_hidden;
    }
    if (trash)
        w->list_view = w->show_hidden = true;
    w->next = fs->wins;
    fs->wins = w;
    if (!fwin_build(w)) {
        lkw_window_destroy(win);
        return NULL;
    }
    fill(w);
    int e = select ? find_entry(w, select) : -1;
    if (e >= 0)
        select_entries(w, &e, 1);
    show_place(w);
    lkw_widget_focus(view_of(w));
    w->timer = lkw_timer_add(fs->app, CHECK_MS, true, check_folder, w);
    return w;
}

/* A window showing `path` (absolute or relative to the current folder),
 * with like's view settings if given. NULL (with an error shown in like,
 * if given) when the folder cannot be read. */
static fwin *fwin_new(files *fs, const char *path, const fwin *like,
                      const char *select)
{
    char *cwd = NULL;
    if (path[0] != '/' && path[0] != '~') {
        size_t cap = 256;
        for (;;) {
            char *c = realloc(cwd, cap);
            if (!c)
                break;
            cwd = c;
            if (getcwd(cwd, cap) || errno != ERANGE || cap > (1u << 20))
                break;
            cap *= 2;
        }
    }
    char *full = resolve(cwd && cwd[0] == '/' ? cwd : "/", path);
    free(cwd);
    if (!full) {
        fprintf(stderr, "ukiyoe-files: out of memory\n");
        return NULL;
    }
    return fwin_create(fs, full, like, select, false);
}

/* The Trash window (made if it is missing; one is enough). */
static fwin *trash_window(files *fs, const fwin *like)
{
    for (fwin *w = fs->wins; w; w = w->next)
        if (w->trash)
            return w;
    if (!fs->trash[0] || !ukd_trash_ensure(fs->trash)) {
        if (like)
            tell((fwin *)like, LKW_MSG_ERROR, "Trash",
                 "There is no Trash: the home folder is not known or the "
                 "Trash cannot be made.");
        else
            fprintf(stderr, "ukiyoe-files: there is no Trash\n");
        return NULL;
    }
    char *full = xstrdup(fs->trash_files);
    return full ? fwin_create(fs, full, like, NULL, true) : NULL;
}

/* Open a window for an argument: a folder, or a file shown selected in
 * its folder. */
static fwin *open_arg(files *fs, const char *arg)
{
    struct stat st;
    if (stat(arg, &st) != 0 || S_ISDIR(st.st_mode))
        return fwin_new(fs, arg, NULL, NULL);
    /* The folder part as written, and the name after the last '/'. */
    const char *slash = strrchr(arg, '/');
    char *folder;
    if (!slash)
        folder = xstrdup(".");
    else if (slash == arg)
        folder = xstrdup("/");
    else {
        folder = malloc((size_t)(slash - arg) + 1);
        if (folder) {
            memcpy(folder, arg, (size_t)(slash - arg));
            folder[slash - arg] = '\0';
        }
    }
    fwin *w = folder ? fwin_new(fs, folder, NULL, slash ? slash + 1 : arg)
                     : NULL;
    free(folder);
    return w;
}

/* ---- Set-up ---------------------------------------------------------------------------- */

static void log_msg(void *ud, const char *source, uint32_t line, bool error,
                    const char *msg)
{
    (void)ud;
    if (line)
        fprintf(stderr, "ukiyoe-files: %s:%u: %s: %s\n", source, line,
                error ? "error" : "warning", msg);
    else
        fprintf(stderr, "ukiyoe-files: %s: %s: %s\n", source,
                error ? "error" : "warning", msg);
}

static bool files_init(files *fs, lkw_app *app, const char *display,
                       const char *types_path)
{
    memset(fs, 0, sizeof *fs);
    fs->app = app;
    fs->display = display;
    fs->run = run_detached;
    if (ukd_trash_dir(fs->trash, sizeof fs->trash))
        snprintf(fs->trash_files, sizeof fs->trash_files, "%s/files",
                 fs->trash);
    else
        fs->trash[0] = '\0';
    fs->ft = ukd_filetypes_load(types_path, UKIYOE_INSTALLED_FILETYPES,
                                log_msg, NULL);
    return fs->ft != NULL;
}

/* After the app is destroyed (which frees the windows and images). */
static void files_free(files *fs)
{
    if (fs->op) { /* the app, its windows and timers are gone already */
        ukd_job_free(fs->op->job);
        free(fs->op->dest);
        free_list(fs->op->then, fs->op->nthen);
        free(fs->op);
        fs->op = NULL;
    }
    free_list(fs->ask_near, fs->nask_near);
    free_list(fs->ask_far, fs->nask_far);
    fs->ask_near = fs->ask_far = NULL;
    free(fs->cut);
    fs->cut = NULL;
    ukd_filetypes_free(fs->ft);
    fs->ft = NULL;
}

#ifndef FILES_NO_MAIN

/* Open FOLDER, compare with the folder read directly, switch views. */
static bool selftest(files *fs, const char *folder)
{
    fwin *w = fwin_new(fs, folder, NULL, NULL);
    if (!w)
        return false;
    for (int i = 0; i < 10 && lkw_app_step(fs->app, 20) > 0; i++) {
    }
    bool ok = lkw_window_lk(w->win) != NULL;
    DIR *d = opendir(folder);
    int n = 0;
    struct dirent *de;
    while (d && (de = readdir(d)))
        n += de->d_name[0] != '.';
    if (d)
        closedir(d);
    ok = ok && d && n == w->nvis && lkw_icon_view_count(w->icons) == n;
    command(w->win, CMD_LIST, w);
    ok = ok && lkw_table_count(w->table) == n;
    for (int i = 0; i < 5 && lkw_app_step(fs->app, 20) > 0; i++) {
    }
    command(w->win, CMD_HIDDEN, w);
    ok = ok && lkw_table_count(w->table) == w->nents;
    command(w->win, CMD_CLOSE, w);
    for (int i = 0; i < 5 && lkw_app_step(fs->app, 20) > 0; i++) {
    }
    return ok && !fs->wins;
}

static int usage(void)
{
    fprintf(stderr, "usage: ukiyoe-files [--display NAME] [--filetypes PATH] "
                    "[FOLDER...]\n"
                    "       ukiyoe-files [--display NAME] --trash\n"
                    "       ukiyoe-files [--display NAME] --selftest FOLDER\n");
    return 2;
}

int main(int argc, char **argv)
{
    const char *display = NULL, *types = NULL;
    bool test = false, names_only = false, trash = false;
    /* Folders are moved to the front of argv as they are found. */
    int nf = 0;
    for (int i = 1; i < argc; i++) {
        if (names_only || argv[i][0] != '-' || !argv[i][1])
            argv[1 + nf++] = argv[i];
        else if (!strcmp(argv[i], "--"))
            names_only = true;
        else if (!strcmp(argv[i], "--display") && i + 1 < argc)
            display = argv[++i];
        else if (!strcmp(argv[i], "--filetypes") && i + 1 < argc)
            types = argv[++i];
        else if (!strcmp(argv[i], "--selftest"))
            test = true;
        else if (!strcmp(argv[i], "--trash"))
            trash = true;
        else
            return usage();
    }
    if (test && nf != 1)
        return usage();
    lkw_app *app = lkw_app_create(display, "ukiyoe-files");
    if (!app) {
        fprintf(stderr, "ukiyoe-files: cannot connect to the server\n");
        return 1;
    }
    static files fs;
    int rc = 0;
    if (!files_init(&fs, app, display, types)) {
        fprintf(stderr, "ukiyoe-files: out of memory\n");
        rc = 1;
    } else if (test) {
        bool ok = selftest(&fs, argv[1]);
        printf("ukiyoe-files: selftest %s\n", ok ? "ok" : "FAILED");
        rc = ok ? 0 : 1;
    } else {
        if (trash)
            trash_window(&fs, NULL);
        else if (!nf) {
            const char *home = getenv("HOME");
            open_arg(&fs, home && *home ? home : "/");
        }
        for (int i = 1; i <= nf; i++)
            open_arg(&fs, argv[i]);
        if (!fs.wins)
            rc = 1;
        else if (lkw_app_run(app) < 0) {
            fprintf(stderr, "ukiyoe-files: connection lost\n");
            rc = 1;
        }
    }
    lkw_app_destroy(app);
    files_free(&fs);
    return rc;
}

#endif /* FILES_NO_MAIN */
