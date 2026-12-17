/* SPDX-License-Identifier: MIT */
/*
 * ukd_fileops.c - copying, moving, deleting and the Trash, in steps.
 * See ukd_fileops.h.
 */
/* Nothing newer than POSIX.1-2001 is used. */
#define _POSIX_C_SOURCE 200112L

#include "ukd_fileops.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#define ITEM_COST   4096     /* bytes of budget an item costs */
#define CHUNK       65536    /* bytes copied per read */
#define ERRORS_KEPT 100

/* ---- Strings -------------------------------------------------------------------- */

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d)
        memcpy(d, s, n);
    return d;
}

static char *join(const char *folder, const char *name)
{
    size_t a = strlen(folder), b = strlen(name);
    bool slash = !(a && folder[a - 1] == '/');
    char *s = malloc(a + slash + b + 1);
    if (s) {
        memcpy(s, folder, a);
        if (slash)
            s[a] = '/';
        memcpy(s + a + slash, name, b + 1);
    }
    return s;
}

static const char *base_of(const char *path)
{
    const char *s = strrchr(path, '/');
    return s && s[1] ? s + 1 : path;
}

/* The folder part of an absolute path, malloc'd ("/" for "/x"). */
static char *folder_of(const char *path)
{
    const char *s = strrchr(path, '/');
    size_t n = s && s != path ? (size_t)(s - path) : 1;
    char *d = malloc(n + 1);
    if (d) {
        memcpy(d, path, n);
        d[n] = '\0';
    }
    return d;
}

/* Is `inner` the path `outer` or below it? */
static bool within(const char *inner, const char *outer)
{
    size_t n = strlen(outer);
    if (n == 1 && outer[0] == '/')
        return true;
    return !strncmp(inner, outer, n) && (inner[n] == '\0' || inner[n] == '/');
}

char *ukd_copy_name(const char *folder, const char *name, bool is_folder)
{
    const char *dot = is_folder ? NULL : strrchr(name, '.');
    if (dot == name)
        dot = NULL; /* ".profile" has no extension */
    size_t stem = dot ? (size_t)(dot - name) : strlen(name);
    const char *ext = dot ? dot : "";
    char *buf = malloc(stem + strlen(ext) + 32);
    if (!buf)
        return NULL;
    for (unsigned k = 1; k < 100000; k++) {
        memcpy(buf, name, stem);
        if (k == 1)
            snprintf(buf + stem, strlen(ext) + 32, " copy%s", ext);
        else
            snprintf(buf + stem, strlen(ext) + 32, " copy %u%s", k, ext);
        char *full = join(folder, buf);
        struct stat st;
        if (!full || lstat(full, &st) != 0) {
            free(buf);
            return full;
        }
        free(full);
    }
    free(buf);
    errno = EEXIST;
    return NULL;
}

/* ---- URIs ------------------------------------------------------------------------- */

static bool plain(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
           c == '~' || c == '/';
}

