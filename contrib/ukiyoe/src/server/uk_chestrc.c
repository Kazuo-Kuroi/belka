/* SPDX-License-Identifier: MIT */
/* uk_chestrc.c - the chestrc parser and loader (uk_chestrc.h). */
#define _POSIX_C_SOURCE 200112L
#include "uk_chestrc.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../common/uk_proto.h"
#include "../common/uk_utf8.h"

#define NONE UINT32_MAX
#define BUILTIN "(built-in)"

struct uk_chest {
    uk_menu         *menus;
    uint32_t         nmenus;
    uint32_t         top;
    uk_menu_item    *items;
    uk_chest_action *actions;
    uint32_t         nitems;
    char            *strings;
    char            *source;
};

/* While parsing, strings are offsets into one growing arena. */
typedef struct {
    uk_chest_fn fn;
    uint32_t    label, command, subname;   /* offsets, or NONE */
    int32_t     mnemonic;
    uint32_t    line;
    uint32_t    submenu;                   /* menu index, or NONE */
} pitem;

typedef struct {
    uint32_t name;
    uint32_t first, count;
    uint32_t line;
} pmenu;

typedef struct {
    const char     *source;
    uk_chest_log_fn log;
    void           *ud;
    uint32_t        errors;
    bool            oom;
    bool            too_many_items;
    char           *str;
    size_t          slen, scap;
    pitem          *items;
    uint32_t        nitems, citems;
    pmenu           menus[UK_MENUS_MAX];
    uint32_t        nmenus;
} parser;

/* ---- Messages ------------------------------------------------------------ */

/* Text from the file, made safe for a log: control bytes become '?', and
 * it is cut short (at a character boundary) with "...". */
static const char *shown(const char *s, char out[64])
{
    size_t k = 0;
    for (; *s && k < 48; s++)
        out[k++] = ((unsigned char)*s < 0x20 || *s == 0x7F) ? '?' : *s;
    if (*s) {
        if (((unsigned char)*s & 0xC0) == 0x80) {
            /* Drop the character cut in two. */
            while (k > 0 && ((unsigned char)out[k - 1] & 0xC0) == 0x80)
                k--;
            if (k > 0)
                k--;
        }
        memcpy(out + k, "...", 3);
        k += 3;
    }
    out[k] = '\0';
    return out;
}

#if defined(__GNUC__)
__attribute__((format(printf, 4, 5)))
#endif
static void say(parser *p, uint32_t line, bool error, const char *fmt, ...)
{
    if (error)
        p->errors++;
    if (!p->log || (error && p->errors > UK_CHEST_ERRORS_MAX))
        return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    p->log(p->ud, p->source, line, error, buf);
}

/* ---- Storage ------------------------------------------------------------- */

static uint32_t put_str(parser *p, const char *s, size_t n)
{
    if (p->slen + n + 1 > p->scap) {
        size_t cap = p->scap ? p->scap * 2 : 1024;
        while (cap < p->slen + n + 1)
            cap *= 2;
        char *a = realloc(p->str, cap);
        if (!a) {
            p->oom = true;
            return NONE;
        }
        p->str = a;
        p->scap = cap;
    }
    uint32_t off = (uint32_t)p->slen;
    memcpy(p->str + off, s, n);
    p->str[off + n] = '\0';
    p->slen += n + 1;
    return off;
}

static pitem *new_item(parser *p)
{
    if (p->nitems == p->citems) {
        uint32_t cap = p->citems ? p->citems * 2 : 64;
        pitem *a = realloc(p->items, cap * sizeof *a);
        if (!a) {
            p->oom = true;
            return NULL;
        }
        p->items = a;
        p->citems = cap;
    }
    pitem *it = &p->items[p->nitems++];
    memset(it, 0, sizeof *it);
    it->label = it->command = it->subname = it->submenu = NONE;
    it->mnemonic = -1;
    return it;
}

/* ---- Lines and tokens ---------------------------------------------------- */

typedef struct {
    const char *p, *end;
    uint32_t    line;    /* of the next physical line */
} reader;

/* The next logical line (joined at trailing backslashes) into buf. Returns
 * false at the end. A line too long is reported and comes back empty. */
