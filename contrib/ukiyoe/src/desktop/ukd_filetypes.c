/* SPDX-License-Identifier: MIT */
/*
 * ukd_filetypes.c - reading filetypes files and matching files to types.
 */
/* Nothing newer than POSIX.1-2001 is used. */
#define _POSIX_C_SOURCE 200112L

#include "ukd_filetypes.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "ukd_icons.h"

typedef struct {
    ukd_type pub;
    char   **names;   /* patterns */
    uint32_t nnames;
} ft_type;

struct ukd_filetypes {
    ft_type *types;
    uint32_t n, cap;
    char   **sources; /* the source names types point to */
    uint32_t nsources;
};

static const ukd_type fallback_folder = {
    "Folder", "Folder", "folder", NULL, UKD_KIND_FOLDER, "(built-in)", 0
};
static const ukd_type fallback_special = {
    "Special", "Special file", "document", NULL, UKD_KIND_SPECIAL,
    "(built-in)", 0
};
static const ukd_type fallback_document = {
    "Document", "Document", "document", NULL, UKD_KIND_FILE, "(built-in)", 0
};

static char *dup_str(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d)
        memcpy(d, s, n);
    return d;
}

static void type_free(ft_type *t)
{
    free((char *)t->pub.name);
    free((char *)t->pub.label);
    free((char *)t->pub.icon);
    free((char *)t->pub.open);
    for (uint32_t i = 0; i < t->nnames; i++)
        free(t->names[i]);
    free(t->names);
}

ukd_filetypes *ukd_filetypes_new(void)
{
    return calloc(1, sizeof(ukd_filetypes));
}

void ukd_filetypes_free(ukd_filetypes *ft)
{
    if (!ft)
        return;
    for (uint32_t i = 0; i < ft->n; i++)
        type_free(&ft->types[i]);
    free(ft->types);
    for (uint32_t i = 0; i < ft->nsources; i++)
        free(ft->sources[i]);
    free(ft->sources);
    free(ft);
}

uint32_t ukd_filetypes_count(const ukd_filetypes *ft)
{
    return ft ? ft->n : 0;
}

const ukd_type *ukd_filetypes_get(const ukd_filetypes *ft, uint32_t i)
{
    return ft && i < ft->n ? &ft->types[i].pub : NULL;
}

/* ---- Reading ------------------------------------------------------------- */

typedef struct {
    const char *source;
    ukd_log_fn  log;
    void       *ud;
    uint32_t    errors;
    uint32_t    line;
} reader;

static void say(reader *r, uint32_t line, bool error, const char *fmt, ...)
{
    if (error)
        r->errors++;
    if (!r->log || (error && r->errors > UKD_FT_ERRORS_MAX))
        return;
    char msg[512];
    if (error && r->errors == UKD_FT_ERRORS_MAX) {
        snprintf(msg, sizeof msg, "too many errors; giving up");
    } else {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof msg, fmt, ap);
        va_end(ap);
    }
    r->log(r->ud, r->source, line, error, msg);
}

/* One logical line's tokens. Quoted tokens are never keywords or
 * braces. */
#define TOKENS_MAX 80
typedef struct {
    char    *text[TOKENS_MAX];
    bool     quoted[TOKENS_MAX];
    int      n;
    bool     overflow;
} tokens;

/* Split line (modified in place) into tokens. False on a syntax error,
 * reported. */
static bool tokenize(reader *r, char *line, tokens *t)
{
    t->n = 0;
    t->overflow = false;
    char *p = line;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r')
            p++;
        if (!*p || *p == '#')
            return true;
        if (t->n == TOKENS_MAX) {
            t->overflow = true;
            say(r, r->line, true, "too many words on the line");
            return false;
        }
        if (*p == '"') {
            char *out = ++p, *start = out;
            for (;;) {
                if (!*p) {
                    say(r, r->line, true, "unterminated string");
                    return false;
                }
                if (*p == '"')
                    break;
                if (*p == '\\' && (p[1] == '"' || p[1] == '\\'))
                    p++;
                *out++ = *p++;
            }
            p++;
            if (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '#') {
                say(r, r->line, true, "no space after a string");
                return false;
            }
            *out = '\0';
            t->text[t->n] = start;
            t->quoted[t->n++] = true;
        } else {
            char *start = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '#')
                p++;
            char c = *p;
            *p = '\0';
            t->text[t->n] = start;
            t->quoted[t->n++] = false;
            if (!c)
                return true;
            if (c == '#')
                return true;
            p++;
        }
    }
}

