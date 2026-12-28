/* SPDX-License-Identifier: MIT */
/* ukt_config.c - ukiyoe-term's settings and termrc files (ukt_config.h). */
#include "ukt_config.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ukt_screen.h"

/* The defaults; data/termrc spells them out (a test keeps them equal). */
static const uint32_t default_palette[16] = {
    0x000000, 0xB21818, 0x1A8A1A, 0xA07000, 0x1D2B9C, 0x9A1A9A, 0x138A8A,
    0xBFBFBF, 0x686868, 0xE03030, 0x30B030, 0xD0A000, 0x4060E0, 0xC040C0,
    0x20B0B0, 0xFFFFFF,
};

void ukt_config_defaults(ukt_config *c)
{
    memset(c, 0, sizeof *c);
    c->background = 0xE8E4D8;   /* the desktop's field color */
    c->foreground = 0x000000;
    c->cursor = 0x1D2B5C;       /* the desktop's indigo */
    c->cursor_text = 0xE8E4D8;
    c->selection = 0x98A6C6;
    c->selection_text = 0x000000;
    c->has_bold = false;
    c->bold_bright = false;
    memcpy(c->palette, default_palette, sizeof c->palette);
    c->columns = 80;
    c->rows = 24;
    c->scrollback = 1000;
    c->login_shell = false;
    snprintf(c->term, sizeof c->term, "%s", "xterm-256color");
    c->backspace_del = true;
    c->visual_bell = true;
}

/* ---- Colors ----------------------------------------------------------- */

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    ch = tolower(ch);
    return ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
}

/* n hex digits (1..4) scaled to 0..255. */
static bool hex_channel(const char *s, size_t n, uint32_t *out)
{
    if (n < 1 || n > 4)
        return false;
    uint32_t v = 0;
    for (size_t i = 0; i < n; i++) {
        int h = hexval((unsigned char)s[i]);
        if (h < 0)
            return false;
        v = v * 16 + (uint32_t)h;
    }
    uint32_t max = (1u << (4 * n)) - 1;
    *out = (v * 255 + max / 2) / max;
    return true;
}

static const struct {
    const char *name;
    uint32_t    rgb;
} names[] = {
    { "black", 0x000000 },   { "red", 0xCD0000 },
    { "green", 0x00CD00 },   { "yellow", 0xCDCD00 },
    { "blue", 0x0000EE },    { "magenta", 0xCD00CD },
    { "cyan", 0x00CDCD },    { "white", 0xE5E5E5 },
    { "gray", 0x7F7F7F },    { "grey", 0x7F7F7F },
    { "brightblack", 0x7F7F7F }, { "brightred", 0xFF0000 },
    { "brightgreen", 0x00FF00 }, { "brightyellow", 0xFFFF00 },
    { "brightblue", 0x5C5CFF },  { "brightmagenta", 0xFF00FF },
    { "brightcyan", 0x00FFFF },  { "brightwhite", 0xFFFFFF },
    { "indigo", 0x1D2B5C },  { "cream", 0xE8E4D8 },
};

bool ukt_parse_color(const char *s, uint32_t *rgb)
{
    size_t n = strlen(s);
    if (s[0] == '#') {
        uint32_t r, g, b;
        if (n == 4 && hex_channel(s + 1, 1, &r) && hex_channel(s + 2, 1, &g) &&
            hex_channel(s + 3, 1, &b)) {
            *rgb = r << 16 | g << 8 | b;
            return true;
        }
        if (n == 7 && hex_channel(s + 1, 2, &r) && hex_channel(s + 3, 2, &g) &&
            hex_channel(s + 5, 2, &b)) {
            *rgb = r << 16 | g << 8 | b;
            return true;
        }
        return false;
    }
    if (!strncmp(s, "rgb:", 4)) {
        const char *p = s + 4;
        uint32_t ch[3];
        for (int i = 0; i < 3; i++) {
            const char *end = i < 2 ? strchr(p, '/') : p + strlen(p);
            if (!end || !hex_channel(p, (size_t)(end - p), &ch[i]))
                return false;
            p = end + (i < 2);
        }
        *rgb = ch[0] << 16 | ch[1] << 8 | ch[2];
        return true;
    }
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        const char *a = names[i].name, *b = s;
        while (*a && tolower((unsigned char)*b) == *a)
            a++, b++;
        if (!*a && !*b) {
            *rgb = names[i].rgb;
            return true;
        }
    }
    return false;
}