static bool next_line(parser *P, reader *r, char *buf, size_t *len,
                      uint32_t *line)
{
    if (r->p >= r->end)
        return false;
    *line = r->line;
    size_t n = 0;
    bool over = false;
    for (;;) {
        const char *nl = memchr(r->p, '\n', (size_t)(r->end - r->p));
        size_t l = (size_t)((nl ? nl : r->end) - r->p);
        if (l && r->p[l - 1] == '\r')
            l--;
        bool more = l && r->p[l - 1] == '\\';
        if (more)
            l--;
        if (n + l > UK_CHEST_LINE_MAX)
            over = true;
        else {
            memcpy(buf + n, r->p, l);
            n += l;
        }
        r->line++;
        r->p = nl ? nl + 1 : r->end;
        if (!more || r->p >= r->end)
            break;
    }
    if (over) {
        say(P, *line, true, "the line is longer than %u bytes",
            UK_CHEST_LINE_MAX);
        n = 0;
    }
    buf[n] = '\0';
    *len = n;
    return true;
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\f' || c == '\v' || c == '\r';
}

typedef struct {
    const char *raw;     /* where it starts in the line */
    bool        quoted;
    size_t      len;
    char       *text;    /* unescaped, NUL-terminated */
} tok;

/* 1: a token; 0: the end of the line (or a comment); -1: a quote is not
 * closed. */
static int next_tok(const char **pp, const char *end, tok *t)
{
    const char *p = *pp;
    while (p < end && is_space(*p))
        p++;
    if (p >= end || *p == '#') {
        *pp = end;
        return 0;
    }
    t->raw = p;
    size_t k = 0;
    if (*p == '"') {
        t->quoted = true;
        p++;
        for (;;) {
            if (p >= end) {
                *pp = end;
                return -1;
            }
            char c = *p++;
            if (c == '"')
                break;
            if (c == '\\' && p < end && (*p == '"' || *p == '\\'))
                c = *p++;
            t->text[k++] = c;
        }
    } else {
        t->quoted = false;
        while (p < end && !is_space(*p))
            t->text[k++] = *p++;
    }
    t->text[k] = '\0';
    t->len = k;
    *pp = p;
    return 1;
}

static bool bare(const tok *t, const char *word)
{
    return !t->quoted && !strcmp(t->text, word);
}

static bool has_control(const char *s, size_t n, bool tab_ok)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c < 0x20 && !(tab_ok && c == '\t')) || c == 0x7F)
            return true;
    }
    return false;
}

/* Length of the UTF-8 sequence starting with lead byte c (1 if invalid). */
static size_t seq_len(unsigned char c)
{
    return c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
}

/* ---- Items --------------------------------------------------------------- */

static const struct {
    const char *name;
    uk_chest_fn fn;
} fns[] = {
    { "f.exec", UK_CHEST_EXEC },           { "f.exec.sh", UK_CHEST_EXEC },
    { "f.checkexec", UK_CHEST_CHECKEXEC }, { "f.checkexec.sh", UK_CHEST_CHECKEXEC },
    { "f.menu", UK_CHEST_MENU },           { "f.separator", UK_CHEST_SEPARATOR },
    { "f.title", UK_CHEST_TITLE },         { "f.quit", UK_CHEST_QUIT },
    { "f.quit_mwm", UK_CHEST_QUIT },       { "f.restart", UK_CHEST_RESTART },
    { "f.nop", UK_CHEST_NOP },
};

/* The command of f.exec: one quoted string, or the rest of the line. */
static bool command_arg(parser *p, uint32_t line, const char *q,
                        const char *end, const char *fname, tok *t,
                        uint32_t *off)
{
    while (q < end && is_space(*q))
        q++;
    const char *s;
    size_t n;
    if (q < end && *q == '"') {
        if (next_tok(&q, end, t) < 0) {
            say(p, line, true, "a quote is not closed");
            return false;
        }
        s = t->text;
        n = t->len;
        tok extra;
        char ebuf[UK_CHEST_LINE_MAX + 1];
        extra.text = ebuf;
        if (next_tok(&q, end, &extra) != 0) {
            say(p, line, true, "unexpected text after the command of %s",
                fname);
            return false;
        }
    } else {
        while (end > q && is_space(end[-1]))
            end--;
        if (q < end && *q == '#')
            end = q;
        s = q;
        n = (size_t)(end - q);
    }
    if (n == 0) {
        say(p, line, true, "%s needs a command", fname);
        return false;
    }
    if (n > UK_CHEST_COMMAND_MAX) {
        say(p, line, true, "the command is longer than %u bytes",
            UK_CHEST_COMMAND_MAX);
        return false;
    }
    if (memchr(s, '\0', n) || has_control(s, n, true)) {
        say(p, line, true, "the command contains control characters");
        return false;
    }
    *off = put_str(p, s, n);
    return *off != NONE;
}