static char *escape(const char *prefix, const char *s)
{
    size_t p = strlen(prefix), n = strlen(s);
    char *d = malloc(p + n * 3 + 1);
    if (!d)
        return NULL;
    memcpy(d, prefix, p);
    char *o = d + p;
    for (const unsigned char *q = (const unsigned char *)s; *q; q++) {
        if (plain(*q))
            *o++ = (char)*q;
        else {
            static const char hex[] = "0123456789ABCDEF";
            *o++ = '%';
            *o++ = hex[*q >> 4];
            *o++ = hex[*q & 15];
        }
    }
    *o = '\0';
    return d;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* %XX decoded; NULL for a bad escape or an escaped NUL. */
static char *unescape(const char *s, size_t n)
{
    char *d = malloc(n + 1), *o = d;
    if (!d)
        return NULL;
    for (size_t i = 0; i < n; i++) {
        if (s[i] != '%') {
            *o++ = s[i];
            continue;
        }
        if (i + 2 >= n) {
            free(d);
            return NULL;
        }
        int a = hexval((unsigned char)s[i + 1]), b = hexval((unsigned char)s[i + 2]);
        if (a < 0 || b < 0 || (a == 0 && b == 0)) {
            free(d);
            return NULL;
        }
        *o++ = (char)(a * 16 + b);
        i += 2;
    }
    *o = '\0';
    return d;
}

char *ukd_path_to_uri(const char *path)
{
    return escape("file://", path);
}

char *ukd_uri_to_path(const char *uri)
{
    if (strncmp(uri, "file://", 7))
        return NULL;
    const char *p = uri + 7;
    if (!strncmp(p, "localhost/", 10))
        p += 9;
    if (*p != '/')
        return NULL;
    return unescape(p, strlen(p));
}

void ukd_paths_free(char **paths, size_t n)
{
    for (size_t i = 0; i < n; i++)
        free(paths[i]);
    free(paths);
}

char **ukd_uri_list_parse(const char *text, size_t *n)
{
    *n = 0;
    char **out = NULL;
    size_t cap = 0;
    for (const char *s = text; *s;) {
        const char *e = strchr(s, '\n');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        size_t l = len;
        while (l && (s[l - 1] == '\r' || s[l - 1] == ' ' || s[l - 1] == '\t'))
            l--;
        char *line = malloc(l + 1);
        if (!line)
            break;
        memcpy(line, s, l);
        line[l] = '\0';
        char *path = NULL;
        if (line[0] == '/')
            path = xstrdup(line);
        else if (line[0] != '#')
            path = ukd_uri_to_path(line);
        free(line);
        if (path) {
            if (*n == cap) {
                size_t nc = cap ? cap * 2 : 8;
                char **no = realloc(out, nc * sizeof *no);
                if (!no) {
                    free(path);
                    break;
                }
                out = no;
                cap = nc;
            }
            out[(*n)++] = path;
        }
        s += len + (e != NULL);
    }
    if (!*n) {
        free(out);
        return NULL;
    }
    return out;
}

/* ---- The Trash ------------------------------------------------------------------- */

char *ukd_trash_dir(char *buf, size_t cap)
{
    const char *x = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    int n;
    if (x && x[0] == '/')
        n = snprintf(buf, cap, "%s/Trash", x);
    else if (home && home[0] == '/')
        n = snprintf(buf, cap, "%s/.local/share/Trash", home);
    else
        return NULL;
    return n > 0 && (size_t)n < cap ? buf : NULL;
}

/* The device of path, or of the nearest folder above it that exists. */
static bool device_of(const char *path, dev_t *dev)
{
    char *p = xstrdup(path);
    struct stat st;
    while (p) {
        if (stat(p, &st) == 0) {
            *dev = st.st_dev;
            free(p);
            return true;
        }
        if (!strcmp(p, "/"))
            break;
        char *up = folder_of(p);
        free(p);
        p = up;
    }
    free(p);
    return false;
}

int ukd_trash_check(const char *trash, const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return errno;
    if (within(trash, path))
        return EINVAL;
    dev_t dev;
    if (!device_of(trash, &dev))
        return ENOENT;
    return st.st_dev == dev ? 0 : EXDEV;
}

static bool mkdirs(const char *path, mode_t mode)
{
    struct stat st;
    if (stat(path, &st) == 0)
        return S_ISDIR(st.st_mode) || (errno = ENOTDIR, false);
    char *up = folder_of(path);
    bool ok = up && (strcmp(up, path) == 0 || mkdirs(up, mode));
    free(up);
    if (!ok)
        return false;
    return mkdir(path, mode) == 0 || errno == EEXIST;
}

bool ukd_trash_ensure(const char *trash)
{
    char *files = join(trash, "files"), *info = join(trash, "info");
    bool ok = files && info && mkdirs(files, 0700) && mkdirs(info, 0700);
    free(files);
    free(info);
    return ok;
}

/* Write the .trashinfo for `path` under a free name, then move the item
 * into files/. 0 or an errno. The name used goes to *name (malloc'd). */
static int trash_put(const char *trash, const char *path, char **name)
{
    char *files = join(trash, "files"), *info = join(trash, "info");
    int err = 0;
    if (!files || !info) {
        err = ENOMEM;
        goto out;
    }
    if (!mkdirs(files, 0700) || !mkdirs(info, 0700)) {
        err = errno;
        goto out;
    }
    const char *base = base_of(path);
    char *esc = escape("", path);
    time_t now = time(NULL);
    struct tm tm;
    char date[32] = "";
    if (localtime_r(&now, &tm))
        strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%S", &tm);
    err = EEXIST;
    for (unsigned k = 1; esc && k < 100000 && err == EEXIST; k++) {
        char nm[512];
        if (k == 1)
            snprintf(nm, sizeof nm, "%s", base);
        else
            snprintf(nm, sizeof nm, "%s.%u", base, k);
        char inf[600];
        snprintf(inf, sizeof inf, "%s.trashinfo", nm);
        char *ip = join(info, inf), *fp = join(files, nm);
        struct stat st;
        if (!ip || !fp) {
            err = ENOMEM;
        } else if (lstat(fp, &st) == 0) {
            err = EEXIST;
        } else {
            int fd = open(ip, O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (fd < 0) {
                err = errno;
            } else {
                FILE *f = fdopen(fd, "w");
                bool ok = f && fprintf(f, "[Trash Info]\nPath=%s\n"
                                          "DeletionDate=%s\n", esc, date) > 0;
                ok = f ? fclose(f) == 0 && ok : (close(fd), false);
                if (!ok)
                    err = EIO;
                else if (rename(path, fp) != 0)
                    err = errno;
                else {
                    err = 0;
                    *name = xstrdup(nm);
                }
                if (err)
                    unlink(ip);
            }
        }
        free(ip);
        free(fp);
    }
    if (!esc)
        err = ENOMEM;
    free(esc);
out:
    free(files);
    free(info);
    return err;
}

/* The Path= and DeletionDate= of a .trashinfo file. */
static void read_info(const char *file, char **path, char **date)
{
    *path = *date = NULL;
    FILE *f = fopen(file, "r");
    if (!f)
        return;
    char line[8192];
    bool in = false;
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';
        if (line[0] == '[') {
            in = !strcmp(line, "[Trash Info]");
            continue;
        }
        if (!in)
            continue;
        if (!strncmp(line, "Path=", 5) && !*path) {
            char *p = unescape(line + 5, n - 5);
            if (p && p[0] == '/')
                *path = p;
            else
                free(p);
        } else if (!strncmp(line, "DeletionDate=", 13) && !*date &&
                   n >= 13 + 16) {
            char *d = malloc(17);
            if (d) {
                memcpy(d, line + 13, 16);
                d[16] = '\0';
                if (d[10] == 'T')
                    d[10] = ' ';
                *date = d;
            }
        }
    }
    fclose(f);
}

static int item_cmp(const void *a, const void *b)
{
    return strcmp(((const ukd_trash_item *)a)->name,
                  ((const ukd_trash_item *)b)->name);
}

ukd_trash_item *ukd_trash_list(const char *trash, size_t *n)
{
    *n = 0;
    char *files = join(trash, "files"), *info = join(trash, "info");
    DIR *d = files ? opendir(files) : NULL;
    ukd_trash_item *items = NULL;
    size_t cap = 0;
    struct dirent *de;
    while (d && info && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        if (*n == cap) {
            size_t nc = cap ? cap * 2 : 16;
            ukd_trash_item *ni = realloc(items, nc * sizeof *ni);
            if (!ni)
                break;
            items = ni;
            cap = nc;
        }
        ukd_trash_item *it = &items[*n];
        it->name = xstrdup(de->d_name);
        if (!it->name)
            break;
        char inf[600];
        snprintf(inf, sizeof inf, "%s.trashinfo", de->d_name);
        char *ip = join(info, inf);
        if (ip)
            read_info(ip, &it->path, &it->date);
        else
            it->path = it->date = NULL;
        free(ip);
        (*n)++;
    }
    if (d)
        closedir(d);
    free(files);
    free(info);
    if (*n)
        qsort(items, *n, sizeof *items, item_cmp);
    else {
        free(items);
        items = NULL;
    }
    return items;
}

void ukd_trash_list_free(ukd_trash_item *items, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        free(items[i].name);
        free(items[i].path);
        free(items[i].date);
    }
    free(items);
}

