/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * zic: the time zone compiler. It reads the tz database's source (Rule,
 * Zone and Link lines; any unambiguous prefix of a keyword, as the
 * compact tzdata.zi uses) and writes a TZif file (RFC 8536) for each
 * zone, under the directory given by -d.
 *
 *      zic [-d directory] [-l localtime] [-b slim|fat] file...
 *
 * Each file is version 2, or 3 if its TZ string needs the extensions:
 * an empty version 1 block, 64-bit transitions from the zone's first
 * through 2037 (or the last year the source names, if later), then the
 * POSIX TZ string that goes on from there. A link is a hard link to its
 * target, or a copy where one cannot be made. -b is accepted and
 * ignored; leap seconds (-L) are not supported.
 *
 * How a zone's lines become transitions follows the tz source format's
 * semantics: each line's rules are applied year by year, earliest first,
 * a rule's wall-clock time being read with the save in effect before it;
 * a line starts with the type its rules had at that instant, and its
 * UNTIL is read in the time it ends in.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

typedef int64_t zt;                     /* seconds */

#define YEAR_MIN        (-500000000LL)  /* "minimum" */
#define YEAR_MAX        500000000LL     /* "maximum" */
#define TIME_MIN        INT64_MIN
#define TIME_MAX        INT64_MAX
#define SECSPERDAY      86400
#define LAST_YEAR       2037            /* transitions through at least */

enum { DC_DOM, DC_GEQ, DC_LEQ };

struct rule {
        const char      *file;
        int             line;
        char            *name;
        zt              loyear, hiyear;
        int             hiwasnum;       /* TO was a number */
        int             month;          /* 0-11 */
        int             dycode;
        int             dom;            /* DC_LEQ "last": the leap month's length */
        int             wday;           /* 0: Sunday */
        zt              tod;
        int             todisstd, todisut;
        zt              save;
        int             isdst;
        char            *letters;
        /* While a zone is written. */
        int             todo;
        zt              temp;
};

struct zline {
        const char      *file;
        int             line;
        char            *name;          /* the zone's, on its first line */
        zt              stdoff;
        char            *rulename;      /* NULL: none, or a fixed save */
        zt              save;
        int             isdst;
        char            *format;        /* "%z" made "%s", fmtz set */
        int             fmtz;
        int             hasuntil;
        struct rule     until;
        zt              untiltime;      /* local, as the until's suffix says */
        struct rule     **rules;
        int             nrules;
};

struct link {
        const char      *file;
        int             line;
        char            *target, *name;
};

static struct rule *rules;
static int nrules, arules;
static struct zline *zlines;
static int nzlines, azlines;
static struct link *links;
static int nlinks, alinks;
static zt min_year = YEAR_MAX, max_year = YEAR_MIN;
static const char *dir = ".";
static const char *cur_file;
static int cur_line;
static int errors;
static const char *progname = "zic";

static const int mdays[2][12] = {
        { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 },
        { 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 },
};

static void
error(const char *fmt, ...)
{
        va_list ap;

        if (cur_file != NULL)
                fprintf(stderr, "%s: \"%s\", line %d: ", progname, cur_file,
                    cur_line);
        else
                fprintf(stderr, "%s: ", progname);
        va_start(ap, fmt);
        vfprintf(stderr, fmt, ap);
        va_end(ap);
        fputc('\n', stderr);
        errors++;
}

static void *
xrealloc(void *p, size_t n)
{
        if ((p = realloc(p, n == 0 ? 1 : n)) == NULL) {
                fprintf(stderr, "%s: out of memory\n", progname);
                exit(1);
        }
        return p;
}

static char *
xstrdup(const char *s)
{
        size_t n = strlen(s) + 1;

        return memcpy(xrealloc(NULL, n), s, n);
}

#define GROW(a, n, cap) do {                                            \
                if ((n) == (cap)) {                                     \
                        (cap) = (cap) == 0 ? 64 : (cap) * 2;            \
                        (a) = xrealloc((a), (size_t)(cap) * sizeof(*(a))); \
                }                                                       \
        } while (0)