/* One item line in a menu; t holds its first token (the label). */
static void parse_item(parser *p, uint32_t line, const char *q,
                       const char *end, tok *t, pmenu *m)
{
    char shown_buf[64];
    char label[UK_CHEST_LINE_MAX + 1];
    size_t label_len = 0;
    bool no_label = bare(t, "no-label");
    if (!no_label) {
        memcpy(label, t->text, t->len + 1);
        label_len = t->len;
    } else
        label[0] = '\0';

    /* Mnemonic and accelerator tokens, then the function. */
    char mn[8] = "";
    bool accel = false;
    char fname[32] = "";
    uk_chest_fn fn = UK_CHEST_UNSUPPORTED;
    const char *bang = NULL;
    for (;;) {
        int k = next_tok(&q, end, t);
        if (k < 0) {
            say(p, line, true, "a quote is not closed");
            return;
        }
        if (k == 0) {
            say(p, line, true, "the item \"%s\" has no function",
                shown(label, shown_buf));
            return;
        }
        if (!t->quoted && !strncmp(t->text, "f.", 2)) {
            snprintf(fname, sizeof fname, "%s", t->text);
            for (size_t i = 0; i < sizeof fns / sizeof fns[0]; i++)
                if (!strcmp(fns[i].name, t->text))
                    fn = fns[i].fn;
            break;
        }
        if (!t->quoted && t->text[0] == '!') {
            fn = UK_CHEST_EXEC;
            strcpy(fname, "!");
            bang = t->raw + 1;
            break;
        }
        if (!t->quoted && t->text[0] == '_' && t->len >= 2 &&
            seq_len((unsigned char)t->text[1]) == t->len - 1 &&
            uk_utf8_valid((const uint8_t *)t->text + 1, t->len - 1))
            memcpy(mn, t->text + 1, t->len);
        else
            accel = true;
    }
    if (accel)
        say(p, line, false, "accelerators are not supported; ignored");
    if (p->nitems >= UK_MENU_ITEMS_MAX) {
        if (!p->too_many_items)
            say(p, line, true, "more than %u items", UK_MENU_ITEMS_MAX);
        p->too_many_items = true;
        return;
    }

    /* Its argument. */
    uint32_t command = NONE, subname = NONE;
    char tbuf[64];
    if (fn == UK_CHEST_EXEC || fn == UK_CHEST_CHECKEXEC) {
        if (!command_arg(p, line, bang ? bang : q, end, fname, t, &command))
            return;
    } else if (fn == UK_CHEST_MENU) {
        int k = next_tok(&q, end, t);
        if (k <= 0) {
            say(p, line, true, k < 0 ? "a quote is not closed"
                                     : "f.menu needs a menu name");
            return;
        }
        subname = put_str(p, t->text, t->len);
        if (subname == NONE)
            return;
        if (next_tok(&q, end, t) != 0)
            say(p, line, false, "unexpected text after f.menu %s; ignored",
                shown(p->str + subname, tbuf));
    } else if (fn == UK_CHEST_UNSUPPORTED) {
        say(p, line, false, "%s is not supported; the item is disabled",
            shown(fname, tbuf));
    } else if (next_tok(&q, end, t) != 0) {
        say(p, line, false, "%s takes no argument; ignored", fname);
    }

    /* The label and its mnemonic. */
    uint32_t loff = NONE;
    int32_t mnemonic = -1;
    if (fn == UK_CHEST_SEPARATOR) {
        loff = put_str(p, "", 0);
    } else {
        if (!uk_utf8_valid((const uint8_t *)label, label_len) && label_len) {
            say(p, line, true, "the label is not valid UTF-8");
            return;
        }
        if (has_control(label, label_len, false)) {
            say(p, line, true, "the label contains control characters");
            return;
        }
        size_t k = 0;
        for (size_t i = 0; i < label_len; i++) {
            if (label[i] == '&' && i + 1 < label_len) {
                i++;
                if (label[i] != '&' && mnemonic < 0)
                    mnemonic = (int32_t)k;
            }
            label[k++] = label[i];
        }
        label[k] = '\0';
        label_len = k;
        if (label_len >= UK_MENU_LABEL_MAX) {
            say(p, line, true, "the label is longer than %u bytes",
                UK_MENU_LABEL_MAX - 1);
            return;
        }
        if (mn[0] && mnemonic < 0) {
            const char *at = strstr(label, mn);
            if (at)
                mnemonic = (int32_t)(at - label);
            else
                say(p, line, false, "the mnemonic %s is not in the label",
                    shown(mn, tbuf));
        }
        loff = put_str(p, label, label_len);
    }
    if (loff == NONE)
        return;
    pitem *it = new_item(p);
    if (!it)
        return;
    it->fn = fn;
    it->label = loff;
    it->mnemonic = mnemonic;
    it->command = command;
    it->subname = subname;
    it->line = line;
    m->count++;
}