/* ---- Jobs ------------------------------------------------------------------------ */

typedef enum {
    K_START,     /* start a path's work, going to dst (after a replace) */
    K_TOP_DONE,  /* after its work: results, deleting a moved original */
    K_COPY,      /* copy src to dst */
    K_DIR_END,   /* a copied folder's mode and times */
    K_DELETE,    /* delete src */
    K_RMDIR      /* remove the emptied folder src */
} kind;

typedef struct task {
    kind   k;
    char  *src, *dst;
    size_t top;
    mode_t mode;
    time_t atime, mtime;
    bool   moved_by_copy; /* K_TOP_DONE: delete src if all went well */
} task;

typedef struct top {
    char   *path;    /* as given (RESTORE: the item in files/) */
    char   *result;
    bool    tainted; /* something under it failed */
    double  bytes, items; /* measured */
} top;

struct ukd_job {
    ukd_op     op;
    char      *dest, *trash;
    top       *tops;
    size_t     ntops;
    ukd_clash  policy, once;
    bool       cancelled, done, measured;
    /* measuring */
    char     **scan;
    size_t    *scan_top, nscan, scap, scan_next_top;
    /* working */
    task      *tasks;
    size_t     ntasks, tcap;
    size_t     next_top;
    /* the file being copied */
    int        in, out;
    char      *out_path;
    task       cur;
    bool       copying;
    /* clash */
    bool       clash;
    char      *clash_src, *clash_dst;
    /* progress */
    double     total, done_amount;
    char      *current;
    char      *errors[ERRORS_KEPT];
    size_t     nerrors;
    char      *buf;
};