static bool is_word(const tokens *t, int i, const char *w)
{
    return i < t->n && !t->quoted[i] && !strcmp(t->text[i], w);
}

static bool valid_name(const char *s)
{
    if (!*s)
        return false;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (!(c == '-' || c == '_' || c == '.' || (c >= '0' && c <= '9') ||
              (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80))
            return false;
    }
    return true;
}

typedef struct {
    ft_type *types;
    uint32_t n, cap;
    bool     oom;
} pending;

static ft_type *pending_add(pending *pd)
{
    if (pd->n == pd->cap) {
        uint32_t cap = pd->cap ? pd->cap * 2 : 16;
        ft_type *t = realloc(pd->types, cap * sizeof *t);
        if (!t) {
            pd->oom = true;
            return NULL;
        }
        pd->types = t;
        pd->cap = cap;
    }
    ft_type *t = &pd->types[pd->n++];
    memset(t, 0, sizeof *t);
    return t;
}

static bool set_value(reader *r, pending *pd, const char **field,
                      const char *key, const char *value, bool *seen)
{
    if (*seen) {
        say(r, r->line, true, "%s given twice", key);
        return false;
    }
    *seen = true;
    if (strlen(value) >= UKD_FT_VALUE_MAX) {
        say(r, r->line, true, "%s longer than %d bytes", key,
            UKD_FT_VALUE_MAX - 1);
        return false;
    }
    char *d = dup_str(value);
    if (!d) {
        pd->oom = true;
        return false;
    }
    *field = d;
    return true;
}

typedef struct {
    bool label, icon, kind, open;
} seen_keys;

/* One line inside a Type's braces. */
static void type_line(reader *r, pending *pd, ft_type *t, seen_keys *seen,
                      const tokens *tk)
{
    const char *key = tk->quoted[0] ? "" : tk->text[0];
    if (!strcmp(key, "Name")) {
        if (tk->n < 2) {
            say(r, r->line, true, "Name needs at least one pattern");
            return;
        }
        for (int i = 1; i < tk->n; i++) {
            if (t->nnames == UKD_FT_NAMES_MAX) {
                say(r, r->line, true, "more than %d names in type \"%s\"",
                    UKD_FT_NAMES_MAX, t->pub.name);
                return;
            }
            if (!tk->text[i][0] || strlen(tk->text[i]) >= UKD_FT_VALUE_MAX) {
                say(r, r->line, true, "bad pattern \"%s\"", tk->text[i]);
                continue;
            }
            char **names = realloc(t->names,
                                   (t->nnames + 1) * sizeof *names);
            char *d = names ? dup_str(tk->text[i]) : NULL;
            if (names)
                t->names = names;
            if (!d) {
                pd->oom = true;
                return;
            }
            t->names[t->nnames++] = d;
        }
        return;
    }
    if (tk->n != 2) {
        if (!strcmp(key, "Label") || !strcmp(key, "Icon") ||
            !strcmp(key, "Kind") || !strcmp(key, "Open"))
            say(r, r->line, true, "%s takes one value", key);
        else
            say(r, r->line, true, "unknown keyword \"%s\"", tk->text[0]);
        return;
    }
    const char *v = tk->text[1];
    if (!strcmp(key, "Label")) {
        if (!*v)
            say(r, r->line, true, "empty Label");
        else
            set_value(r, pd, &t->pub.label, key, v, &seen->label);
    } else if (!strcmp(key, "Icon")) {
        if (ukd_icon_find(v) < 0) {
            say(r, r->line, false, "unknown icon \"%s\"; using document", v);
            v = "document";
        }
        set_value(r, pd, &t->pub.icon, key, v, &seen->icon);
    } else if (!strcmp(key, "Open")) {
        if (*v)
            set_value(r, pd, &t->pub.open, key, v, &seen->open);
        else if (seen->open)
            say(r, r->line, true, "Open given twice");
        seen->open = true;
    } else if (!strcmp(key, "Kind")) {
        static const struct { const char *w; ukd_kind k; } kinds[] = {
            { "file", UKD_KIND_FILE },       { "program", UKD_KIND_PROGRAM },
            { "folder", UKD_KIND_FOLDER },   { "special", UKD_KIND_SPECIAL },
            { "any", UKD_KIND_ANY },
        };
        if (seen->kind) {
            say(r, r->line, true, "Kind given twice");
            return;
        }
        seen->kind = true;
        for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++)
            if (!strcmp(v, kinds[i].w)) {
                t->pub.kind = kinds[i].k;
                return;
            }
        say(r, r->line, true,
            "unknown Kind \"%s\" (file, program, folder, special or any)", v);
    } else {
        say(r, r->line, true, "unknown keyword \"%s\"", tk->text[0]);
    }
}