/* ---- Menus --------------------------------------------------------------- */

enum { OUTSIDE, WANT_BRACE, IN_MENU, SKIP_BRACE, SKIPPING };

/* Height of menu m (1: no submenus), or -1 after reporting a cycle.
 * state: 0 unseen, 1 on the path, 2 done. */
static int height(parser *p, uint32_t m, uint8_t *state, int *h)
{
    if (state[m] == 2)
        return h[m];
    state[m] = 1;
    int best = 1;
    const pmenu *pm = &p->menus[m];
    for (uint32_t i = 0; i < pm->count; i++) {
        const pitem *it = &p->items[pm->first + i];
        if (it->submenu == NONE)
            continue;
        if (state[it->submenu] == 1) {
            char b[64];
            say(p, it->line, true, "menu %s contains itself",
                shown(p->str + p->menus[it->submenu].name, b));
            return -1;
        }
        int sh = height(p, it->submenu, state, h);
        if (sh < 0)
            return -1;
        if (sh + 1 > best)
            best = sh + 1;
    }
    state[m] = 2;
    h[m] = best;
    return best;
}

static void mark_used(const parser *p, uint32_t m, bool *used)
{
    if (used[m])
        return;
    used[m] = true;
    const pmenu *pm = &p->menus[m];
    for (uint32_t i = 0; i < pm->count; i++)
        if (p->items[pm->first + i].submenu != NONE)
            mark_used(p, p->items[pm->first + i].submenu, used);
}

/* Resolve names and check the structure. Returns the top menu, or NONE. */
static uint32_t check_menus(parser *p)
{
    char b[64];
    for (uint32_t i = 0; i < p->nitems; i++) {
        pitem *it = &p->items[i];
        if (it->subname == NONE)
            continue;
        for (uint32_t m = 0; m < p->nmenus; m++)
            if (!strcmp(p->str + p->menus[m].name, p->str + it->subname))
                it->submenu = m;
        if (it->submenu == NONE)
            say(p, it->line, true, "there is no menu %s",
                shown(p->str + it->subname, b));
    }
    uint32_t top = NONE;
    for (uint32_t m = 0; m < p->nmenus; m++)
        if (!strcmp(p->str + p->menus[m].name, UK_CHEST_TOP))
            top = m;
    if (top == NONE)
        say(p, 0, true, "there is no menu %s", UK_CHEST_TOP);
    if (p->errors)
        return NONE;

    uint8_t state[UK_MENUS_MAX] = { 0 };
    int h[UK_MENUS_MAX];
    for (uint32_t m = 0; m < p->nmenus; m++)
        if (height(p, m, state, h) < 0)
            return NONE;
    /* The top is not a level, as a menu bar is not. */
    if (h[top] - 1 > UK_MENU_NEST) {
        say(p, p->menus[top].line, true,
            "menus nest more than %d deep under %s", UK_MENU_NEST,
            UK_CHEST_TOP);
        return NONE;
    }
    bool used[UK_MENUS_MAX] = { false };
    mark_used(p, top, used);
    for (uint32_t m = 0; m < p->nmenus; m++)
        if (!used[m])
            say(p, p->menus[m].line, false, "menu %s is not used",
                shown(p->str + p->menus[m].name, b));
    return top;
}