static void add_error(ukd_job *j, size_t t, const char *path, int err)
{
    if (t < j->ntops)
        j->tops[t].tainted = true;
    if (j->nerrors < ERRORS_KEPT) {
        const char *why = strerror(err);
        size_t n = strlen(path) + strlen(why) + 3;
        char *s = malloc(n);
        if (s)
            snprintf(s, n, "%s: %s", path, why);
        j->errors[j->nerrors] = s;
    }
    j->nerrors++;
}

static void add_error_text(ukd_job *j, size_t t, const char *path,
                           const char *why)
{
    if (t < j->ntops)
        j->tops[t].tainted = true;
    if (j->nerrors < ERRORS_KEPT) {
        size_t n = strlen(path) + strlen(why) + 3;
        char *s = malloc(n);
        if (s)
            snprintf(s, n, "%s: %s", path, why);
        j->errors[j->nerrors] = s;
    }
    j->nerrors++;
}

static bool push(ukd_job *j, kind k, const char *src, const char *dst,
                 size_t t)
{
    if (j->ntasks == j->tcap) {
        size_t nc = j->tcap ? j->tcap * 2 : 32;
        task *nt = realloc(j->tasks, nc * sizeof *nt);
        if (!nt)
            return false;
        j->tasks = nt;
        j->tcap = nc;
    }
    task *x = &j->tasks[j->ntasks];
    memset(x, 0, sizeof *x);
    x->k = k;
    x->top = t;
    x->src = src ? xstrdup(src) : NULL;
    x->dst = dst ? xstrdup(dst) : NULL;
    if ((src && !x->src) || (dst && !x->dst)) {
        free(x->src);
        free(x->dst);
        return false;
    }
    j->ntasks++;
    return true;
}

static void task_free(task *t)
{
    free(t->src);
    free(t->dst);
    t->src = t->dst = NULL;
}

ukd_job *ukd_job_new(ukd_op op, const char *const *paths, size_t n,
                     const char *dest, const char *trash)
{
    if (!n || ((op == UKD_OP_COPY || op == UKD_OP_MOVE) && !dest) ||
        ((op == UKD_OP_TRASH || op == UKD_OP_RESTORE) && !trash))
        return NULL;
    ukd_job *j = calloc(1, sizeof *j);
    if (!j)
        return NULL;
    j->op = op;
    j->in = j->out = -1;
    j->tops = calloc(n, sizeof *j->tops);
    j->buf = malloc(CHUNK);
    j->dest = dest ? xstrdup(dest) : NULL;
    j->trash = trash ? xstrdup(trash) : NULL;
    j->current = xstrdup("");
    bool ok = j->tops && j->buf && (!dest || j->dest) && (!trash || j->trash)
              && j->current;
    for (size_t i = 0; ok && i < n; i++) {
        if (!paths[i] || !*paths[i])
            ok = false;
        else if (op == UKD_OP_RESTORE) {
            char *files = join(trash, "files");
            j->tops[i].path = files ? join(files, paths[i]) : NULL;
            free(files);
        } else
            j->tops[i].path = xstrdup(paths[i]);
        ok = ok && j->tops[i].path;
        j->ntops = i + 1;
    }
    if (!ok) {
        ukd_job_free(j);
        return NULL;
    }
    /* Moving to the Trash and restoring are renames: count items. */
    j->measured = op == UKD_OP_TRASH || op == UKD_OP_RESTORE;
    for (size_t i = 0; j->measured && i < n; i++)
        j->tops[i].items = 1;
    j->total = j->measured ? (double)n * ITEM_COST : 0;
    return j;
}