static void pending_free(pending *pd)
{
    for (uint32_t i = 0; i < pd->n; i++)
        type_free(&pd->types[i]);
    free(pd->types);
}

bool ukd_filetypes_parse(ukd_filetypes *ft, const char *text, size_t len,
                         const char *source, ukd_log_fn log, void *ud)
{
    if (!ft || (!text && len))
        return false;
    reader r = { source ? source : "(text)", log, ud, 0, 0 };
    pending pd = { NULL, 0, 0, false };
    char *line = malloc(UKD_FT_LINE_MAX + 1);
    if (!line)
        return false;

    enum { TOP, WANT_BRACE, BODY } state = TOP;
    ft_type *cur = NULL;
    seen_keys seen;
    uint32_t type_line_no = 0;
    size_t pos = 0;
    uint32_t next_line = 1;
    while (pos < len && !pd.oom && r.errors < UKD_FT_ERRORS_MAX) {
        /* Gather a logical line, joining '\' continuations. */
        r.line = next_line;
        size_t n = 0;
        bool too_long = false;
        for (;;) {
            size_t start = pos;
            while (pos < len && text[pos] != '\n')
                pos++;
            size_t l = pos - start;
            if (pos < len)
                pos++;
            next_line++;
            bool join = l > 0 && text[start + l - 1] == '\\';
            if (join)
                l--;
            if (n + l > UKD_FT_LINE_MAX)
                too_long = true;
            else {
                memcpy(line + n, text + start, l);
                n += l;
            }
            if (!join || pos >= len)
                break;
        }
        if (too_long) {
            say(&r, r.line, true, "line longer than %d bytes",
                UKD_FT_LINE_MAX);
            continue;
        }
        if (memchr(line, '\0', n)) {
            say(&r, r.line, true, "NUL byte in the line");
            continue;
        }
        line[n] = '\0';
        tokens tk;
        if (!tokenize(&r, line, &tk) || tk.n == 0)
            continue;

        if (state == WANT_BRACE) {
            if (is_word(&tk, 0, "{")) {
                state = BODY;
                if (tk.n > 1)
                    say(&r, r.line, true, "nothing may follow '{'");
                continue;
            }
            say(&r, r.line, true, "expected '{' after Type %s",
                cur ? cur->pub.name : "");
            /* Read on as if it were there, unless another Type starts. */
            state = is_word(&tk, 0, "Type") ? TOP : BODY;
        }
        if (state == BODY) {
            if (is_word(&tk, 0, "}")) {
                if (tk.n > 1)
                    say(&r, r.line, true, "nothing may follow '}'");
                state = TOP;
                continue;
            }
            if (is_word(&tk, 0, "Type")) {
                say(&r, r.line, true, "missing '}' before this Type");
                state = TOP;
            } else {
                if (cur)
                    type_line(&r, &pd, cur, &seen, &tk);
                continue;
            }
        }
        /* TOP */
        if (!is_word(&tk, 0, "Type")) {
            say(&r, r.line, true, "expected \"Type NAME\", not \"%s\"",
                tk.text[0]);
            continue;
        }
        if (tk.n < 2 || !valid_name(tk.text[1])) {
            say(&r, r.line, true,
                tk.n < 2 ? "Type needs a name"
                         : "bad type name (letters, digits, - _ .)");
            cur = NULL;
            state = WANT_BRACE;
            continue;
        }
        bool brace = tk.n == 3 && is_word(&tk, 2, "{");
        if (tk.n > 2 && !brace)
            say(&r, r.line, true, "Type takes one name");
        for (uint32_t i = 0; i < pd.n; i++)
            if (!strcmp(pd.types[i].pub.name, tk.text[1])) {
                say(&r, r.line, true, "type \"%s\" defined twice (line %u)",
                    tk.text[1], pd.types[i].pub.line);
                break;
            }
        if (ft->n + pd.n >= UKD_FT_TYPES_MAX) {
            say(&r, r.line, true, "more than %d types", UKD_FT_TYPES_MAX);
            break;
        }
        cur = pending_add(&pd);
        if (!cur)
            break;
        memset(&seen, 0, sizeof seen);
        cur->pub.name = dup_str(tk.text[1]);
        if (!cur->pub.name)
            pd.oom = true;
        cur->pub.kind = UKD_KIND_FILE;
        cur->pub.line = type_line_no = r.line;
        state = brace ? BODY : WANT_BRACE;
    }
    free(line);
    if (!pd.oom && r.errors < UKD_FT_ERRORS_MAX && state != TOP)
        say(&r, type_line_no, true, "Type %s has no closing '}'",
            cur && cur->pub.name ? cur->pub.name : "");

    bool ok = !pd.oom && r.errors == 0;
    char *src = NULL;
    char **sources = NULL;
    ft_type *types = NULL;
    if (ok) {
        src = dup_str(r.source);
        sources = realloc(ft->sources, (ft->nsources + 1) * sizeof *sources);
        if (sources)
            ft->sources = sources;
        types = realloc(ft->types, (ft->n + pd.n + 1) * sizeof *types);
        if (types)
            ft->types = types;
        ok = src && sources && types;
    }
    if (ok) {
        /* Defaults: the label is the name, the icon a document. */
        for (uint32_t i = 0; i < pd.n && ok; i++) {
            ft_type *t = &pd.types[i];
            if (!t->pub.label)
                ok = (t->pub.label = dup_str(t->pub.name)) != NULL;
            if (ok && !t->pub.icon)
                ok = (t->pub.icon = dup_str("document")) != NULL;
            t->pub.source = src;
        }
    }
    if (!ok) {
        if (pd.oom || (r.errors == 0))
            say(&r, 0, true, "out of memory");
        free(src);
        pending_free(&pd);
        return false;
    }
    ft->sources[ft->nsources++] = src;
    if (pd.n)
        memcpy(ft->types + ft->n, pd.types, pd.n * sizeof *pd.types);
    ft->n += pd.n;
    free(pd.types);
    return true;
}