static uk_chest *build(parser *p, uint32_t top)
{
    uk_chest *c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    c->nmenus = p->nmenus;
    c->nitems = p->nitems;
    c->top = top;
    c->menus = calloc(p->nmenus, sizeof *c->menus);
    c->items = calloc(p->nitems ? p->nitems : 1, sizeof *c->items);
    c->actions = calloc(p->nitems ? p->nitems : 1, sizeof *c->actions);
    c->strings = malloc(p->slen ? p->slen : 1);
    c->source = malloc(strlen(p->source) + 1);
    if (!c->menus || !c->items || !c->actions || !c->strings || !c->source) {
        uk_chest_free(c);
        return NULL;
    }
    memcpy(c->strings, p->str, p->slen);
    strcpy(c->source, p->source);
    for (uint32_t m = 0; m < p->nmenus; m++) {
        c->menus[m].items = c->items + p->menus[m].first;
        c->menus[m].count = p->menus[m].count;
    }
    for (uint32_t i = 0; i < p->nitems; i++) {
        const pitem *it = &p->items[i];
        uk_menu_item *mi = &c->items[i];
        uk_chest_action *a = &c->actions[i];
        mi->id = i + 1;
        mi->label = c->strings + it->label;
        mi->mnemonic = it->mnemonic;
        mi->accel = NULL;
        switch (it->fn) {
        case UK_CHEST_SEPARATOR:
            mi->flags = UK_MENU_SEPARATOR;
            break;
        case UK_CHEST_TITLE:
        case UK_CHEST_NOP:
        case UK_CHEST_UNSUPPORTED:
            mi->flags = UK_MENU_DISABLED;
            break;
        default:
            mi->flags = 0;
        }
        mi->submenu = it->submenu != NONE ? &c->menus[it->submenu] : NULL;
        a->fn = it->fn;
        a->command = it->command != NONE ? c->strings + it->command : NULL;
        a->line = it->line;
    }
    return c;
}