static void close_copy(ukd_job *j, bool remove_partial)
{
    if (j->in >= 0)
        close(j->in);
    if (j->out >= 0)
        close(j->out);
    if (remove_partial && j->out_path)
        unlink(j->out_path);
    j->in = j->out = -1;
    free(j->out_path);
    j->out_path = NULL;
    if (j->copying)
        task_free(&j->cur);
    j->copying = false;
}

void ukd_job_free(ukd_job *j)
{
    if (!j)
        return;
    close_copy(j, true);
    for (size_t i = 0; i < j->ntops; i++) {
        free(j->tops[i].path);
        free(j->tops[i].result);
    }
    free(j->tops);
    for (size_t i = 0; i < j->nscan; i++)
        free(j->scan[i]);
    free(j->scan);
    free(j->scan_top);
    for (size_t i = 0; i < j->ntasks; i++)
        task_free(&j->tasks[i]);
    free(j->tasks);
    for (size_t i = 0; i < j->nerrors && i < ERRORS_KEPT; i++)
        free(j->errors[i]);
    free(j->clash_src);
    free(j->clash_dst);
    free(j->current);
    free(j->dest);
    free(j->trash);
    free(j->buf);
    free(j);
}

ukd_op ukd_job_op(const ukd_job *j) { return j->op; }
void ukd_job_set_clash(ukd_job *j, ukd_clash how) { j->policy = how; }
const char *ukd_job_clash_source(const ukd_job *j)
{
    return j->clash ? j->clash_src : NULL;
}
const char *ukd_job_clash_target(const ukd_job *j)
{
    return j->clash ? j->clash_dst : NULL;
}
bool ukd_job_cancelled(const ukd_job *j) { return j->cancelled; }
const char *ukd_job_current(const ukd_job *j) { return j->current; }
size_t ukd_job_count(const ukd_job *j) { return j->ntops; }
const char *ukd_job_result(const ukd_job *j, size_t i)
{
    return i < j->ntops ? j->tops[i].result : NULL;
}
size_t ukd_job_error_count(const ukd_job *j) { return j->nerrors; }
const char *ukd_job_error(const ukd_job *j, size_t i)
{
    return i < j->nerrors && i < ERRORS_KEPT && j->errors[i] ? j->errors[i]
                                                             : "";
}

double ukd_job_progress(const ukd_job *j)
{
    if (j->done)
        return 1;
    if (!j->measured || j->total <= 0)
        return 0;
    double p = j->done_amount / j->total;
    return p < 0 ? 0 : p > 1 ? 1 : p;
}

void ukd_job_resolve(ukd_job *j, ukd_clash how, bool for_all)
{
    if (!j->clash || how == UKD_CLASH_ASK)
        return;
    j->clash = false;
    j->once = how;
    if (for_all)
        j->policy = how;
}

void ukd_job_cancel(ukd_job *j)
{
    if (j->done)
        return;
    j->cancelled = true;
    j->clash = false;
    close_copy(j, true);
    for (size_t i = 0; i < j->ntasks; i++)
        task_free(&j->tasks[i]);
    j->ntasks = 0;
    j->done = true;
}

static void set_current(ukd_job *j, const char *path)
{
    char *c = xstrdup(path);
    if (c) {
        free(j->current);
        j->current = c;
    }
}

/* ---- Measuring ---------------------------------------------------------------------- */

static bool scan_push(ukd_job *j, const char *path, size_t t)
{
    if (j->nscan == j->scap) {
        size_t nc = j->scap ? j->scap * 2 : 32;
        char **ns = realloc(j->scan, nc * sizeof *ns);
        if (!ns)
            return false;
        j->scan = ns;
        size_t *nt = realloc(j->scan_top, nc * sizeof *nt);
        if (!nt)
            return false;
        j->scan_top = nt;
        j->scap = nc;
    }
    char *p = xstrdup(path);
    if (!p)
        return false;
    j->scan[j->nscan] = p;
    j->scan_top[j->nscan++] = t;
    return true;
}