static void file_say(ukd_log_fn log, void *ud, const char *path,
                     const char *fmt, ...)
{
    if (!log)
        return;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    log(ud, path, 0, true, msg);
}

bool ukd_filetypes_parse_file(ukd_filetypes *ft, const char *path,
                              ukd_log_fn log, void *ud)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        int e = errno;
        if (e != ENOENT)
            file_say(log, ud, path, "cannot open: %s", strerror(e));
        errno = e;
        return false;
    }
    struct stat st;
    char *text = NULL;
    size_t got = 0;
    int e = EINVAL;
    if (fstat(fileno(f), &st) != 0) {
        e = errno;
        file_say(log, ud, path, "cannot read: %s", strerror(e));
    } else if (!S_ISREG(st.st_mode)) {
        file_say(log, ud, path, "not a regular file");
    } else if (st.st_size > (off_t)UKD_FT_FILE_MAX) {
        e = EFBIG;
        file_say(log, ud, path, "larger than %u bytes", UKD_FT_FILE_MAX);
    } else if (!(text = malloc((size_t)st.st_size + 1))) {
        e = ENOMEM;
        file_say(log, ud, path, "out of memory");
    } else {
        got = fread(text, 1, (size_t)st.st_size + 1, f);
        if (ferror(f) || got > (size_t)st.st_size) {
            e = ferror(f) ? EIO : EFBIG;
            file_say(log, ud, path, "cannot read: %s", strerror(e));
            free(text);
            text = NULL;
        }
    }
    fclose(f);
    if (!text) {
        errno = e;
        return false;
    }
    bool ok = ukd_filetypes_parse(ft, text, got, path, log, ud);
    free(text);
    if (!ok)
        errno = EINVAL;
    return ok;
}