uint32_t ukt_config_rgb(const ukt_config *c, uint32_t color, bool fg)
{
    uint32_t v = UKT_COLOR_VALUE(color);
    switch (UKT_COLOR_KIND(color)) {
    case UKT_COLOR_RGB:
        return v;
    case UKT_COLOR_INDEXED:
        v &= 0xFF;
        if (v < 16)
            return c->palette[v];
        if (v < 232) {
            static const uint32_t steps[6] = { 0, 95, 135, 175, 215, 255 };
            v -= 16;
            return steps[v / 36] << 16 | steps[(v / 6) % 6] << 8 |
                   steps[v % 6];
        }
        v = 8 + (v - 232) * 10;
        return v << 16 | v << 8 | v;
    default:
        return fg ? c->foreground : c->background;
    }
}

/* ---- termrc --------------------------------------------------------------- */

typedef struct {
    const char       *source;
    unsigned          line;
    ukt_config_report report;
    void             *ud;
    int               errors;
} ctx;

static void say(ctx *x, bool error, const char *fmt, const char *a)
{
    char msg[UKT_PATH_MAX + 256];
    snprintf(msg, sizeof msg, fmt, a);
    if (error)
        x->errors++;
    if (x->report)
        x->report(x->ud, x->source, x->line, error, msg);
}

static bool parse_int(const char *v, int lo, int hi, int *out)
{
    char *end;
    errno = 0;
    long n = strtol(v, &end, 10);
    if (errno || end == v || *end || n < lo || n > hi)
        return false;
    *out = (int)n;
    return true;
}

static bool parse_bool(const char *v, bool *out)
{
    static const char *const yes[] = { "yes", "on", "true", "1" };
    static const char *const no[] = { "no", "off", "false", "0" };
    for (int i = 0; i < 4; i++) {
        if (!strcmp(v, yes[i])) {
            *out = true;
            return true;
        }
        if (!strcmp(v, no[i])) {
            *out = false;
            return true;
        }
    }
    return false;
}

static void setting(ukt_config *c, ctx *x, const char *key, const char *v)
{
    static const struct {
        const char *key;
        size_t      off;
    } colors[] = {
        { "background", offsetof(ukt_config, background) },
        { "foreground", offsetof(ukt_config, foreground) },
        { "cursor", offsetof(ukt_config, cursor) },
        { "cursor-text", offsetof(ukt_config, cursor_text) },
        { "selection", offsetof(ukt_config, selection) },
        { "selection-text", offsetof(ukt_config, selection_text) },
    };
    uint32_t rgb;
    for (size_t i = 0; i < sizeof colors / sizeof colors[0]; i++)
        if (!strcmp(key, colors[i].key)) {
            if (!ukt_parse_color(v, &rgb))
                say(x, true, "not a color: %s", v);
            else
                *(uint32_t *)(void *)((char *)c + colors[i].off) = rgb;
            return;
        }
    if (!strncmp(key, "color", 5) && isdigit((unsigned char)key[5])) {
        int i;
        if (!parse_int(key + 5, 0, 15, &i))
            say(x, true, "no such color: %s (color0 to color15)", key);
        else if (!ukt_parse_color(v, &rgb))
            say(x, true, "not a color: %s", v);
        else
            c->palette[i] = rgb;
        return;
    }
    if (!strcmp(key, "bold")) {
        if (!strcmp(v, "none"))
            c->has_bold = false;
        else if (ukt_parse_color(v, &rgb)) {
            c->bold = rgb;
            c->has_bold = true;
        } else
            say(x, true, "not a color (or none): %s", v);
        return;
    }
    int n;
    if (!strcmp(key, "columns") || !strcmp(key, "rows") ||
        !strcmp(key, "scrollback")) {
        bool sb = key[0] == 's';
        if (!parse_int(v, sb ? 0 : 2, sb ? 100000 : 500, &n))
            say(x, true, sb ? "not a number of lines (0 to 100000): %s"
                            : "not a size (2 to 500): %s",
                v);
        else if (key[0] == 'c')
            c->columns = n;
        else if (key[0] == 'r')
            c->rows = n;
        else
            c->scrollback = n;
        return;
    }
    bool b;
    if (!strcmp(key, "login-shell") || !strcmp(key, "bold-bright")) {
        if (!parse_bool(v, &b))
            say(x, true, "not yes or no: %s", v);
        else if (key[0] == 'l')
            c->login_shell = b;
        else
            c->bold_bright = b;
        return;
    }
    if (!strcmp(key, "shell")) {
        if (v[0] != '/' && strcmp(v, "default"))
            say(x, true, "not an absolute path (or default): %s", v);
        else if (strlen(v) >= sizeof c->shell)
            say(x, true, "path too long: %s", v);
        else
            snprintf(c->shell, sizeof c->shell, "%s",
                     strcmp(v, "default") ? v : "");
        return;
    }
    if (!strcmp(key, "term")) {
        if (strlen(v) >= sizeof c->term || strchr(v, '='))
            say(x, true, "not a terminal type: %s", v);
        else
            snprintf(c->term, sizeof c->term, "%s", v);
        return;
    }
    if (!strcmp(key, "backspace")) {
        if (!strcmp(v, "del"))
            c->backspace_del = true;
        else if (!strcmp(v, "bs"))
            c->backspace_del = false;
        else
            say(x, true, "not del or bs: %s", v);
        return;
    }
    if (!strcmp(key, "bell")) {
        if (!strcmp(v, "visible"))
            c->visual_bell = true;
        else if (!strcmp(v, "none"))
            c->visual_bell = false;
        else
            say(x, true, "not visible or none: %s", v);
        return;
    }
    say(x, false, "unknown setting %s (ignored)", key);
}