/* Measure up to `count` items. True when measuring is over. */
static bool measure(ukd_job *j, size_t count)
{
    while (count) {
        if (!j->nscan) {
            if (j->scan_next_top == j->ntops)
                break;
            size_t t = j->scan_next_top++;
            if (!scan_push(j, j->tops[t].path, t))
                break;
            continue;
        }
        char *p = j->scan[--j->nscan];
        size_t t = j->scan_top[j->nscan];
        count--;
        struct stat st;
        if (lstat(p, &st) == 0) {
            j->tops[t].items++;
            if (S_ISREG(st.st_mode))
                j->tops[t].bytes += (double)st.st_size;
            DIR *d = S_ISDIR(st.st_mode) ? opendir(p) : NULL;
            struct dirent *de;
            while (d && (de = readdir(d))) {
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                    continue;
                char *c = join(p, de->d_name);
                if (c)
                    scan_push(j, c, t);
                free(c);
            }
            if (d)
                closedir(d);
        }
        free(p);
    }
    if (j->nscan || j->scan_next_top < j->ntops)
        return false;
    j->total = 0;
    for (size_t i = 0; i < j->ntops; i++)
        j->total += j->tops[i].bytes + j->tops[i].items * ITEM_COST;
    j->measured = true;
    return true;
}

/* ---- Working ------------------------------------------------------------------------- */

static void finish_top_amount(ukd_job *j, size_t t)
{
    /* A rename or a skip does a whole item's measured work at once. */
    j->done_amount += j->tops[t].bytes + j->tops[t].items * ITEM_COST;
}

/* The work for top item t going to dst (after any clash is settled). */
static void start_top_work(ukd_job *j, size_t t, const char *dst)
{
    const char *src = j->tops[t].path;
    switch (j->op) {
    case UKD_OP_COPY:
        push(j, K_TOP_DONE, src, dst, t);
        push(j, K_COPY, src, dst, t);
        break;
    case UKD_OP_MOVE:
    case UKD_OP_RESTORE: {
        if (j->op == UKD_OP_RESTORE) {
            char *up = folder_of(dst);
            if (!up || !mkdirs(up, 0777)) {
                add_error(j, t, dst, up ? errno : ENOMEM);
                free(up);
                return;
            }
            free(up);
        }
        if (rename(src, dst) == 0) {
            finish_top_amount(j, t);
            push(j, K_TOP_DONE, src, dst, t);
        } else if (errno == EXDEV) {
            if (push(j, K_TOP_DONE, src, dst, t))
                j->tasks[j->ntasks - 1].moved_by_copy = true;
            push(j, K_COPY, src, dst, t);
        } else
            add_error(j, t, src, errno);
        break;
    }
    default:
        break;
    }
}

static void do_top(ukd_job *j, size_t t)
{
    const char *src = j->tops[t].path;
    set_current(j, src);
    struct stat st, dt;
    if (lstat(src, &st) != 0) {
        add_error(j, t, src, errno);
        return;
    }
    if (j->op == UKD_OP_DELETE) {
        push(j, K_TOP_DONE, src, NULL, t);
        push(j, K_DELETE, src, NULL, t);
        return;
    }
    if (j->op == UKD_OP_TRASH) {
        char *name = NULL;
        int err = ukd_trash_check(j->trash, src);
        if (!err)
            err = trash_put(j->trash, src, &name);
        if (err == EINVAL)
            add_error_text(j, t, src, "it holds the Trash");
        else if (err)
            add_error(j, t, src, err);
        else
            j->tops[t].result = name;
        j->done_amount += ITEM_COST;
        return;
    }
    char *dst;
    if (j->op == UKD_OP_RESTORE) {
        char *files = join(j->trash, "files"), *info = join(j->trash, "info");
        char inf[600];
        snprintf(inf, sizeof inf, "%s.trashinfo", base_of(src));
        char *ip = info ? join(info, inf) : NULL;
        char *date = NULL;
        dst = NULL;
        if (ip)
            read_info(ip, &dst, &date);
        free(date);
        free(ip);
        free(files);
        free(info);
        if (!dst) {
            add_error_text(j, t, base_of(src),
                           "where it came from is not known");
            return;
        }
    } else {
        if (S_ISDIR(st.st_mode) && within(j->dest, src)) {
            add_error_text(j, t, src, j->op == UKD_OP_COPY
                               ? "a folder cannot be copied into itself"
                               : "a folder cannot be moved into itself");
            return;
        }
        dst = join(j->dest, base_of(src));
    }
    if (!dst) {
        add_error(j, t, src, ENOMEM);
        return;
    }
    if (lstat(dst, &dt) == 0) {
        bool self = dt.st_dev == st.st_dev && dt.st_ino == st.st_ino;
        ukd_clash how = j->policy;
        if (self)
            how = j->op == UKD_OP_COPY ? UKD_CLASH_KEEP_BOTH
                                       : UKD_CLASH_SKIP;
        else if (j->once != UKD_CLASH_ASK) {
            how = j->once;
            j->once = UKD_CLASH_ASK;
        }
        if (how == UKD_CLASH_ASK) {
            /* Ask, then come back to this item. */
            free(j->clash_src);
            free(j->clash_dst);
            j->clash_src = xstrdup(src);
            j->clash_dst = dst;
            j->clash = true;
            j->next_top = t; /* again */
            return;
        }
        if (how == UKD_CLASH_SKIP) {
            if (self)
                j->tops[t].result = xstrdup(src);
            finish_top_amount(j, t);
            free(dst);
            return;
        }
        if (how == UKD_CLASH_KEEP_BOTH) {
            char *folder = folder_of(dst);
            char *nd = folder ? ukd_copy_name(folder, base_of(dst),
                                              S_ISDIR(st.st_mode))
                              : NULL;
            free(folder);
            free(dst);
            if (!nd) {
                add_error(j, t, src, errno ? errno : ENOMEM);
                return;
            }
            dst = nd;
        } else { /* replace */
            if (within(src, dst)) {
                add_error_text(j, t, dst, "it holds the item replacing it");
                free(dst);
                return;
            }
            /* Delete what is there, then start (a stack: pushed in
             * reverse). */
            push(j, K_START, NULL, dst, t);
            push(j, K_DELETE, dst, NULL, t);
            free(dst);
            return;
        }
    }
    start_top_work(j, t, dst);
    free(dst);
}