uk_chest *uk_chest_parse(const char *text, size_t len, const char *source,
                         uk_chest_log_fn log, void *ud)
{
    parser p;
    memset(&p, 0, sizeof p);
    p.source = source ? source : "chestrc";
    p.log = log;
    p.ud = ud;
    uk_chest *result = NULL;

    const char *nul = memchr(text, '\0', len);
    if (nul) {
        uint32_t line = 1;
        for (const char *s = text; s < nul; s++)
            line += *s == '\n';
        say(&p, line, true, "the file contains a NUL byte");
        return NULL;
    }

    char *buf = malloc(UK_CHEST_LINE_MAX + 1);
    char *tbuf = malloc(UK_CHEST_LINE_MAX + 1);
    if (!buf || !tbuf)
        goto out;
    reader r = { text, text + len, 1 };
    int state = OUTSIDE;
    pmenu *cur = NULL;
    uint32_t open_line = 0, line;
    size_t n;
    tok t;
    t.text = tbuf;
    char b[64];
    while (!p.oom && p.errors <= UK_CHEST_ERRORS_MAX &&
           next_line(&p, &r, buf, &n, &line)) {
        const char *q = buf, *end = buf + n;
        while (q < end && is_space(*q))
            q++;
        if (q < end && *q == '!')
            continue;   /* an mwm comment */
        int k = next_tok(&q, end, &t);
        if (k == 0)
            continue;
        if (k < 0) {
            say(&p, line, true, "a quote is not closed");
            continue;
        }
    again:
        switch (state) {
        case OUTSIDE:
            if (bare(&t, "Menu")) {
                open_line = line;
                k = next_tok(&q, end, &t);
                if (k <= 0) {
                    say(&p, line, true, k < 0 ? "a quote is not closed"
                                              : "Menu needs a name");
                    state = SKIP_BRACE;
                    break;
                }
                if (t.len == 0 || t.len > UK_CHEST_NAME_MAX ||
                    has_control(t.text, t.len, false)) {
                    say(&p, line, true, "the menu name \"%s\" is not allowed",
                        shown(t.text, b));
                    state = SKIP_BRACE;
                    break;
                }
                for (uint32_t m = 0; m < p.nmenus; m++)
                    if (!strcmp(p.str + p.menus[m].name, t.text))
                        say(&p, line, true, "menu %s is already defined",
                            shown(t.text, b));
                if (p.nmenus == UK_MENUS_MAX) {
                    say(&p, line, true, "more than %u menus", UK_MENUS_MAX);
                    state = SKIP_BRACE;
                } else {
                    cur = &p.menus[p.nmenus++];
                    cur->name = put_str(&p, t.text, t.len);
                    cur->first = p.nitems;
                    cur->count = 0;
                    cur->line = line;
                    state = WANT_BRACE;
                }
            } else if (bare(&t, "Keys") || bare(&t, "Buttons")) {
                say(&p, line, false, "%s sections are not used; skipped",
                    t.text);
                k = next_tok(&q, end, &t);   /* the name */
                open_line = line;
                state = SKIP_BRACE;
            } else {
                say(&p, line, true, "expected Menu NAME, found %s",
                    shown(t.text, b));
                break;
            }
            /* "Menu Name {" on one line. */
            k = next_tok(&q, end, &t);
            if (k > 0 && bare(&t, "{")) {
                state = state == WANT_BRACE ? IN_MENU : SKIPPING;
                k = next_tok(&q, end, &t);
            }
            if (k != 0)
                say(&p, line, true, "unexpected text after the menu name");
            break;
        case WANT_BRACE:
        case SKIP_BRACE:
            if (bare(&t, "{")) {
                state = state == WANT_BRACE ? IN_MENU : SKIPPING;
                if (next_tok(&q, end, &t) != 0)
                    say(&p, line, true, "unexpected text after {");
                break;
            }
            say(&p, line, true, "expected { on the line after Menu");
            state = state == WANT_BRACE ? IN_MENU : SKIPPING;
            goto again;
        case SKIPPING:
            if (bare(&t, "}"))
                state = OUTSIDE;
            break;
        case IN_MENU:
            if (bare(&t, "}")) {
                if (cur->count == 0)
                    say(&p, cur->line, true, "menu %s has no items",
                        shown(p.str + cur->name, b));
                if (next_tok(&q, end, &t) != 0)
                    say(&p, line, true, "unexpected text after }");
                state = OUTSIDE;
                cur = NULL;
            } else if (bare(&t, "{")) {
                say(&p, line, true, "unexpected {");
            } else {
                parse_item(&p, line, q, end, &t, cur);
            }
            break;
        }
    }
    if (!p.oom && p.errors <= UK_CHEST_ERRORS_MAX && state != OUTSIDE)
        say(&p, open_line, true, "the menu is not closed with }");
    if (p.errors > UK_CHEST_ERRORS_MAX && log)
        log(ud, p.source, 0, true, "too many errors; giving up");
    if (p.oom || p.errors > UK_CHEST_ERRORS_MAX)
        goto out;
    /* Names are resolved even after errors, to report them all. */
    uint32_t top = check_menus(&p);
    if (top == NONE || p.oom || p.errors)
        goto out;
    result = build(&p, top);
    if (!result)
        p.oom = true;
out:
    if (p.oom && log)
        log(ud, p.source, 0, true, "out of memory");
    free(buf);
    free(tbuf);
    free(p.str);
    free(p.items);
    return result;
}

void uk_chest_free(uk_chest *c)
{
    if (!c)
        return;
    free(c->menus);
    free(c->items);
    free(c->actions);
    free(c->strings);
    free(c->source);
    free(c);
}

const uk_menu *uk_chest_top(const uk_chest *c) { return &c->menus[c->top]; }
uint32_t uk_chest_menu_count(const uk_chest *c) { return c->nmenus; }
uint32_t uk_chest_item_count(const uk_chest *c) { return c->nitems; }
const char *uk_chest_source(const uk_chest *c) { return c->source; }

const uk_chest_action *uk_chest_get_action(const uk_chest *c, uint32_t id)
{
    return id >= 1 && id <= c->nitems ? &c->actions[id - 1] : NULL;
}

/* ---- f.checkexec ---------------------------------------------------------- */

static bool executable(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
           access(path, X_OK) == 0;
}