static bool blank(char ch) { return ch == ' ' || ch == '\t' || ch == '\r'; }

/* KEY VALUE, a comment ("#" at the start, or " #" after the value; a
 * value may itself start with '#'), or nothing. */
static void parse_line(ukt_config *c, ctx *x, char *s)
{
    while (blank(*s))
        s++;
    if (!*s || *s == '#')
        return;
    char *key = s;
    while (*s && !blank(*s))
        s++;
    if (*s)
        *s++ = '\0';
    while (blank(*s))
        s++;
    char *val = s;
    for (char *q = val + 1; *val && *q; q++)
        if (*q == '#' && blank(q[-1])) {
            *q = '\0';
            break;
        }
    size_t vl = strlen(val);
    while (vl && blank(val[vl - 1]))
        val[--vl] = '\0';
    if (!*val)
        say(x, true, "%s has no value", key);
    else
        setting(c, x, key, val);
}

int ukt_config_parse(ukt_config *c, const char *text, const char *source,
                     ukt_config_report report, void *ud)
{
    ctx x = { source ? source : "termrc", 0, report, ud, 0 };
    const char *p = text;
    while (*p) {
        x.line++;
        const char *end = strchr(p, '\n');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        char buf[UKT_PATH_MAX + 128];
        if (len >= sizeof buf) {
            say(&x, true, "line too long%s", "");
        } else {
            memcpy(buf, p, len);
            buf[len] = '\0';
            parse_line(c, &x, buf);
        }
        if (!end)
            break;
        p = end + 1;
    }
    return x.errors;
}

int ukt_config_load(ukt_config *c, const char *path,
                    ukt_config_report report, void *ud)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    size_t cap = 4096, len = 0;
    char *text = malloc(cap);
    size_t n;
    while (text && (n = fread(text + len, 1, cap - len - 1, f)) > 0) {
        len += n;
        if (len + 1 == cap) {
            if (cap >= (1u << 20)) {
                free(text);
                text = NULL;
                errno = EFBIG;
                break;
            }
            char *t = realloc(text, cap * 2);
            if (!t) {
                free(text);
                text = NULL;
                break;
            }
            text = t;
            cap *= 2;
        }
    }
    int e = errno;
    bool bad = ferror(f);
    fclose(f);
    if (!text || bad) {
        free(text);
        errno = bad ? EIO : e;
        return -1;
    }
    text[len] = '\0';
    if (memchr(text, '\0', len)) {
        free(text);
        if (report)
            report(ud, path, 0, true, "not a text file");
        return 1;
    }
    int r = ukt_config_parse(c, text, path, report, ud);
    free(text);
    return r;
}

bool ukt_config_user_path(char *buf, size_t cap)
{
    const char *x = getenv("XDG_CONFIG_HOME");
    const char *h = getenv("HOME");
    int n;
    if (x && x[0] == '/')
        n = snprintf(buf, cap, "%s/ukiyoe/termrc", x);
    else if (h && h[0])
        n = snprintf(buf, cap, "%s/.config/ukiyoe/termrc", h);
    else
        return false;
    return n > 0 && (size_t)n < cap;
}
