/* SPDX-License-Identifier: MIT */
/* lkw_internal.h - private structures of the widget library. */
#ifndef UKIYOE_LKW_INTERNAL_H
#define UKIYOE_LKW_INTERNAL_H

#include "ukiyoe/lkw.h"

struct lkw_notify {
    struct lkw_notify *next;
    void             (*fn)(lkw_widget *w, void *ud);
    void              *ud;
};

struct lkw_painter {
    lk_ctx     *ctx;
    lk_display *d;
    lkw_rect    clip;    /* current clip, window coordinates */
    uint32_t    px;      /* font size of the widget being drawn */
    uint32_t    def_px;  /* the display's default size */
    uint32_t    list_px; /* size the list is in (LK_FONT_SIZE_DEFAULT:
                            the default) */
};

typedef struct lkw_timer_rec {
    lkw_timer id;
    uint64_t  due;      /* app clock, ms */
    uint32_t  period;
    bool      repeat;
    void    (*fn)(void *ud);
    void     *ud;
} lkw_timer_rec;

struct lkw_window {
    lkw_app    *app;
    lkw_window *next;
    lkw_window *parent;
    lk_window  *lk;          /* NULL offline */
    lkw_widget *root;
    int32_t     w, h;
    lkw_widget *focus, *hover, *grab, *def, *cancel;
    uint32_t    buttons;     /* pointer buttons held (count) */
    bool        has_focus;   /* the window itself is focused */
    bool        dirty, need_layout;
    bool        closing;     /* destroyed; freed after the event */
    bool        natural;     /* open at the content's natural size */
    bool        fixed;       /* not resizable */
    bool        modal;       /* a dialog blocking its parent's input */
    bool        menu_keys;   /* F10 and Alt+mnemonic are ours */
    char       *title;       /* kept until the server window exists */
    int32_t     limits[4];   /* max w, h, step w, h */
    int32_t     hints[6];    /* last computed size hints */
    bool        hints_sent;
    lk_menus   *menus;       /* the application's menus (a copy), or NULL */
    lkw_widget *popup_owner; /* widget whose pop-up menu is open */
    lkw_widget *ti_owner;    /* widget that turned text input on */
    lk_tooltip *tips;        /* regions last computed (one allocation) */
    uint32_t    ntips;
    bool        tips_sent;   /* the server has them */
    bool        tips_on_server; /* the server has a non-empty set */
    lkw_rect    ti_caret;    /* last caret sent */
    lk_ctx     *ctx;
    void      (*close_fn)(lkw_window *, void *);
    void       *close_ud;
    void      (*menu_fn)(lkw_window *, uint32_t, void *);
    void       *menu_ud;
};

struct lkw_app {
    lk_display    *d;
    bool           offline;
    bool           quit;
    lkw_window    *windows;
    lkw_widget    *graveyard;  /* destroyed widgets, freed after events */
    lkw_timer_rec *timers;
    uint32_t       ntimers, captimers;
    lkw_timer      next_timer;
    uint64_t       clock;      /* offline: virtual milliseconds */
    uint32_t       font_px;    /* lkw_app_set_font_size; 0: default */
    char          *clipboard;  /* offline: a local stand-in */
    lkw_image     *images;     /* every image made for the app */
    lk_handle      next_image; /* offline: the next handle */
    struct lkw_watch_rec *watches; /* lkw_watch_add */
    uint32_t       nwatches, capwatches;
    lkw_watch      next_watch;
};

struct lkw_image {
    lkw_app   *app;
    lkw_image *next;
    int32_t    w, h;
    uint32_t  *px;
    uint8_t   *mask;      /* NULL: opaque */
    lk_handle  handle;    /* 0 until uploaded (offline: from the start) */
    bool       failed;    /* the upload failed: not drawn */
};
void lkw__free_images(lkw_app *app);

/* Boxes, and widgets built on them (radio groups, group boxes): the
 * class's measure and layout are lkw__box_measure and lkw__box_layout. */
typedef struct lkw_box {
    lkw_widget base;
    bool       vertical;
    int32_t    padding;
    int32_t    spacing;
    int32_t    inset[4];    /* extra left, top, right, bottom (decoration) */
} lkw_box;

void lkw__box_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat);
void lkw__box_layout(lkw_widget *w);
extern const lkw_class lkw__group_box_class;

/* lkw_app.c */
uint64_t lkw__now(lkw_app *app);
/* The tooltip regions of the window's last render. */
uint32_t lkw__window_tooltips(const lkw_window *win, const lk_tooltip **tips);
/* The clipboard (the server's; offline, the app's own). get returns a
 * malloc'd NUL-terminated copy, or NULL. */
int   lkw__clipboard_set(lkw_window *win, const char *text, size_t len);
char *lkw__clipboard_get(lkw_window *win);
/* Text input for the server's input method: owner turns it on with its
 * caret (window coordinates), or off. Repeats are not resent. */
void  lkw__text_input(lkw_window *win, lkw_widget *owner, bool on,
                      lkw_rect caret);
#define UK_MENU_LABEL_MAX_LKW 255
int lkw__popup_menu(lkw_widget *owner, const char *const *labels, int n,
                    int selected, int32_t x, int32_t y);

/* lkw_scroll.c: where a new child of parent really goes (a scrolled
 * view's children go into its viewport). */
lkw_widget *lkw__content_parent(lkw_widget *parent);
/* The nearest scrolled view around w, or NULL. */
lkw_widget *lkw__scrolled_ancestor(lkw_widget *w);

/* lkw_utf8.c: UTF-8 (text assumed valid), character classes, and
 * cleaning of untrusted text. */
bool     lkw__utf8_cont(unsigned char c);
size_t   lkw__utf8_next(const char *s, size_t len, size_t i);
size_t   lkw__utf8_prev(const char *s, size_t i);
uint32_t lkw__utf8_decode(const char *s, size_t len, size_t i);
bool     lkw__is_mark(uint32_t c);      /* combining mark */
bool     lkw__word_char(uint32_t c);
size_t   lkw__clean_text(const char *in, size_t n, char *out, bool multiline);

/* lkw_text.c: fn sees every event of a text field first (true: used). */
void lkw__text_field_filter(lkw_widget *field,
                            bool (*fn)(lkw_widget *w, const lkw_event *ev,
                                       void *ud),
                            void *ud);

/* lkw_widget.c */
char *lkw__strdup(const char *s);  /* strdup, which C11 lacks */
/* The size offered nearest px (0: the default size). */
uint32_t lkw__font_px(lk_display *d, uint32_t px);
/* A painter for the window's list, at the root's size. */
lkw_painter lkw__painter(lkw_window *win);
void lkw__free_graveyard(lkw_app *app);
void lkw__forget(lkw_window *win, lkw_widget *gone);
void lkw__paint(lkw_widget *w, lkw_painter *p);
lkw_widget *lkw__hit(lkw_widget *w, int32_t x, int32_t y);
/* lkw_layout.c: the root, a vertical box painting the background. */
lkw_widget *lkw__root_new(void);

#endif
