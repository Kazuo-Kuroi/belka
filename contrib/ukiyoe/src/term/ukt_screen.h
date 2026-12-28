/* SPDX-License-Identifier: MIT */
/*
 * ukt_screen.h - the terminal emulator's screen: a VT100/VT220 and xterm
 * subset driven by the bytes a program writes, with scrollback.
 *
 * It knows nothing of windows, fonts or ptys: feed it output with
 * ukt_screen_feed, read its cells back, and send what ukt_screen_key
 * makes (and any replies it writes through the callback) to the
 * program. That keeps it testable on its own.
 *
 * What it does, as TERM=xterm-256color programs expect it:
 *   C0: BEL BS HT LF VT FF CR SO SI; UTF-8 text, wide (two-cell) and
 *       combining characters
 *   ESC 7 8 D E H M c = > ( ) # 8, SS2/SS3 ignored
 *   CSI @ A B C D E F G H I J K L M P S T X Z ` a b c d e f g h l m n r
 *       s u, DECSTR (CSI ! p), DECSCUSR (CSI SP q, ignored), CSI ? J/K
 *   SGR: bold, faint, italic (drawn plain), underline, blink (drawn
 *       bold), reverse, invisible, strike, 8/16/256 colors and 24-bit
 *   Modes: IRM, LNM; DECCKM, DECCOLM (ignored), DECSCNM, DECOM, DECAWM,
 *       DECTCEM, 47/1047/1048/1049 (the alternate screen), 2004
 *       (bracketed paste)
 *   OSC 0/1/2 (title), 10/11 queries (the colors); DCS, SOS, PM and APC
 *       are skipped
 *   Replies: DA (CSI c, CSI > c), DSR 5 and 6
 */
#ifndef UKIYOE_UKT_SCREEN_H
#define UKIYOE_UKT_SCREEN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Colors of a cell: the default, one of the 256 indexed colors, or an
 * RGB value (0xRRGGBB in the low bits). */
#define UKT_COLOR_DEFAULT    0x00000000u
#define UKT_COLOR_INDEXED    0x01000000u
#define UKT_COLOR_RGB        0x02000000u
#define UKT_COLOR_KIND(c)    ((c) & 0xFF000000u)
#define UKT_COLOR_VALUE(c)   ((c) & 0x00FFFFFFu)

/* Cell attributes. */
enum {
    UKT_ATTR_BOLD      = 1u << 0,
    UKT_ATTR_FAINT     = 1u << 1,
    UKT_ATTR_ITALIC    = 1u << 2,
    UKT_ATTR_UNDERLINE = 1u << 3,
    UKT_ATTR_BLINK     = 1u << 4,
    UKT_ATTR_REVERSE   = 1u << 5,
    UKT_ATTR_INVISIBLE = 1u << 6,
    UKT_ATTR_STRIKE    = 1u << 7,
    UKT_ATTR_WIDE      = 1u << 8,  /* first half of a two-cell character */
    UKT_ATTR_WIDE_TAIL = 1u << 9   /* its second half (ch is 0) */
};

typedef struct ukt_cell {
    uint32_t ch;      /* code point; 0 or ' ' blank */
    uint32_t mark;    /* one combining mark drawn over it, or 0 */
    uint32_t fg, bg;  /* UKT_COLOR_* */
    uint16_t attr;    /* UKT_ATTR_* */
} ukt_cell;

typedef struct ukt_screen ukt_screen;

typedef struct ukt_callbacks {
    void *ud;
    /* Bytes for the program (answers to queries). */
    void (*reply)(void *ud, const char *bytes, size_t len);
    /* OSC 0/2: the window title (UTF-8, NUL-terminated). */
    void (*title)(void *ud, const char *title);
    void (*bell)(void *ud);
    /* OSC 10/11 queries: the default foreground (10) or background (11)
     * color as 0xRRGGBB; NULL answers nothing. */
    uint32_t (*color)(void *ud, int which);
} ukt_callbacks;