/* ---- Matching ------------------------------------------------------------ */

static unsigned char fold(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c - 'A' + 'a') : c;
}

/* A set at p (just past '['): whether c is in it; *end is past the ']'.
 * False with *end NULL if the set is not closed (then '[' is plain). */
static bool in_set(const char *p, unsigned char c, const char **end)
{
    bool neg = *p == '!' || *p == '^';
    if (neg)
        p++;
    bool hit = false, first = true;
    while (*p && (*p != ']' || first)) {
        first = false;
        unsigned char lo = (unsigned char)*p;
        if (lo == '\\' && p[1])
            lo = (unsigned char)*++p;
        p++;
        unsigned char hi = lo;
        if (*p == '-' && p[1] && p[1] != ']') {
            p++;
            hi = (unsigned char)*p;
            if (hi == '\\' && p[1])
                hi = (unsigned char)*++p;
            p++;
        }
        /* Letters match either case. */
        unsigned char lc = fold(c);
        unsigned char uc = c >= 'a' && c <= 'z' ? (unsigned char)(c - 32) : c;
        if ((c >= lo && c <= hi) || (lc >= lo && lc <= hi) ||
            (uc >= lo && uc <= hi))
            hit = true;
    }
    if (*p != ']') {
        *end = NULL;
        return false;
    }
    *end = p + 1;
    return hit != neg;
}

bool ukd_glob(const char *pat, const char *name)
{
    if (!pat || !name)
        return false;
    const char *star = NULL, *resume = NULL;
    const char *p = pat, *s = name;
    while (*s) {
        if (*p == '*') {
            while (*p == '*')
                p++;
            star = p;
            resume = s;
            continue;
        }
        bool ok = false;
        const char *next = p + 1;
        if (*p == '?') {
            ok = true;
        } else if (*p == '[') {
            const char *end;
            bool hit = in_set(p + 1, (unsigned char)*s, &end);
            if (end) {
                ok = hit;
                next = end;
            } else {
                ok = *s == '[';
            }
        } else if (*p == '\\' && p[1]) {
            ok = p[1] == *s;
            next = p + 2;
        } else if (*p) {
            ok = fold((unsigned char)*p) == fold((unsigned char)*s);
        }
        if (ok) {
            p = next;
            s++;
        } else if (star) {
            p = star;
            s = ++resume;
        } else {
            return false;
        }
    }
    while (*p == '*')
        p++;
    return *p == '\0';
}

static bool kind_matches(ukd_kind rule, ukd_kind file)
{
    if (rule == UKD_KIND_ANY || rule == file)
        return true;
    return rule == UKD_KIND_FILE && file == UKD_KIND_PROGRAM;
}

const ukd_type *ukd_filetypes_match(const ukd_filetypes *ft,
                                    const char *name, ukd_kind kind)
{
    for (uint32_t i = 0; ft && name && i < ft->n; i++) {
        const ft_type *t = &ft->types[i];
        if (!kind_matches(t->pub.kind, kind))
            continue;
        bool hit = t->nnames == 0;
        for (uint32_t k = 0; k < t->nnames && !hit; k++)
            hit = ukd_glob(t->names[k], name);
        if (hit)
            return &t->pub;
    }
    return kind == UKD_KIND_FOLDER    ? &fallback_folder
           : kind == UKD_KIND_SPECIAL ? &fallback_special
                                      : &fallback_document;
}