static bool assignment(const char *w)
{
    const char *eq = strchr(w, '=');
    if (!eq || eq == w || (*w >= '0' && *w <= '9'))
        return false;
    for (const char *s = w; s < eq; s++)
        if (!(*s == '_' || (*s >= 'a' && *s <= 'z') ||
              (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9')))
            return false;
    return true;
}

/* Is the program the command runs (its first word, past assignments and
 * "exec") an executable file? */
static bool command_found(const char *cmd, const char *path)
{
    char word[UK_CHEST_COMMAND_MAX + 1];
    const char *s = cmd;
    size_t n;
    for (;;) {
        while (*s == ' ' || *s == '\t')
            s++;
        char quote = 0;
        n = 0;
        while (*s && n < sizeof word - 1) {
            if (quote) {
                if (*s == quote)
                    quote = 0;
                else
                    word[n++] = *s;
                s++;
                continue;
            }
            if (*s == '"' || *s == '\'') {
                quote = *s++;
                continue;
            }
            if (strchr(" \t;&|<>()", *s))
                break;
            word[n++] = *s++;
        }
        word[n] = '\0';
        if (n == 0)
            return false;
        if (!assignment(word) && strcmp(word, "exec"))
            break;
    }
    if (strchr(word, '/'))
        return executable(word);
    if (!path || !*path)
        return false;
    char full[UK_CHEST_COMMAND_MAX + 4096 + 2];
    for (const char *d = path;;) {
        const char *e = strchr(d, ':');
        size_t dl = e ? (size_t)(e - d) : strlen(d);
        if (dl < 4096) {
            if (dl == 0)
                snprintf(full, sizeof full, "./%s", word);
            else
                snprintf(full, sizeof full, "%.*s/%s", (int)dl, d, word);
            if (executable(full))
                return true;
        }
        if (!e)
            return false;
        d = e + 1;
    }
}

uint32_t uk_chest_check_exec(uk_chest *c, const char *path)
{
    uint32_t off = 0;
    for (uint32_t i = 0; i < c->nitems; i++) {
        if (c->actions[i].fn != UK_CHEST_CHECKEXEC)
            continue;
        if (command_found(c->actions[i].command, path))
            c->items[i].flags &= ~(uint32_t)UK_MENU_DISABLED;
        else {
            c->items[i].flags |= UK_MENU_DISABLED;
            off++;
        }
    }
    return off;
}

/* ---- Files --------------------------------------------------------------- */

static void file_say(uk_chest_log_fn log, void *ud, const char *src,
                     const char *fmt, ...)
{
    if (!log)
        return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log(ud, src, 0, true, buf);
}

uk_chest *uk_chest_parse_file(const char *path, uk_chest_log_fn log,
                              void *ud)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        int e = errno;
        if (e != ENOENT)
            file_say(log, ud, path, "cannot open: %s", strerror(e));
        errno = e;
        return NULL;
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
    } else if (st.st_size > (off_t)UK_CHEST_FILE_MAX) {
        e = EFBIG;
        file_say(log, ud, path, "larger than %u bytes", UK_CHEST_FILE_MAX);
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
        return NULL;
    }
    uk_chest *c = uk_chest_parse(text, got, path, log, ud);
    free(text);
    if (!c)
        errno = EINVAL;
    return c;
}

char *uk_chest_user_path(char *buf, size_t cap)
{
    const char *x = getenv("XDG_CONFIG_HOME");
    const char *h = getenv("HOME");
    int n;
    if (x && x[0] == '/')
        n = snprintf(buf, cap, "%s/ukiyoe/chestrc", x);
    else if (h && h[0])
        n = snprintf(buf, cap, "%s/.config/ukiyoe/chestrc", h);
    else
        return NULL;
    return n > 0 && (size_t)n < cap ? buf : NULL;
}

static uk_chest *loaded(uk_chest *c, uk_chest *previous)
{
    if (previous && previous != c)
        uk_chest_free(previous);
    uk_chest_check_exec(c, getenv("PATH"));
    return c;
}

uk_chest *uk_chest_load(const char *path, const char *system_path,
                        uk_chest *previous, uk_chest_log_fn log, void *ud)
{
    char user[4096];
    const char *cand[2];
    int n = 0;
    if (path)
        cand[n++] = path;
    else if (uk_chest_user_path(user, sizeof user))
        cand[n++] = user;
    if (system_path)
        cand[n++] = system_path;
    for (int i = 0; i < n; i++) {
        uk_chest *c = uk_chest_parse_file(cand[i], log, ud);
        if (c)
            return loaded(c, previous);
        bool missing = errno == ENOENT;
        if (missing && !(path && i == 0))
            continue;
        if (missing)
            file_say(log, ud, cand[i], "no such file");
        if (previous) {
            if (log)
                log(ud, cand[i], 0, false, "keeping the menus as they were");
            return previous;
        }
    }
    uk_chest *c = uk_chest_parse(uk_chest_default_text, uk_chest_default_text_len,
                                 BUILTIN, log, ud);
    return c ? loaded(c, previous) : previous;
}