static void do_copy(ukd_job *j, task *x)
{
    struct stat st;
    set_current(j, x->src);
    j->done_amount += ITEM_COST;
    if (lstat(x->src, &st) != 0) {
        add_error(j, x->top, x->src, errno);
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(x->dst, 0700) != 0) {
            add_error(j, x->top, x->dst, errno);
            return;
        }
        DIR *d = opendir(x->src);
        if (!d) {
            add_error(j, x->top, x->src, errno);
            rmdir(x->dst);
            return;
        }
        if (push(j, K_DIR_END, NULL, x->dst, x->top)) {
            task *e = &j->tasks[j->ntasks - 1];
            e->mode = st.st_mode & 07777;
            e->atime = st.st_atime;
            e->mtime = st.st_mtime;
        }
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            char *s = join(x->src, de->d_name), *t = join(x->dst, de->d_name);
            if (!s || !t || !push(j, K_COPY, s, t, x->top))
                add_error(j, x->top, x->src, ENOMEM);
            free(s);
            free(t);
        }
        closedir(d);
    } else if (S_ISLNK(st.st_mode)) {
        char target[4096];
        ssize_t n = readlink(x->src, target, sizeof target - 1);
        if (n < 0) {
            add_error(j, x->top, x->src, errno);
            return;
        }
        target[n] = '\0';
        if (symlink(target, x->dst) != 0)
            add_error(j, x->top, x->dst, errno);
    } else if (S_ISREG(st.st_mode)) {
        j->in = open(x->src, O_RDONLY);
        if (j->in < 0) {
            add_error(j, x->top, x->src, errno);
            return;
        }
        j->out = open(x->dst, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (j->out < 0) {
            add_error(j, x->top, x->dst, errno);
            close(j->in);
            j->in = -1;
            return;
        }
        j->out_path = xstrdup(x->dst);
        j->cur = *x;
        j->cur.mode = st.st_mode & 0777;
        j->cur.atime = st.st_atime;
        j->cur.mtime = st.st_mtime;
        x->src = x->dst = NULL; /* now j->cur's */
        j->copying = true;
    } else if (S_ISFIFO(st.st_mode)) {
        if (mkfifo(x->dst, st.st_mode & 0777) != 0)
            add_error(j, x->top, x->dst, errno);
    } else
        add_error_text(j, x->top, x->src, "special files are not copied");
}