/* A screen of cols x rows keeping up to `scrollback` lines that scroll
 * off the top. NULL on allocation failure. cb may be NULL. */
ukt_screen *ukt_screen_new(int cols, int rows, int scrollback,
                           const ukt_callbacks *cb);
void        ukt_screen_free(ukt_screen *s);

/* Interpret program output. Partial UTF-8 and escape sequences carry
 * over to the next call. */
void        ukt_screen_feed(ukt_screen *s, const char *bytes, size_t len);

/* New size. Lines pushed off the top (to keep the cursor's line on the
 * screen) go to the scrollback; the alternate screen is cut. */
bool        ukt_screen_resize(ukt_screen *s, int cols, int rows);
void        ukt_screen_size(const ukt_screen *s, int *cols, int *rows);
/* Reset to the initial state (RIS), keeping the scrollback. */
void        ukt_screen_reset(ukt_screen *s);
void        ukt_screen_clear_scrollback(ukt_screen *s);
void        ukt_screen_set_scrollback(ukt_screen *s, int lines);

/* ---- Reading it back ---------------------------------------------------- */

/* Lines in the scrollback (0 on the alternate screen, which has none). */
int         ukt_screen_history(const ukt_screen *s);
/* Line y: 0 .. rows-1 on the screen, -1 .. -history() in the
 * scrollback (-1 the newest). Returns the line's cells (cols of them;
 * a scrollback line keeps the width it had, so read *width), or NULL. */
const ukt_cell *ukt_screen_line(const ukt_screen *s, int y, int *width);
/* Did line y continue onto the next one (an automatic wrap)? */
bool        ukt_screen_line_wrapped(const ukt_screen *s, int y);
/* The cursor, and whether the program shows it. */
void        ukt_screen_cursor(const ukt_screen *s, int *x, int *y,
                              bool *visible);
/* The whole screen drawn in reverse video (DECSCNM). */
bool        ukt_screen_reverse(const ukt_screen *s);
bool        ukt_screen_alternate(const ukt_screen *s);
bool        ukt_screen_bracketed_paste(const ukt_screen *s);
/* Something changed since the last call (which clears it). */
bool        ukt_screen_take_dirty(ukt_screen *s);
/* How many lines the screen scrolled up into the scrollback since the
 * last call (which clears it): to keep a scrolled-back view still. */
int         ukt_screen_take_scrolled(ukt_screen *s);

/* The text from (x0, y0) to (x1, y1) inclusive, lines as above: UTF-8,
 * malloc'd. Lines end in '\n' unless they wrapped, and lose their
 * trailing blanks. NULL on allocation failure. */
char       *ukt_screen_text(const ukt_screen *s, int x0, int y0, int x1,
                            int y1);
/* The extent of the word around (x, y) on its line: characters other
 * than blanks and these delimiters. */
void        ukt_screen_word(const ukt_screen *s, int x, int y, int *x0,
                            int *x1);

/* ---- Input ---------------------------------------------------------------- */

/* Bytes for a key press (LK_KEY_*, LK_MOD_*) in the screen's modes:
 * cursor and editing keys, function keys, Ctrl+letter and the like, and
 * Alt as an ESC prefix. Typed text comes separately (ukt_screen_text_in).
 * Returns the length written to out (at most 32), 0 if the key sends
 * nothing. backspace_del: Backspace sends DEL (0x7F), else BS. */
size_t      ukt_screen_key(const ukt_screen *s, uint32_t key, uint32_t mods,
                           bool backspace_del, char out[32]);
/* Pasted text as the program should get it: line ends as CR, and
 * wrapped in the bracketed-paste markers if the program asked. malloc'd
 * with its length in *len. */
char       *ukt_screen_paste(const ukt_screen *s, const char *text,
                             size_t *len);

/* Columns a code point takes: 0 (combining marks, controls), 1 or 2
 * (East Asian wide and fullwidth, emoji). */
int         ukt_char_width(uint32_t cp);

#endif /* UKIYOE_UKT_SCREEN_H */