ukd_kind ukd_file_kind_of(const char *path, bool *link)
{
    struct stat st;
    if (link)
        *link = lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
    if (stat(path, &st) != 0)
        return UKD_KIND_SPECIAL;
    if (S_ISDIR(st.st_mode))
        return UKD_KIND_FOLDER;
    if (S_ISREG(st.st_mode))
        return st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH) ? UKD_KIND_PROGRAM
                                                         : UKD_KIND_FILE;
    return UKD_KIND_SPECIAL;
}

/* ---- Opening ------------------------------------------------------------- */

/* Append to a growing string. */
typedef struct {
    char  *s;
    size_t n, cap;
    bool   oom;
} sbuf;

static void put(sbuf *b, const char *s, size_t n)
{
    if (b->oom)
        return;
    if (b->n + n + 1 > b->cap) {
        size_t cap = (b->n + n + 1) * 2;
        char *p = realloc(b->s, cap);
        if (!p) {
            b->oom = true;
            return;
        }
        b->s = p;
        b->cap = cap;
    }
    memcpy(b->s + b->n, s, n);
    b->n += n;
    b->s[b->n] = '\0';
}

/* path in single quotes, each ' as '\'' */
static void put_quoted(sbuf *b, const char *path)
{
    put(b, "'", 1);
    for (const char *p = path; *p; p++) {
        if (*p == '\'')
            put(b, "'\\''", 4);
        else
            put(b, p, 1);
    }
    put(b, "'", 1);
}

char *ukd_open_command(const ukd_type *t, const char *path)
{
    if (!t || !t->open || !*t->open || !path)
        return NULL;
    sbuf b = { NULL, 0, 0, false };
    bool used = false;
    for (const char *p = t->open; *p; p++) {
        if (p[0] == '%' && p[1] == 'f') {
            put_quoted(&b, path);
            used = true;
            p++;
        } else if (p[0] == '%' && p[1] == '%') {
            put(&b, "%", 1);
            p++;
        } else {
            put(&b, p, 1);
        }
    }
    if (!used) {
        put(&b, " ", 1);
        put_quoted(&b, path);
    }
    if (b.oom) {
        free(b.s);
        return NULL;
    }
    return b.s;
}

/* ---- Loading ------------------------------------------------------------- */

char *ukd_config_path(const char *name, char *buf, size_t cap)
{
    const char *x = getenv("XDG_CONFIG_HOME");
    const char *h = getenv("HOME");
    int n;
    if (x && x[0] == '/')
        n = snprintf(buf, cap, "%s/ukiyoe/%s", x, name);
    else if (h && h[0])
        n = snprintf(buf, cap, "%s/.config/ukiyoe/%s", h, name);
    else
        return NULL;
    return n > 0 && (size_t)n < cap ? buf : NULL;
}

ukd_filetypes *ukd_filetypes_load(const char *path, const char *system_path,
                                  ukd_log_fn log, void *ud)
{
    ukd_filetypes *ft = ukd_filetypes_new();
    if (!ft)
        return NULL;
    char user[4096];
    const char *first = path ? path : ukd_config_path("filetypes", user,
                                                      sizeof user);
    if (first && !ukd_filetypes_parse_file(ft, first, log, ud) &&
        errno == ENOENT && path)
        file_say(log, ud, path, "no such file");
    if (system_path && ukd_filetypes_parse_file(ft, system_path, log, ud))
        return ft;
    if (!ukd_filetypes_parse(ft, ukd_filetypes_default_text,
                             ukd_filetypes_default_text_len, "(built-in)",
                             log, ud)) {
        /* Only memory can fail here: the built-in file is tested. */
        if (ukd_filetypes_count(ft) == 0) {
            ukd_filetypes_free(ft);
            return NULL;
        }
    }
    return ft;
}