static int
isleap(zt y)
{
        return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

/* Days from 1970-01-01 to the date (month 1-12; proleptic Gregorian). */
static zt
days_from_civil(zt y, int m, int d)
{
        zt era, yoe, doy, doe;

        y -= m <= 2;
        era = (y >= 0 ? y : y - 399) / 400;
        yoe = y - era * 400;
        doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
        doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        return era * 146097 + doe - 719468;
}

/* --- Words: keywords by any unambiguous prefix, case aside. --- */

struct word {
        const char      *name;
        int             value;
};

static const struct word line_words[] = {
        { "Rule", 'R' }, { "Zone", 'Z' }, { "Link", 'L' }, { NULL, 0 }
};

static const struct word month_words[] = {
        { "January", 0 }, { "February", 1 }, { "March", 2 }, { "April", 3 },
        { "May", 4 }, { "June", 5 }, { "July", 6 }, { "August", 7 },
        { "September", 8 }, { "October", 9 }, { "November", 10 },
        { "December", 11 }, { NULL, 0 }
};

static const struct word wday_words[] = {
        { "Sunday", 0 }, { "Monday", 1 }, { "Tuesday", 2 },
        { "Wednesday", 3 }, { "Thursday", 4 }, { "Friday", 5 },
        { "Saturday", 6 }, { NULL, 0 }
};

static const struct word last_words[] = {
        { "lastSunday", 0 }, { "lastMonday", 1 }, { "lastTuesday", 2 },
        { "lastWednesday", 3 }, { "lastThursday", 4 }, { "lastFriday", 5 },
        { "lastSaturday", 6 }, { NULL, 0 }
};

static const struct word from_words[] = {
        { "minimum", 0 }, { NULL, 0 }
};

static const struct word to_words[] = {
        { "minimum", 0 }, { "maximum", 1 }, { "only", 2 }, { NULL, 0 }
};

static int
prefix(const char *word, const char *name)
{
        for (; *word != '\0'; word++, name++)
                if (tolower((unsigned char)*word) !=
                    tolower((unsigned char)*name))
                        return 0;
        return 1;
}

/* The entry word names (exactly, or as the one entry it begins), or NULL. */
static const struct word *
lookup(const char *word, const struct word *table)
{
        const struct word *found = NULL;

        if (*word == '\0')
                return NULL;
        for (const struct word *w = table; w->name != NULL; w++)
                if (strcasecmp(word, w->name) == 0)
                        return w;
        for (const struct word *w = table; w->name != NULL; w++)
                if (prefix(word, w->name)) {
                        if (found != NULL)
                                return NULL;    /* ambiguous */
                        found = w;
                }
        return found;
}

/* --- Fields. --- */

static int
getnum(const char **sp, zt *v)
{
        const char *s = *sp;
        zt n = 0;

        if (!isdigit((unsigned char)*s))
                return -1;
        for (; isdigit((unsigned char)*s); s++) {
                if (n > (INT64_MAX - 9) / 10)
                        return -1;
                n = n * 10 + (*s - '0');
        }
        *sp = s;
        *v = n;
        return 0;
}

/* [-]h[:mm[:ss[.frac]]], or "-" for 0. The seconds; -1 on error. */
static int
gethms(const char *s, zt *v)
{
        zt h, m = 0, sec = 0;
        int neg = 0;

        if (strcmp(s, "-") == 0) {
                *v = 0;
                return 0;
        }
        if (*s == '-') {
                neg = 1;
                s++;
        }
        if (getnum(&s, &h) != 0)
                return -1;
        if (*s == ':') {
                s++;
                if (getnum(&s, &m) != 0 || m >= 60)
                        return -1;
                if (*s == ':') {
                        s++;
                        if (getnum(&s, &sec) != 0 || sec >= 61)
                                return -1;
                        if (*s == '.') {
                                /* Fractions round to the nearest, even on .5. */
                                int first = s[1] - '0', rest = 0;

                                if (!isdigit((unsigned char)s[1]))
                                        return -1;
                                for (s += 2; isdigit((unsigned char)*s); s++)
                                        rest |= *s != '0';
                                if (first > 5 || (first == 5 &&
                                    (rest || sec % 2 != 0)))
                                        sec++;
                        }
                }
        }
        if (*s != '\0' || h > 24 * 7 * 1000)
                return -1;
        *v = h * 3600 + m * 60 + sec;
        if (neg)
                *v = -*v;
        return 0;
}

/* A time with an optional suffix: w (wall), s (standard), u, g, z (UT). */
static int
gettod(const char *s, zt *v, int *isstd, int *isut)
{
        char buf[64];
        size_t n = strlen(s);

        *isstd = *isut = 0;
        if (n == 0 || n >= sizeof(buf))
                return -1;
        memcpy(buf, s, n + 1);
        switch (buf[n - 1]) {
        case 's':
                *isstd = 1;
                buf[--n] = '\0';
                break;
        case 'u': case 'g': case 'z':
                *isstd = *isut = 1;
                buf[--n] = '\0';
                break;
        case 'w':
                buf[--n] = '\0';
                break;
        }
        return gethms(buf, v);
}

/* The ON field: "5", "lastSun", "Sun>=8", "Sun<=25". */
static int
getday(const char *s, struct rule *r)
{
        const struct word *w;
        const char *op;
        char buf[32];
        zt d;

        if ((w = lookup(s, last_words)) != NULL) {
                r->dycode = DC_LEQ;
                r->wday = w->value;
                r->dom = mdays[1][r->month];
                return 0;
        }
        if ((op = strstr(s, ">=")) != NULL || (op = strstr(s, "<=")) != NULL) {
                if ((size_t)(op - s) >= sizeof(buf))
                        return -1;
                memcpy(buf, s, (size_t)(op - s));
                buf[op - s] = '\0';
                if ((w = lookup(buf, wday_words)) == NULL)
                        return -1;
                r->dycode = op[0] == '>' ? DC_GEQ : DC_LEQ;
                r->wday = w->value;
                s = op + 2;
        } else {
                r->dycode = DC_DOM;
        }
        if (getnum(&s, &d) != 0 || *s != '\0' || d < 1 ||
            d > mdays[1][r->month])
                return -1;
        r->dom = (int)d;
        return 0;
}

static int
getyear(const char *s, zt *y)
{
        int neg = 0;

        if (*s == '-') {
                neg = 1;
                s++;
        }
        if (getnum(&s, y) != 0 || *s != '\0' || *y >= YEAR_MAX)
                return -1;
        if (neg)
                *y = -*y;
        return 0;
}

static void
note_year(zt y)
{
        if (y != YEAR_MIN && y != YEAR_MAX) {
                if (y < min_year)
                        min_year = y;
                if (y > max_year)
                        max_year = y;
        }
}

/* --- Lines. --- */

static void
do_rule(char **f, int n)
{
        struct rule r;
        const struct word *w;

        if (n != 10) {
                error("a Rule line has 10 fields");
                return;
        }
        memset(&r, 0, sizeof(r));
        r.file = cur_file;
        r.line = cur_line;
        r.name = xstrdup(f[1]);
        if ((w = lookup(f[2], from_words)) != NULL)
                r.loyear = YEAR_MIN;
        else if (getyear(f[2], &r.loyear) != 0) {
                error("bad FROM year \"%s\"", f[2]);
                return;
        }
        if ((w = lookup(f[3], to_words)) != NULL) {
                r.hiyear = w->value == 0 ? YEAR_MIN :
                    w->value == 1 ? YEAR_MAX : r.loyear;
        } else if (getyear(f[3], &r.hiyear) != 0) {
                error("bad TO year \"%s\"", f[3]);
                return;
        } else {
                r.hiwasnum = 1;
        }
        if (r.loyear > r.hiyear) {
                error("FROM is after TO");
                return;
        }
        note_year(r.loyear);
        note_year(r.hiyear);
        if (strcmp(f[4], "-") != 0 && strcmp(f[4], "") != 0) {
                error("year types are not supported");
                return;
        }
        if ((w = lookup(f[5], month_words)) == NULL) {
                error("bad month \"%s\"", f[5]);
                return;
        }
        r.month = w->value;
        if (getday(f[6], &r) != 0) {
                error("bad day \"%s\"", f[6]);
                return;
        }
        if (gettod(f[7], &r.tod, &r.todisstd, &r.todisut) != 0) {
                error("bad time \"%s\"", f[7]);
                return;
        }
        {
                char buf[64];
                size_t len = strlen(f[8]);
                int dst = -1;

                if (len == 0 || len >= sizeof(buf)) {
                        error("bad SAVE \"%s\"", f[8]);
                        return;
                }
                memcpy(buf, f[8], len + 1);
                if (buf[len - 1] == 'd' || buf[len - 1] == 's') {
                        dst = buf[len - 1] == 'd';
                        buf[len - 1] = '\0';
                }
                if (gethms(buf, &r.save) != 0) {
                        error("bad SAVE \"%s\"", f[8]);
                        return;
                }
                r.isdst = dst >= 0 ? dst : r.save != 0;
        }
        r.letters = xstrdup(strcmp(f[9], "-") == 0 ? "" : f[9]);
        GROW(rules, nrules, arules);
        rules[nrules++] = r;
}

/* STDOFF RULES FORMAT [UNTIL]: f[0] is STDOFF. 0, or -1. */
static int
do_zline(char **f, int n, char *name)
{
        struct zline z;
        const struct word *w;
        char *pct;

        if (n < 3 || n > 7) {
                error("wrong number of fields on a Zone line");
                return -1;
        }
        memset(&z, 0, sizeof(z));
        z.file = cur_file;
        z.line = cur_line;
        z.name = name;
        if (gethms(f[0], &z.stdoff) != 0) {
                error("bad STDOFF \"%s\"", f[0]);
                return -1;
        }
        if (strcmp(f[1], "-") == 0 || strcmp(f[1], "") == 0) {
                z.save = 0;
        } else if (isdigit((unsigned char)f[1][0]) || (f[1][0] == '-' &&
            isdigit((unsigned char)f[1][1]))) {
                char buf[64];
                size_t len = strlen(f[1]);
                int dst = -1;

                if (len >= sizeof(buf)) {
                        error("bad RULES \"%s\"", f[1]);
                        return -1;
                }
                memcpy(buf, f[1], len + 1);
                if (buf[len - 1] == 'd' || buf[len - 1] == 's') {
                        dst = buf[len - 1] == 'd';
                        buf[len - 1] = '\0';
                }
                if (gethms(buf, &z.save) != 0) {
                        error("bad RULES \"%s\"", f[1]);
                        return -1;
                }
                z.isdst = dst >= 0 ? dst : z.save != 0;
        } else {
                z.rulename = xstrdup(f[1]);
        }
        z.format = xstrdup(f[2]);
        if ((pct = strchr(z.format, '%')) != NULL) {
                if ((pct[1] != 's' && pct[1] != 'z') ||
                    strchr(pct + 2, '%') != NULL ||
                    strchr(z.format, '/') != NULL) {
                        error("bad FORMAT \"%s\"", f[2]);
                        return -1;
                }
                if (pct[1] == 'z') {
                        z.fmtz = 1;
                        pct[1] = 's';
                }
        }
        if (n > 3) {
                struct rule *u = &z.until;

                z.hasuntil = 1;
                u->month = 0;
                u->dycode = DC_DOM;
                u->dom = 1;
                if (getyear(f[3], &u->loyear) != 0) {
                        error("bad UNTIL year \"%s\"", f[3]);
                        return -1;
                }
                u->hiyear = u->loyear;
                note_year(u->loyear);
                if (n > 4) {
                        if ((w = lookup(f[4], month_words)) == NULL) {
                                error("bad UNTIL month \"%s\"", f[4]);
                                return -1;
                        }
                        u->month = w->value;
                }
                if (n > 5 && getday(f[5], u) != 0) {
                        error("bad UNTIL day \"%s\"", f[5]);
                        return -1;
                }
                if (n > 6 && gettod(f[6], &u->tod, &u->todisstd,
                    &u->todisut) != 0) {
                        error("bad UNTIL time \"%s\"", f[6]);
                        return -1;
                }
        }
        GROW(zlines, nzlines, azlines);
        zlines[nzlines++] = z;
        return 0;
}

/* Splits a line into fields: blanks between, "quotes" around. */
static int
split(char *s, char **f, int max)
{
        int n = 0;

        for (;;) {
                while (isspace((unsigned char)*s))
                        s++;
                if (*s == '\0' || *s == '#')
                        return n;
                if (n == max)
                        return -1;
                f[n++] = s;
                {
                        char *o = s;

                        while (*s != '\0' && !isspace((unsigned char)*s) &&
                            *s != '#') {
                                if (*s == '"') {
                                        for (s++; *s != '"'; s++) {
                                                if (*s == '\0')
                                                        return -1;
                                                *o++ = *s;
                                        }
                                        s++;
                                } else {
                                        *o++ = *s++;
                                }
                        }
                        if (*s == '#') {
                                *o = '\0';
                                return n;
                        }
                        if (*s != '\0')
                                s++;
                        *o = '\0';
                }
        }
}

static void
infile(const char *name)
{
        FILE *fp;
        char buf[1024];
        char *f[16];
        int n, cont = 0;

        if (strcmp(name, "-") == 0)
                fp = stdin;
        else if ((fp = fopen(name, "r")) == NULL) {
                fprintf(stderr, "%s: %s: %s\n", progname, name,
                    strerror(errno));
                errors++;
                return;
        }
        cur_file = xstrdup(name);
        cur_line = 0;
        while (fgets(buf, sizeof(buf), fp) != NULL) {
                const struct word *w;

                cur_line++;
                if (strchr(buf, '\n') == NULL && !feof(fp)) {
                        error("line too long");
                        break;
                }
                if ((n = split(buf, f, 16)) < 0) {
                        error("bad quoting, or too many fields");
                        continue;
                }
                if (n == 0)
                        continue;
                if (cont) {
                        cont = do_zline(f, n, NULL) == 0 && n > 3;
                        continue;
                }
                if ((w = lookup(f[0], line_words)) == NULL) {
                        error("unknown line \"%s\"", f[0]);
                        continue;
                }
                switch (w->value) {
                case 'R':
                        do_rule(f, n);
                        break;
                case 'Z':
                        if (n < 5) {
                                error("a Zone line has 5 to 9 fields");
                                break;
                        }
                        for (int i = 0; i < nzlines; i++)
                                if (zlines[i].name != NULL &&
                                    strcmp(zlines[i].name, f[1]) == 0) {
                                        error("zone \"%s\" again", f[1]);
                                        break;
                                }
                        cont = do_zline(f + 2, n - 2, xstrdup(f[1])) == 0 &&
                            n > 5;
                        break;
                case 'L':
                        if (n != 3) {
                                error("a Link line has 3 fields");
                                break;
                        }
                        GROW(links, nlinks, alinks);
                        links[nlinks].file = cur_file;
                        links[nlinks].line = cur_line;
                        links[nlinks].target = xstrdup(f[1]);
                        links[nlinks].name = xstrdup(f[2]);
                        nlinks++;
                        break;
                }
        }
        if (cont)
                error("the input ends where a continuation line should be");
        if (fp != stdin)
                fclose(fp);
        cur_file = NULL;
}

/* --- Times. --- */

/* The rule's transition in year y: local seconds, as its suffix says. */
static zt
rpytime(const struct rule *r, zt y)
{
        zt day;
        int dom = r->dom, wd;

        if (y == YEAR_MIN)
                return TIME_MIN;
        if (y == YEAR_MAX)
                return TIME_MAX;
        if (r->month == 1 && dom == 29 && !isleap(y)) {
                if (r->dycode == DC_LEQ)
                        dom = 28;
                else
                        return TIME_MAX;        /* checked when read */
        }
        day = days_from_civil(y, r->month + 1, dom);
        if (r->dycode != DC_DOM) {
                wd = (int)(((day % 7) + 7 + 4) % 7);    /* 1970-01-01: Thu */
                while (wd != r->wday) {
                        if (r->dycode == DC_GEQ) {
                                day++;
                                wd = (wd + 1) % 7;
                        } else {
                                day--;
                                wd = (wd + 6) % 7;
                        }
                }
        }
        return day * SECSPERDAY + r->tod;
}

/* --- Types, transitions, abbreviations. --- */

struct ttype {
        zt              utoff;
        int             isdst;
        char            abbr[32];
};

struct trans {
        zt              at;
        int             type;
};

static struct ttype *types;
static int ntypes, atypes;
static struct trans *trans;
static int ntrans, atrans;

static int
addtype(zt utoff, const char *abbr, int isdst)
{
        for (int i = 0; i < ntypes; i++)
                if (types[i].utoff == utoff && types[i].isdst == isdst &&
                    strcmp(types[i].abbr, abbr) == 0)
                        return i;
        if (strlen(abbr) >= sizeof(types[0].abbr)) {
                error("abbreviation \"%s\" is too long", abbr);
                return 0;
        }
        GROW(types, ntypes, atypes);
        types[ntypes].utoff = utoff;
        types[ntypes].isdst = isdst;
        strcpy(types[ntypes].abbr, abbr);
        return ntypes++;
}

static void
addtt(zt at, int type)
{
        GROW(trans, ntrans, atrans);
        trans[ntrans].at = at;
        trans[ntrans].type = type;
        ntrans++;
}

/* +hh, +hhmm or +hhmmss: the %z abbreviation. */
static void
abbroffset(char *buf, zt off)
{
        char sign = '+';
        zt s, m, h;

        if (off < 0) {
                sign = '-';
                off = -off;
        }
        s = off % 60;
        m = off / 60 % 60;
        h = off / 3600;
        if (h >= 100) {
                error("%%z offset out of range");
                h = 99;
        }
        if (s != 0)
                sprintf(buf, "%c%02d%02d%02d", sign, (int)h, (int)m, (int)s);
        else if (m != 0)
                sprintf(buf, "%c%02d%02d", sign, (int)h, (int)m);
        else
                sprintf(buf, "%c%02d", sign, (int)h);
}

/*
 * The abbreviation of zone line z with a rule's letters (NULL: none, so
 * %s cannot be used), in DST or not, with save. Quoted (<...>) for a TZ
 * string if it is not all letters. Its length; -1 if it cannot be made.
 */
static int
doabbr(char *buf, size_t size, const struct zline *z, const char *letters,
    int isdst, zt save, int quote)
{
        const char *slash = strchr(z->format, '/');
        char lbuf[16], tmp[64];
        size_t len;
        const char *p;

        if (slash == NULL) {
                if (z->fmtz) {
                        abbroffset(lbuf, z->stdoff + save);
                        letters = lbuf;
                } else if (strstr(z->format, "%s") != NULL &&
                    letters == NULL) {
                        return -1;
                }
                if (letters == NULL)
                        letters = "";
                if ((p = strstr(z->format, "%s")) != NULL)
                        snprintf(tmp, sizeof(tmp), "%.*s%s%s",
                            (int)(p - z->format), z->format, letters, p + 2);
                else
                        snprintf(tmp, sizeof(tmp), "%s", z->format);
        } else if (isdst) {
                snprintf(tmp, sizeof(tmp), "%s", slash + 1);
        } else {
                snprintf(tmp, sizeof(tmp), "%.*s", (int)(slash - z->format),
                    z->format);
        }
        len = strlen(tmp);
        if (quote) {
                for (p = tmp; isalpha((unsigned char)*p); p++)
                        continue;
                if (len == 0 || *p != '\0') {
                        if (len + 3 > size)
                                return -1;
                        snprintf(buf, size, "<%s>", tmp);
                        return (int)len + 2;
                }
        }
        if (len + 1 > size)
                return -1;
        memcpy(buf, tmp, len + 1);
        return (int)len;
}

/* A POSIX offset: [-]h[:mm[:ss]]. Its length, or 0 if out of range. */
static int
stringoffset(char *buf, zt off)
{
        int len = 0;
        zt h, m, s;

        if (off < 0) {
                buf[len++] = '-';
                off = -off;
        }
        s = off % 60;
        m = off / 60 % 60;
        h = off / 3600;
        if (h >= 24 * 7)
                return 0;
        len += sprintf(buf + len, "%d", (int)h);
        if (m != 0 || s != 0) {
                len += sprintf(buf + len, ":%02d", (int)m);
                if (s != 0)
                        len += sprintf(buf + len, ":%02d", (int)s);
        }
        return len;
}

/*
 * A rule as a TZ string's date and time, read in the time in effect
 * before it (standard for the DST rule, DST for the other). Sets *v3 if
 * the time needs version 3's range. 0, or -1.
 */
static int
stringrule(char *buf, const struct rule *r, zt save, zt stdoff, int *v3)
{
        zt tod = r->tod;

        if (r->dycode == DC_DOM) {
                int total = 0;

                if (r->month == 1 && r->dom == 29)
                        return -1;
                for (int m = 0; m < r->month; m++)
                        total += mdays[0][m];
                if (r->month <= 1)
                        buf += sprintf(buf, "%d", total + r->dom - 1);
                else
                        buf += sprintf(buf, "J%d", total + r->dom);
        } else {
                int week, wday = r->wday, off;

                if (r->dycode == DC_GEQ) {
                        off = (r->dom - 1) % 7;
                        wday -= off;
                        tod += (zt)off * SECSPERDAY;
                        week = 1 + (r->dom - 1) / 7;
                } else if (r->dom == mdays[1][r->month]) {
                        week = 5;
                } else {
                        off = r->dom % 7;
                        wday -= off;
                        tod += (zt)off * SECSPERDAY;
                        week = r->dom / 7;
                }
                if (wday < 0)
                        wday += 7;
                buf += sprintf(buf, "M%d.%d.%d", r->month + 1, week, wday);
        }
        if (r->todisut)
                tod += stdoff;
        if (r->todisstd && !r->isdst)
                tod += save;
        if (tod != 2 * 3600) {
                *buf++ = '/';
                if (stringoffset(buf, tod) == 0)
                        return -1;
                if (tod < 0 || tod > SECSPERDAY)
                        *v3 = 1;
        } else {
                *buf = '\0';
        }
        return 0;
}

static int
rule_later(const struct rule *a, const struct rule *b)
{
        if (a == NULL)
                return 1;
        if (a->hiyear != b->hiyear)
                return a->hiyear < b->hiyear;
        if (a->month != b->month)
                return a->month < b->month;
        return a->dom < b->dom;
}

/* The zone's TZ string, from its last line. 0, or -1 if there is none. */
static int
stringzone(char *buf, size_t size, const struct zline *z, int *v3)
{
        struct rule *stdrp = NULL, *dstrp = NULL, stdr, dstr;
        char tmp[64];
        int len, n;

        *v3 = 0;
        buf[0] = '\0';
        for (int i = 0; i < z->nrules; i++) {
                struct rule *r = z->rules[i];

                if (r->hiwasnum || r->hiyear != YEAR_MAX)
                        continue;
                if (r->isdst) {
                        if (dstrp != NULL)
                                return -1;
                        dstrp = r;
                } else {
                        if (stdrp != NULL)
                                return -1;
                        stdrp = r;
                }
        }
        if (stdrp == NULL && dstrp == NULL && z->nrules > 0) {
                /* No rule runs on: the last one's state is kept. */
                struct rule *stdabbr = NULL;

                for (int i = 0; i < z->nrules; i++) {
                        struct rule *r = z->rules[i];

                        if (!r->isdst && rule_later(stdabbr, r))
                                stdabbr = r;
                        if (rule_later(stdrp, r))
                                stdrp = r;
                }
                if (stdrp != NULL && stdrp->isdst) {
                        /* DST for good: from Jan 1 to past Dec 31. */
                        memset(&dstr, 0, sizeof(dstr));
                        dstr.month = 0;
                        dstr.dycode = DC_DOM;
                        dstr.dom = 1;
                        dstr.isdst = 1;
                        dstr.save = stdrp->save;
                        dstr.letters = stdrp->letters;
                        memset(&stdr, 0, sizeof(stdr));
                        stdr.month = 11;
                        stdr.dycode = DC_DOM;
                        stdr.dom = 31;
                        stdr.tod = SECSPERDAY + stdrp->save;
                        stdr.letters = stdabbr != NULL ? stdabbr->letters :
                            "";
                        dstrp = &dstr;
                        stdrp = &stdr;
                }
        }
        if (stdrp == NULL && (z->nrules != 0 || z->isdst))
                return -1;
        len = doabbr(buf, size, z, stdrp == NULL ? "" : stdrp->letters, 0, 0,
            1);
        if (len < 0 || (n = stringoffset(tmp, -z->stdoff)) == 0)
                goto fail;
        if ((size_t)(len + n) + 1 > size)
                goto fail;
        memcpy(buf + len, tmp, (size_t)n + 1);
        len += n;
        if (dstrp == NULL)
                return 0;
        if ((n = doabbr(buf + len, size - (size_t)len, z, dstrp->letters,
            dstrp->isdst, dstrp->save, 1)) < 0)
                goto fail;
        len += n;
        if (dstrp->save != 3600) {
                if ((n = stringoffset(tmp, -(z->stdoff + dstrp->save))) == 0)
                        goto fail;
                if ((size_t)(len + n) + 1 > size)
                        goto fail;
                memcpy(buf + len, tmp, (size_t)n + 1);
                len += n;
        }
        if ((size_t)len + 64 > size)
                goto fail;
        buf[len++] = ',';
        if (stringrule(buf + len, dstrp, dstrp->save, z->stdoff, v3) != 0)
                goto fail;
        len += (int)strlen(buf + len);
        buf[len++] = ',';
        if (stringrule(buf + len, stdrp, dstrp->save, z->stdoff, v3) != 0)
                goto fail;
        return 0;
fail:
        buf[0] = '\0';
        return -1;
}

/* --- Output. --- */

static void
put32(FILE *fp, int32_t v)
{
        uint32_t u = (uint32_t)v;

        putc((int)(u >> 24), fp);
        putc((int)(u >> 16 & 0xff), fp);
        putc((int)(u >> 8 & 0xff), fp);
        putc((int)(u & 0xff), fp);
}

static void
put64(FILE *fp, int64_t v)
{
        put32(fp, (int32_t)(uint32_t)((uint64_t)v >> 32));
        put32(fp, (int32_t)(uint32_t)((uint64_t)v & 0xffffffffu));
}

static void
header(FILE *fp, char version, int timecnt, int typecnt, int charcnt)
{
        static const char zero[15];

        fwrite("TZif", 1, 4, fp);
        putc(version, fp);
        fwrite(zero, 1, 15, fp);
        put32(fp, 0);                   /* isutcnt */
        put32(fp, 0);                   /* isstdcnt */
        put32(fp, 0);                   /* leapcnt */
        put32(fp, timecnt);
        put32(fp, typecnt);
        put32(fp, charcnt);
}

static int
mkdirs(const char *path)
{
        char buf[PATH_MAX];
        char *p;

        if (strlen(path) >= sizeof(buf))
                return -1;
        strcpy(buf, path);
        for (p = buf + 1; (p = strchr(p, '/')) != NULL; p++) {
                *p = '\0';
                if (mkdir(buf, 0755) != 0 && errno != EEXIST)
                        return -1;
                *p = '/';
        }
        return 0;
}

static int
trans_cmp(const void *a, const void *b)
{
        const struct trans *x = a, *y = b;

        return x->at < y->at ? -1 : x->at > y->at;
}

/* The zone's file, from its types and transitions; default: type 0. */
static void
writezone(const char *name, const char *tzstr, int v3, int deftype)
{
        char path[PATH_MAX], tmp[PATH_MAX + 32];
        int map[256], used[256], nused = 0, toi;
        char chars[256 * 8];
        int idx[256], nchars = 0;
        FILE *fp;

        qsort(trans, (size_t)ntrans, sizeof(*trans), trans_cmp);
        /*
         * A transition no later, in local time, than the one before
         * it replaces that one; one changing nothing is dropped.
         */
        toi = 0;
        for (int from = 0; from < ntrans; from++) {
                if (toi != 0 && trans[from].at +
                    types[trans[toi - 1].type].utoff <= trans[toi - 1].at +
                    types[toi == 1 ? deftype : trans[toi - 2].type].utoff) {
                        trans[toi - 1].type = trans[from].type;
                        continue;
                }
                if (toi == 0 || types[trans[toi - 1].type].utoff !=
                    types[trans[from].type].utoff ||
                    types[trans[toi - 1].type].isdst !=
                    types[trans[from].type].isdst ||
                    strcmp(types[trans[toi - 1].type].abbr,
                    types[trans[from].type].abbr) != 0)
                        trans[toi++] = trans[from];
        }
        ntrans = toi;
        /* A first transition to the default type changes nothing. */
        while (ntrans > 0 && types[trans[0].type].utoff ==
            types[deftype].utoff && types[trans[0].type].isdst ==
            types[deftype].isdst && strcmp(types[trans[0].type].abbr,
            types[deftype].abbr) == 0) {
                memmove(trans, trans + 1, (size_t)--ntrans * sizeof(*trans));
        }

        /* The types used, the default first. */
        for (int i = 0; i < ntypes; i++)
                map[i] = -1;
        map[deftype] = nused;
        used[nused++] = deftype;
        for (int i = 0; i < ntrans; i++)
                if (map[trans[i].type] < 0) {
                        if (nused == 256) {
                                error("too many types in zone \"%s\"", name);
                                return;
                        }
                        map[trans[i].type] = nused;
                        used[nused++] = trans[i].type;
                }
        for (int i = 0; i < nused; i++) {
                const char *a = types[used[i]].abbr;
                int j;

                for (j = 0; j < nchars; j += (int)strlen(chars + j) + 1)
                        if (strcmp(chars + j, a) == 0)
                                break;
                if (j >= nchars) {
                        j = nchars;
                        strcpy(chars + j, a);
                        nchars += (int)strlen(a) + 1;
                }
                idx[i] = j;
        }
        if (nchars > 255) {
                error("too many abbreviation characters in \"%s\"", name);
                return;
        }

        snprintf(path, sizeof(path), "%s/%s", dir, name);
        snprintf(tmp, sizeof(tmp), "%s.zic%ld", path, (long)getpid());
        if (mkdirs(path) != 0 || (fp = fopen(tmp, "wb")) == NULL) {
                error("cannot create %s: %s", path, strerror(errno));
                return;
        }
        /* Version 1: no transitions, the default type alone. */
        {
                const char *a = types[deftype].abbr;
                int n = (int)strlen(a) + 1;

                header(fp, v3 ? '3' : '2', 0, 1, n);
                put32(fp, (int32_t)types[deftype].utoff);
                putc(types[deftype].isdst, fp);
                putc(0, fp);
                fwrite(a, 1, (size_t)n, fp);
        }
        header(fp, v3 ? '3' : '2', ntrans, nused, nchars);
        for (int i = 0; i < ntrans; i++)
                put64(fp, trans[i].at);
        for (int i = 0; i < ntrans; i++)
                putc(map[trans[i].type], fp);
        for (int i = 0; i < nused; i++) {
                put32(fp, (int32_t)types[used[i]].utoff);
                putc(types[used[i]].isdst, fp);
                putc(idx[i], fp);
        }
        fwrite(chars, 1, (size_t)nchars, fp);
        fprintf(fp, "\n%s\n", tzstr);
        if (fflush(fp) != 0 || ferror(fp) || fclose(fp) != 0 ||
            rename(tmp, path) != 0) {
                error("cannot write %s: %s", path, strerror(errno));
                unlink(tmp);
        }
}

/* Zone lines z[0..n): its transitions, then its file. */
static void
outzone(struct zline *z, int n)
{
        char startbuf[64], ab[64], tzstr[256];
        zt starttime = 0, startoff, untiltime = 0, save = 0, hiyear;
        int usestart, useuntil, deftype = -1, v3, type;
        int startisstd = 0, startisut = 0;

        ntypes = ntrans = 0;
        cur_file = z[0].file;
        cur_line = z[0].line;
        if (stringzone(tzstr, sizeof(tzstr), &z[n - 1], &v3) != 0)
                tzstr[0] = '\0';
        hiyear = max_year > LAST_YEAR ? max_year : LAST_YEAR;
        for (int i = 0; i < n; i++) {
                struct zline *zp = &z[i];

                cur_file = zp->file;
                cur_line = zp->line;
                usestart = i > 0;
                useuntil = i < n - 1;
                startbuf[0] = '\0';
                startoff = zp->stdoff;
                if (zp->rulename == NULL) {
                        save = zp->save;
                        if (doabbr(startbuf, sizeof(startbuf), zp, NULL,
                            zp->isdst, save, 0) < 0) {
                                error("%%s with no rules");
                                startbuf[0] = '\0';
                        }
                        type = addtype(zp->stdoff + save, startbuf,
                            zp->isdst);
                        if (usestart) {
                                addtt(starttime, type);
                                usestart = 0;
                        } else {
                                deftype = type;
                        }
                } else {
                        /* The rules' history replayed: none yet, no save. */
                        save = 0;
                        for (zt year = min_year; year <= hiyear; year++) {
                                if (useuntil && year > zp->until.hiyear)
                                        break;
                                for (int j = 0; j < zp->nrules; j++) {
                                        struct rule *r = zp->rules[j];

                                        r->todo = year >= r->loyear &&
                                            year <= r->hiyear;
                                        if (r->todo)
                                                r->temp = rpytime(r, year);
                                }
                                for (;;) {
                                        struct rule *r;
                                        zt ktime = 0, off, jtime;
                                        int k = -1;

                                        if (useuntil) {
                                                untiltime = zp->untiltime;
                                                if (!zp->until.todisut)
                                                        untiltime -=
                                                            zp->stdoff;
                                                if (!zp->until.todisstd)
                                                        untiltime -= save;
                                        }
                                        for (int j = 0; j < zp->nrules; j++) {
                                                r = zp->rules[j];
                                                if (!r->todo ||
                                                    r->temp == TIME_MIN ||
                                                    r->temp == TIME_MAX)
                                                        continue;
                                                off = r->todisut ? 0 :
                                                    zp->stdoff;
                                                if (!r->todisstd)
                                                        off += save;
                                                jtime = r->temp - off;
                                                if (k < 0 || jtime < ktime) {
                                                        k = j;
                                                        ktime = jtime;
                                                }
                                        }
                                        if (k < 0)
                                                break;
                                        r = zp->rules[k];
                                        r->todo = 0;
                                        if (useuntil && ktime >= untiltime) {
                                                if (startbuf[0] == '\0' &&
                                                    zp->stdoff + r->save ==
                                                    startoff)
                                                        (void)doabbr(startbuf,
                                                            sizeof(startbuf),
                                                            zp, r->letters,
                                                            r->isdst, r->save,
                                                            0);
                                                break;
                                        }
                                        save = r->save;
                                        if (usestart && ktime == starttime)
                                                usestart = 0;
                                        if (usestart) {
                                                if (ktime < starttime) {
                                                        startoff = zp->stdoff +
                                                            save;
                                                        (void)doabbr(startbuf,
                                                            sizeof(startbuf),
                                                            zp, r->letters,
                                                            r->isdst, r->save,
                                                            0);
                                                        continue;
                                                }
                                                if (startbuf[0] == '\0' &&
                                                    startoff == zp->stdoff +
                                                    save)
                                                        (void)doabbr(startbuf,
                                                            sizeof(startbuf),
                                                            zp, r->letters,
                                                            r->isdst, r->save,
                                                            0);
                                        }
                                        if (doabbr(ab, sizeof(ab), zp,
                                            r->letters, r->isdst, r->save,
                                            0) < 0)
                                                ab[0] = '\0';
                                        type = addtype(zp->stdoff + r->save,
                                            ab, r->isdst);
                                        if (deftype < 0 && !r->isdst)
                                                deftype = type;
                                        addtt(ktime, type);
                                }
                        }
                }
                if (usestart) {
                        int isdst = startoff != zp->stdoff;

                        if (startbuf[0] == '\0' && doabbr(startbuf,
                            sizeof(startbuf), zp, NULL, isdst, save, 0) < 0)
                                startbuf[0] = '\0';
                        if (startbuf[0] == '\0') {
                                error("cannot tell the abbreviation after "
                                    "the UNTIL time");
                        } else {
                                type = addtype(startoff, startbuf, isdst);
                                if (deftype < 0 && !isdst)
                                        deftype = type;
                                addtt(starttime, type);
                        }
                }
                if (useuntil) {
                        startisstd = zp->until.todisstd;
                        startisut = zp->until.todisut;
                        starttime = zp->untiltime;
                        if (!startisstd)
                                starttime -= save;
                        if (!startisut)
                                starttime -= zp->stdoff;
                }
        }
        if (deftype < 0)
                deftype = 0;
        if (ntypes == 0) {
                error("zone \"%s\" has no types", z[0].name);
                return;
        }
        writezone(z[0].name, tzstr, v3, deftype);
}

static int
rule_name_cmp(const void *a, const void *b)
{
        const struct rule *x = a, *y = b;
        int c = strcmp(x->name, y->name);

        if (c != 0)
                return c;
        if (x->file != y->file)
                return strcmp(x->file, y->file);
        return x->line - y->line;
}

/* Each zone line's rules, by name. */
static void
associate(void)
{
        qsort(rules, (size_t)nrules, sizeof(*rules), rule_name_cmp);
        for (int i = 0; i < nzlines; i++) {
                struct zline *z = &zlines[i];
                int lo = 0, hi = nrules;

                if (z->hasuntil)
                        z->untiltime = rpytime(&z->until, z->until.loyear);
                if (z->rulename == NULL)
                        continue;
                while (lo < hi) {
                        int mid = (lo + hi) / 2;

                        if (strcmp(rules[mid].name, z->rulename) < 0)
                                lo = mid + 1;
                        else
                                hi = mid;
                }
                for (int j = lo; j < nrules &&
                    strcmp(rules[j].name, z->rulename) == 0; j++) {
                        z->rules = xrealloc(z->rules, (size_t)(z->nrules + 1) *
                            sizeof(*z->rules));
                        z->rules[z->nrules++] = &rules[j];
                }
                if (z->nrules == 0) {
                        /* A rule name may be a fixed amount too. */
                        cur_file = z->file;
                        cur_line = z->line;
                        error("no rules named \"%s\"", z->rulename);
                        cur_file = NULL;
                }
        }
}

/* A link: a hard link to its target, else a copy. */
static void
dolink(const char *target, const char *name)
{
        char tpath[PATH_MAX], npath[PATH_MAX], buf[8192];
        FILE *in, *out;
        size_t n;

        snprintf(tpath, sizeof(tpath), "%s/%s", dir, target);
        snprintf(npath, sizeof(npath), "%s/%s", dir, name);
        if (mkdirs(npath) != 0) {
                error("cannot create %s: %s", npath, strerror(errno));
                return;
        }
        (void)unlink(npath);
        if (link(tpath, npath) == 0)
                return;
        if ((in = fopen(tpath, "rb")) == NULL ||
            (out = fopen(npath, "wb")) == NULL) {
                error("cannot link %s to %s: %s", name, target,
                    strerror(errno));
                if (in != NULL)
                        fclose(in);
                return;
        }
        while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
                fwrite(buf, 1, n, out);
        fclose(in);
        if (fclose(out) != 0)
                error("cannot write %s: %s", npath, strerror(errno));
}

static int
zone_exists(const char *name)
{
        for (int i = 0; i < nzlines; i++)
                if (zlines[i].name != NULL && strcmp(zlines[i].name, name) == 0)
                        return 1;
        return 0;
}

static void
usage(void)
{
        fprintf(stderr, "usage: %s [-d directory] [-l localtime] "
            "[-b slim|fat] file...\n", progname);
        exit(2);
}

int
main(int argc, char **argv)
{
        const char *localtime = NULL;
        int c;

        while ((c = getopt(argc, argv, "b:d:l:L:vy:")) != -1) {
                switch (c) {
                case 'b':
                        if (strcmp(optarg, "slim") != 0 &&
                            strcmp(optarg, "fat") != 0)
                                usage();
                        break;
                case 'd':
                        dir = optarg;
                        break;
                case 'l':
                        localtime = optarg;
                        break;
                case 'L':
                        fprintf(stderr, "%s: leap seconds are not "
                            "supported\n", progname);
                        return 1;
                case 'v':
                case 'y':
                        break;
                default:
                        usage();
                }
        }
        if (optind == argc)
                usage();
        for (int i = optind; i < argc; i++)
                infile(argv[i]);
        if (errors != 0)
                return 1;
        associate();
        if (errors != 0)
                return 1;
        if (min_year > max_year)
                min_year = max_year = LAST_YEAR;
        for (int i = 0; i < nzlines;) {
                int j = i + 1;

                while (j < nzlines && zlines[j].name == NULL)
                        j++;
                outzone(&zlines[i], j - i);
                i = j;
        }
        cur_file = NULL;
        /* Links, in the order given; one may name another link. */
        for (int i = 0; i < nlinks; i++) {
                int ok = zone_exists(links[i].target);

                for (int j = 0; !ok && j < nlinks; j++)
                        ok = strcmp(links[j].name, links[i].target) == 0;
                if (!ok) {
                        cur_file = links[i].file;
                        cur_line = links[i].line;
                        error("link to unknown zone \"%s\"",
                            links[i].target);
                        cur_file = NULL;
                        continue;
                }
                dolink(links[i].target, links[i].name);
        }
        if (localtime != NULL)
                dolink(localtime, "localtime");
        return errors != 0;
}