/* Copy up to budget bytes of the open file; true when it is done. */
static bool copy_some(ukd_job *j, size_t *budget)
{
    for (;;) {
        ssize_t n = read(j->in, j->buf, *budget < CHUNK ? *budget : CHUNK);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            add_error(j, j->cur.top, j->cur.src, errno);
            close_copy(j, true);
            return true;
        }
        if (n == 0)
            break;
        for (ssize_t off = 0; off < n;) {
            ssize_t w = write(j->out, j->buf + off, (size_t)(n - off));
            if (w < 0 && errno == EINTR)
                continue;
            if (w < 0) {
                add_error(j, j->cur.top, j->cur.dst, errno);
                close_copy(j, true);
                return true;
            }
            off += w;
        }
        j->done_amount += (double)n;
        *budget = (size_t)n >= *budget ? 0 : *budget - (size_t)n;
        if (!*budget)
            return false;
    }
    /* Finished: mode and times as the original's. */
    int out = j->out;
    j->out = -1;
    if (fchmod(out, j->cur.mode) != 0 || close(out) != 0) {
        add_error(j, j->cur.top, j->cur.dst, errno);
        if (j->out_path)
            unlink(j->out_path);
    } else {
        struct utimbuf u = { j->cur.atime, j->cur.mtime };
        utime(j->cur.dst, &u);
    }
    close_copy(j, false);
    return true;
}

static void do_delete(ukd_job *j, task *x)
{
    struct stat st;
    set_current(j, x->src);
    j->done_amount += ITEM_COST;
    if (lstat(x->src, &st) != 0) {
        if (errno != ENOENT)
            add_error(j, x->top, x->src, errno);
        return;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (unlink(x->src) != 0)
            add_error(j, x->top, x->src, errno);
        return;
    }
    /* A read-only folder must be writable to empty it. */
    if ((st.st_mode & S_IRWXU) != S_IRWXU)
        chmod(x->src, (st.st_mode & 07777) | S_IRWXU);
    DIR *d = opendir(x->src);
    if (!d) {
        add_error(j, x->top, x->src, errno);
        return;
    }
    push(j, K_RMDIR, x->src, NULL, x->top);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        char *s = join(x->src, de->d_name);
        if (!s || !push(j, K_DELETE, s, NULL, x->top))
            add_error(j, x->top, x->src, ENOMEM);
        free(s);
    }
    closedir(d);
}

static void do_top_done(ukd_job *j, task *x)
{
    top *t = &j->tops[x->top];
    if (j->op == UKD_OP_DELETE) {
        if (!t->tainted)
            t->result = xstrdup(t->path);
        return;
    }
    if (t->tainted) {
        if (x->moved_by_copy)
            add_error_text(j, x->top, t->path,
                           "kept, since not all of it could be copied");
        return;
    }
    t->result = xstrdup(x->dst);
    if (j->op == UKD_OP_RESTORE) {
        char *info = join(j->trash, "info");
        char inf[600];
        snprintf(inf, sizeof inf, "%s.trashinfo", base_of(t->path));
        char *ip = info ? join(info, inf) : NULL;
        if (ip)
            unlink(ip);
        free(ip);
        free(info);
    }
    if (x->moved_by_copy)
        push(j, K_DELETE, t->path, NULL, x->top);
}

ukd_job_state ukd_job_step(ukd_job *j, size_t budget)
{
    if (j->done)
        return UKD_JOB_DONE;
    if (j->clash)
        return UKD_JOB_CLASH;
    if (budget < ITEM_COST)
        budget = ITEM_COST;
    if (!j->measured) {
        measure(j, budget / ITEM_COST);
        return UKD_JOB_RUNNING;
    }
    while (budget) {
        if (j->copying) {
            if (!copy_some(j, &budget))
                return UKD_JOB_RUNNING;
            continue;
        }
        if (j->ntasks) {
            task x = j->tasks[--j->ntasks];
            budget = budget > ITEM_COST ? budget - ITEM_COST : 0;
            switch (x.k) {
            case K_COPY: do_copy(j, &x); break;
            case K_DIR_END: {
                chmod(x.dst, x.mode);
                struct utimbuf u = { x.atime, x.mtime };
                utime(x.dst, &u);
                break;
            }
            case K_DELETE: do_delete(j, &x); break;
            case K_RMDIR:
                if (rmdir(x.src) != 0)
                    add_error(j, x.top, x.src, errno);
                break;
            case K_TOP_DONE: do_top_done(j, &x); break;
            case K_START: start_top_work(j, x.top, x.dst); break;
            }
            task_free(&x);
            continue;
        }
        if (j->next_top == j->ntops) {
            j->done = true;
            set_current(j, "");
            return UKD_JOB_DONE;
        }
        budget = budget > ITEM_COST ? budget - ITEM_COST : 0;
        size_t t = j->next_top++;
        do_top(j, t);
        if (j->clash)
            return UKD_JOB_CLASH;
    }
    return UKD_JOB_RUNNING;
}
