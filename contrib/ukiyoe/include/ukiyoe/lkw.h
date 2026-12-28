/* SPDX-License-Identifier: MIT */
/*
 * lkw.h - the Ukiyo-e widget library (libukiyoe-widgets).
 *
 * A retained widget tree in the Motif/Xt tradition: create widgets once,
 * attach callbacks, and the library routes events to them and rebuilds the
 * window's display list when something changes. Widgets draw on the
 * client side through lk_ display lists; menus and tooltips stay
 * server-drawn.
 *
 * Built only on libukiyoe's public API (lk.h, lk_display.h).
 *
 *   lkw_app *app = lkw_app_create(NULL, "hello");
 *   lkw_window *win = lkw_window_create(app, "Hello", 0, 0, NULL);
 *   ... create widgets under lkw_window_root(win) ...
 *   lkw_app_run(app);
 *   lkw_app_destroy(app);
 *
 * The guide is docs/WIDGETS.md; lkw.hpp is a C++11 binding.
 *
 * Widgets are written as classes: a struct starting with lkw_widget and a
 * table of functions (lkw_class). Applications can define their own.
 */
#ifndef UKIYOE_LKW_H
#define UKIYOE_LKW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ukiyoe/lk.h"
#include "ukiyoe/lk_display.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Basic types -------------------------------------------------------- */

typedef struct lkw_rect {
    int32_t x, y, w, h;
} lkw_rect;

typedef struct lkw_size {
    int32_t w, h;
} lkw_size;

typedef struct lkw_app    lkw_app;
typedef struct lkw_window lkw_window;
typedef struct lkw_widget lkw_widget;
typedef struct lkw_class  lkw_class;
typedef struct lkw_painter lkw_painter;

/* Events as widgets see them; coordinates are window (client-area)
 * coordinates. */
typedef enum lkw_event_type {
    LKW_EV_POINTER_MOTION = 1,
    LKW_EV_POINTER_PRESS,
    LKW_EV_POINTER_RELEASE,
    LKW_EV_ENTER,      /* the pointer moved onto the widget */
    LKW_EV_LEAVE,      /* ...and off it */
    LKW_EV_KEY,        /* to the focused widget */
    LKW_EV_TEXT,       /* typed text, to the focused widget */
    LKW_EV_PREEDIT,    /* input method composition, to the focused widget */
    LKW_EV_FOCUS_IN,   /* the widget got the keyboard focus */
    LKW_EV_FOCUS_OUT,
    LKW_EV_MENU,       /* an item of the widget's pop-up menu: menu_id */
    LKW_EV_SCROLL      /* wheel/touchpad: scroll_x, scroll_y; offered to
                        * the widget under the pointer, then its parents,
                        * until one uses it */
} lkw_event_type;

typedef struct lkw_event {
    lkw_event_type type;
    int32_t        x, y;
    uint32_t       button;   /* LK_BUTTON_* */
    uint32_t       mods;     /* LK_MOD_* */
    uint32_t       key;      /* LK_KEY_* (USB HID usage) */
    bool           pressed;
    const char    *text;     /* TEXT, PREEDIT: UTF-8 */
    int32_t        cursor;   /* PREEDIT */
    uint32_t       menu_id;  /* MENU: index of the chosen item */
    int32_t        scroll_x, scroll_y; /* SCROLL: 1/120 notch, y > 0 down */
    uint32_t       time_ms;
} lkw_event;

/* Menu item ids from LKW_MENU_ID_BASE up belong to the library (the
 * pop-up menus of option menus); application menus use lower ids. */
#define LKW_MENU_ID_BASE 0xFF000000u

/* ---- Widget classes ------------------------------------------------------ */

struct lkw_class {
    const char *name;
    size_t      size;        /* of the instance struct */
    /* Release what the widget owns (not its children). May be NULL. */
    void (*destroy)(lkw_widget *w);
    /* Minimum and natural size. NULL: use w->min_size for both. */
    void (*measure)(lkw_widget *w, lkw_size *min, lkw_size *natural);
    /* Position children inside w->rect. NULL: children keep their rects. */
    void (*layout)(lkw_widget *w);
    /* Draw inside w->rect (the painter clips to it). May be NULL. */
    void (*draw)(lkw_widget *w, lkw_painter *p);
    /* Handle an event; return true if it was used. May be NULL. */
    bool (*event)(lkw_widget *w, const lkw_event *ev);
    /* Perform the widget's action (a button press, from the keyboard or
     * as the window's default/cancel button). May be NULL. */
    void (*activate)(lkw_widget *w);
};

struct lkw_widget {
    const lkw_class *cls;
    lkw_window      *window;
    lkw_widget      *parent;
    lkw_widget      *first_child, *last_child;
    lkw_widget      *prev, *next;
    lkw_rect         rect;        /* in window coordinates */
    lkw_size         min_size;    /* used when the class has no measure */
    bool             visible;
    bool             enabled;
    bool             focusable;   /* takes the keyboard focus */
    bool             hovered;     /* pointer over it (set by the library) */
    bool             focused;     /* has the focus (set by the library) */
    /* Layout properties, read by the parent container. stretch: share
     * of the extra space along the container's axis (0 = none). align:
     * LKW_ALIGN_*, how the widget sits in the space it is given. place:
     * a grid cell (column, row, column span, row span; spans of 0 flow
     * automatically) or a fixed container's offset and size. */
    int32_t          stretch_x, stretch_y;
    uint8_t          align_x, align_y;
    lkw_rect         place;
    void            *user_data;
    char            *tooltip;     /* owned; set with lkw_widget_set_tooltip */
    struct lkw_notify *notify;    /* lkw_widget_on_destroy (library-owned) */
    uint32_t         font_size;   /* asked for; 0 inherits (set with
                                     lkw_widget_set_font_size) */
};

/* Create a widget of `cls` (an instance of cls->size bytes, zeroed) as
 * the last child of parent. Returns NULL on allocation failure. */
lkw_widget *lkw_widget_new(const lkw_class *cls, lkw_widget *parent);
/* Destroy a widget and its children. */
void        lkw_widget_destroy(lkw_widget *w);

void        lkw_widget_set_rect(lkw_widget *w, lkw_rect r);
void        lkw_widget_set_visible(lkw_widget *w, bool visible);
void        lkw_widget_set_enabled(lkw_widget *w, bool enabled);
/* Text the server shows when the pointer rests on the widget (one line;
 * line breaks become spaces, and it is cut to 256 bytes). NULL or ""
 * removes it. The library tells the server where every visible widget
 * with a tooltip is, whenever that changes. */
void        lkw_widget_set_tooltip(lkw_widget *w, const char *text);
const char *lkw_widget_tooltip(const lkw_widget *w);
/* Call fn(w, ud) when the widget is freed (with its window, or by
 * lkw_widget_destroy), for releasing what callbacks use. Any number may
 * be added; they run in the order added, before the class's destroy.
 * Returns false without memory. */
bool        lkw_widget_on_destroy(lkw_widget *w,
                                  void (*fn)(lkw_widget *w, void *ud),
                                  void *ud);
/* Ask for the widget to be drawn again / the window laid out again. */
void        lkw_widget_redraw(lkw_widget *w);
void        lkw_widget_relayout(lkw_widget *w);
/* Give the widget the keyboard focus (if it can take it); for a
 * container, its first widget that can (a radio group: its selected
 * button). */
void        lkw_widget_focus(lkw_widget *w);
/* Minimum and natural size (calls the class, or uses min_size). */
void        lkw_widget_measure(lkw_widget *w, lkw_size *min, lkw_size *natural);
/* The display, for measuring text (lk_text_width, lk_line_height). */
lk_display *lkw_widget_display(const lkw_widget *w);

/* Font sizes. A widget's text is drawn and measured in its font size:
 * the one set on it, else on its nearest ancestor, else the
 * application's (lkw_app_set_font_size), else the server's default. A
 * size is asked for in pixels and the nearest the server offers is used
 * (lk_font_sizes; the smaller on a tie). px 0 inherits again. The window
 * is laid out again. */
void        lkw_widget_set_font_size(lkw_widget *w, uint32_t px);
/* The size the widget uses: always one the server offers. */
uint32_t    lkw_widget_font_size(const lkw_widget *w);
/* Width of len bytes of UTF-8 text in a face (LK_FACE_REGULAR or
 * LK_FACE_BOLD), and the line height, at the widget's size. Without
 * fonts: 8 pixels a byte, 16 a line. */
int32_t     lkw_widget_text_width(const lkw_widget *w, uint32_t face,
                                  const char *text, size_t len);
int32_t     lkw_widget_line_height(const lkw_widget *w);

/* ---- Layout ---------------------------------------------------------------
 *
 * Containers size and place their children from what the children
 * measure. Along a box's axis each child gets its natural size; extra
 * space goes to children with a stretch, in proportion; when space is
 * short, children shrink from natural toward minimum, in proportion to
 * how much they can. Across the axis, and inside a grid cell, a child
 * fills the space unless aligned otherwise. Remainder pixels go to the
 * first children, so layouts are deterministic.
 *
 * A window's root is a vertical box with no padding or spacing.
 */

typedef enum lkw_align {
    LKW_ALIGN_FILL = 0,  /* take all the space given */
    LKW_ALIGN_START,     /* natural size, at the left/top */
    LKW_ALIGN_CENTER,
    LKW_ALIGN_END
} lkw_align;

void        lkw_widget_set_stretch(lkw_widget *w, int32_t sx, int32_t sy);
void        lkw_widget_set_align(lkw_widget *w, lkw_align ax, lkw_align ay);

/* Boxes: children in a row (hbox) or a column (vbox), `spacing` apart. */
lkw_widget *lkw_hbox_new(lkw_widget *parent, int32_t spacing);
lkw_widget *lkw_vbox_new(lkw_widget *parent, int32_t spacing);
/* A grid of `columns` columns. Children flow into free cells left to
 * right, top to bottom, unless attached to a cell. */
lkw_widget *lkw_grid_new(lkw_widget *parent, int32_t columns,
                         int32_t hspacing, int32_t vspacing);
/* Put child (already a child of grid) at a cell, spanning cells. */
void        lkw_grid_attach(lkw_widget *grid, lkw_widget *child, int32_t col,
                            int32_t row, int32_t col_span, int32_t row_span);
/* Children placed by hand, relative to the container's top-left. */
lkw_widget *lkw_fixed_new(lkw_widget *parent);
/* Place child (already a child of fixed); w, h of 0 = natural size. */
void        lkw_fixed_put(lkw_widget *fixed, lkw_widget *child, int32_t x,
                          int32_t y, int32_t w, int32_t h);
/* Empty, stretchy space (stretch 1 both ways), at least w x h. */
lkw_widget *lkw_spacer_new(lkw_widget *parent, int32_t w, int32_t h);
/* Space between a box's or grid's edge and its children. */
void        lkw_container_set_padding(lkw_widget *box_or_grid,
                                      int32_t padding);
/* Space between children (a grid: both ways). */
void        lkw_container_set_spacing(lkw_widget *box_or_grid,
                                      int32_t spacing);

/* ---- Basic widgets ----------------------------------------------------------
 *
 * Callbacks run when the user changes a widget (a click, a key, a menu
 * choice), not when the program does with a _set function. Strings are
 * copied.
 */

typedef void (*lkw_callback)(lkw_widget *w, void *ud);

/* Text, one or more lines ('\n'), justified within the label's space
 * (LKW_ALIGN_START, CENTER or END; START by default). */
lkw_widget *lkw_label_new(lkw_widget *parent, const char *text);
void        lkw_label_set_text(lkw_widget *label, const char *text);
const char *lkw_label_get(const lkw_widget *label);
/* Draw the label in the bold face. */
void        lkw_label_set_bold(lkw_widget *label, bool bold);
void        lkw_label_set_justify(lkw_widget *label, lkw_align justify);

/* Push button: a click, Space, or Return/Escape as the window's default
 * or cancel button calls fn. The default button is drawn with a ring. */
lkw_widget *lkw_button_new(lkw_widget *parent, const char *text,
                           lkw_callback fn, void *ud);
void        lkw_button_set_label(lkw_widget *button, const char *text);
/* Replace the callback given at creation (the same for the setters below). */
void        lkw_button_on_click(lkw_widget *button, lkw_callback fn, void *ud);

/* Check box: a click or Space toggles it and calls fn. */
lkw_widget *lkw_check_new(lkw_widget *parent, const char *text, bool checked,
                          lkw_callback fn, void *ud);
bool        lkw_check_get(const lkw_widget *check);
void        lkw_check_set(lkw_widget *check, bool checked);
void        lkw_check_on_toggle(lkw_widget *check, lkw_callback fn, void *ud);

/* Radio group: a box of radio buttons (added with lkw_radio_add, indexed
 * from 0), at most one selected. The group is one Tab stop; the arrow
 * keys move the selection. fn gets the group. */
lkw_widget *lkw_radio_group_new(lkw_widget *parent, bool vertical,
                                lkw_callback fn, void *ud);
lkw_widget *lkw_radio_add(lkw_widget *group, const char *text);
int         lkw_radio_get(const lkw_widget *group);   /* -1: none */
void        lkw_radio_set(lkw_widget *group, int index);
void        lkw_radio_group_on_change(lkw_widget *group, lkw_callback fn,
                                      void *ud);

/* An etched line; it fills the space across it that its box gives. */
lkw_widget *lkw_separator_new(lkw_widget *parent, bool vertical);

/* Group box: a titled etched frame; its children are laid out as a
 * vertical box (padding 8, spacing 4, both changeable). */
lkw_widget *lkw_group_box_new(lkw_widget *parent, const char *title);

/* Slider from min to max (vertical: maximum at the top). Arrow keys move
 * a step, Page Up/Down and trough clicks a page, Home/End to the ends;
 * the thumb drags. fn is called as the value changes. */
lkw_widget *lkw_slider_new(lkw_widget *parent, bool vertical, int32_t min,
                           int32_t max, int32_t value, lkw_callback fn,
                           void *ud);
int32_t     lkw_slider_get(const lkw_widget *slider);
void        lkw_slider_set(lkw_widget *slider, int32_t value);
/* Default: step 1, page a tenth of the range. */
void        lkw_slider_set_steps(lkw_widget *slider, int32_t step,
                                 int32_t page);
void        lkw_slider_on_change(lkw_widget *slider, lkw_callback fn, void *ud);

/* Progress bar showing value / max as a bar and a percentage. */
lkw_widget *lkw_progress_new(lkw_widget *parent);
void        lkw_progress_set(lkw_widget *progress, int32_t value, int32_t max);

/* Option menu: shows the chosen item; a click or Space opens the items
 * as a server pop-up menu below it, Up and Down step through them. */
lkw_widget *lkw_option_menu_new(lkw_widget *parent, const char *const *items,
                                int n, int selected, lkw_callback fn,
                                void *ud);
int         lkw_option_menu_get(const lkw_widget *option_menu);
void        lkw_option_menu_set(lkw_widget *option_menu, int index);
void        lkw_option_menu_on_change(lkw_widget *option_menu, lkw_callback fn,
                                      void *ud);

/* ---- Text field -------------------------------------------------------------
 *
 * One line of editable text (at most 4000 bytes of UTF-8). The mouse
 * places the caret, drags a selection, double-clicks a word and
 * triple-clicks everything; Shift extends. Keys: Left/Right (Ctrl: by
 * word), Home/End, Backspace/Delete (Ctrl: a word), Ctrl+A, Ctrl+C/X/V
 * through the server's clipboard. Text that does not fit scrolls. With
 * text input on while focused, the server's input method can compose:
 * the composition is shown underlined at the caret.
 *
 * Positions are byte offsets on character boundaries.
 */
lkw_widget *lkw_text_field_new(lkw_widget *parent, const char *text);
const char *lkw_text_field_get(const lkw_widget *field);
/* Replace the text (caret at the end); no change callback. */
void        lkw_text_field_set(lkw_widget *field, const char *text);
/* Select from start to end (the caret goes to end); -1 = the end. */
void        lkw_text_field_select(lkw_widget *field, int32_t start,
                                  int32_t end);
void        lkw_text_field_selection(const lkw_widget *field, int32_t *start,
                                     int32_t *end);
int32_t     lkw_text_field_caret(const lkw_widget *field);
/* Show bullets instead of the text; copying and cutting are refused. */
void        lkw_text_field_set_password(lkw_widget *field, bool password);
/* At most this many characters (code points); 0 = no limit. */
void        lkw_text_field_set_max_length(lkw_widget *field, int32_t chars);
/* Not editable: the text can still be selected and copied. */
void        lkw_text_field_set_editable(lkw_widget *field, bool editable);
/* fn after every user edit. */
void        lkw_text_field_on_change(lkw_widget *field, lkw_callback fn,
                                     void *ud);
/* fn on Return. Without it, Return goes to the window's default button. */
void        lkw_text_field_on_activate(lkw_widget *field, lkw_callback fn,
                                       void *ud);

/* ---- Scrolling and lists -------------------------------------------------------- */

/* Motif-style scrollbar: arrow buttons step, the trough pages toward the
 * pointer (both repeat while held), the thumb drags. The value runs from
 * 0 to total - page. fn is called as the user changes it. On its own
 * (not in a scrolled view) it takes the focus: the arrow keys along it
 * step, Page Up/Down page, Home/End go to the ends. */
lkw_widget *lkw_scrollbar_new(lkw_widget *parent, bool vertical,
                              lkw_callback fn, void *ud);
void        lkw_scrollbar_set(lkw_widget *bar, int32_t value, int32_t page,
                              int32_t total);
void        lkw_scrollbar_set_step(lkw_widget *bar, int32_t step);
int32_t     lkw_scrollbar_get(const lkw_widget *bar);
void        lkw_scrollbar_on_change(lkw_widget *bar, lkw_callback fn, void *ud);

/* Scrolled view: shows its child (create it with the view as parent)
 * through a clipped viewport in a sunken frame, with scrollbars as
 * needed. The child is given at least the viewport's size. The natural
 * viewport size is the child's, at most 400 x 300, unless set. */
lkw_widget *lkw_scrolled_new(lkw_widget *parent);
void        lkw_scrolled_set_natural_size(lkw_widget *view, int32_t width,
                                          int32_t height);
void        lkw_scrolled_scroll_to(lkw_widget *view, int32_t x, int32_t y);
lkw_size    lkw_scrolled_offset(const lkw_widget *view);
lkw_rect    lkw_scrolled_viewport(const lkw_widget *view);
/* Scroll the nearest scrolled view around w so r (window coordinates)
 * is visible. */
void        lkw_widget_scroll_into_view(lkw_widget *w, lkw_rect r);

/* List of text items, single or multiple selection. Click selects; with
 * multiple selection Ctrl+click toggles and Shift+click selects a range.
 * Keys: Up/Down, Page Up/Down, Home/End move (Shift extends, Ctrl moves
 * without selecting, Ctrl+Space toggles); the view scrolls to follow.
 * Double-click or Return calls the activate callback. Only visible rows
 * are drawn, so long lists are cheap. fn: the selection changed. */
lkw_widget *lkw_list_new(lkw_widget *parent, bool multiple, lkw_callback fn,
                         void *ud);
int         lkw_list_add(lkw_widget *list, const char *text); /* index */
void        lkw_list_clear(lkw_widget *list);
int         lkw_list_count(const lkw_widget *list);
const char *lkw_list_item(const lkw_widget *list, int index);
int         lkw_list_selected(const lkw_widget *list);  /* first, or -1 */
bool        lkw_list_is_selected(const lkw_widget *list, int index);
/* Select or deselect an item (index -1: deselect all); no callback. */
void        lkw_list_select(lkw_widget *list, int index, bool on);
int         lkw_list_cursor(const lkw_widget *list);
void        lkw_list_on_activate(lkw_widget *list, lkw_callback fn, void *ud);
void        lkw_list_on_select(lkw_widget *list, lkw_callback fn, void *ud);

/* ---- Images ------------------------------------------------------------------- */

/* A picture for widgets to draw (icons): XRGB pixels (0x00RRGGBB), w x h
 * (1..256 each), and an optional mask of h rows of (w + 7) / 8 bytes, MSB
 * first, 1 = drawn (NULL: opaque). Both are copied. It is uploaded to the
 * server the first time it is drawn and lives until destroyed or the app
 * is. NULL on bad arguments or without memory. */
typedef struct lkw_image lkw_image;
lkw_image  *lkw_image_new(lkw_app *app, int32_t w, int32_t h,
                          const uint32_t *pixels, const uint8_t *mask);
/* Widgets that show it must stop first (clear or replace their items). */
void        lkw_image_destroy(lkw_image *img);
lkw_size    lkw_image_size(const lkw_image *img);
/* Draw it with its top-left at (x, y). */
void        lkw_draw_image(lkw_painter *p, lkw_image *img, int32_t x,
                           int32_t y);

/* ---- Icon view ------------------------------------------------------------------ */

/* Icons with labels in a grid that flows to the widget's width (put it
 * in a scrolled view), IRIX fm-style. Labels wrap to two lines under the
 * icon, then end in an ellipsis. Selection follows the list's rules:
 * click selects, Ctrl+click toggles, Shift+click selects a range, and a
 * drag from empty space draws a rubber band (with Ctrl, toggling). Keys:
 * the arrows move in the grid (Shift extends, Ctrl moves without
 * selecting), Page Up/Down by a screen, Home/End, Space selects,
 * Ctrl+Space toggles, Ctrl+A selects all. Double-click or Return calls
 * on_activate. With on_rename set, F2, or a second slow click on the
 * label of the only selected icon, edits its name in place: Return or
 * leaving the field asks fn, Escape cancels. fn: the selection changed. */
lkw_widget *lkw_icon_view_new(lkw_widget *parent, lkw_callback fn, void *ud);
/* icon may be NULL (an empty slot). Returns the index. */
int         lkw_icon_view_add(lkw_widget *view, const char *label,
                              lkw_image *icon);
void        lkw_icon_view_clear(lkw_widget *view);
int         lkw_icon_view_count(const lkw_widget *view);
const char *lkw_icon_view_label(const lkw_widget *view, int index);
void        lkw_icon_view_set_label(lkw_widget *view, int index,
                                    const char *label);
void        lkw_icon_view_set_icon(lkw_widget *view, int index,
                                   lkw_image *icon);
int         lkw_icon_view_selected(const lkw_widget *view); /* first, -1 */
bool        lkw_icon_view_is_selected(const lkw_widget *view, int index);
/* Select or deselect (index -1: deselect all); no callback. */
void        lkw_icon_view_select(lkw_widget *view, int index, bool on);
int         lkw_icon_view_cursor(const lkw_widget *view);
void        lkw_icon_view_on_select(lkw_widget *view, lkw_callback fn,
                                    void *ud);
void        lkw_icon_view_on_activate(lkw_widget *view, lkw_callback fn,
                                      void *ud);
/* A right press: on an icon it selects it first (unless selected);
 * index is -1 on empty space. x, y: window coordinates (for a pop-up). */
typedef void (*lkw_context_fn)(lkw_widget *w, int index, int32_t x,
                               int32_t y, void *ud);
void        lkw_icon_view_on_context(lkw_widget *view, lkw_context_fn fn,
                                     void *ud);
/* Return true to accept the name (the label changes to it). */
typedef bool (*lkw_rename_fn)(lkw_widget *w, int index, const char *name,
                              void *ud);
void        lkw_icon_view_on_rename(lkw_widget *view, lkw_rename_fn fn,
                                    void *ud);
/* Start editing an icon's name (needs on_rename). */
void        lkw_icon_view_rename(lkw_widget *view, int index);
bool        lkw_icon_view_renaming(const lkw_widget *view);
/* Where an icon is (icon and label), in window coordinates, and the
 * icon at a point (-1: none). */
lkw_rect    lkw_icon_view_item_rect(const lkw_widget *view, int index);
int         lkw_icon_view_item_at(const lkw_widget *view, int32_t x,
                                  int32_t y);

/* ---- Table ------------------------------------------------------------------------- */

/* Rows of cells under a header of column titles (put it in a scrolled
 * view: the header stays at the top). Selection and keys as in the
 * list, plus Ctrl+A with multiple selection. Clicking a title sorts by
 * that column, again to reverse; cells sort by their key when they have
 * one (sizes, dates), else by text (ignoring case, numbers by value).
 * The first column may show a 16 x 16 icon. Rows keep their index order
 * as shown: after sorting, use tags to find your data. */
enum { LKW_TABLE_LEFT = 0, LKW_TABLE_RIGHT = 1 };
lkw_widget *lkw_table_new(lkw_widget *parent, int columns, bool multiple,
                          lkw_callback fn, void *ud);
/* width 0: as wide as the title and cells need. The last column takes
 * the room left. */
void        lkw_table_set_column(lkw_widget *table, int col,
                                 const char *title, int32_t width,
                                 int align);
/* cells: one per column (NULL entries are empty). icon may be NULL.
 * Returns the row's index (rows are added at the end, unsorted). */
int         lkw_table_add(lkw_widget *table, const char *const *cells,
                          lkw_image *icon);
void        lkw_table_set_cell(lkw_widget *table, int row, int col,
                               const char *text);
const char *lkw_table_cell(const lkw_widget *table, int row, int col);
void        lkw_table_set_key(lkw_widget *table, int row, int col,
                              int64_t key);
void        lkw_table_set_tag(lkw_widget *table, int row, intptr_t tag);
intptr_t    lkw_table_tag(const lkw_widget *table, int row);
void        lkw_table_clear(lkw_widget *table);
int         lkw_table_count(const lkw_widget *table);
int         lkw_table_columns(const lkw_widget *table);
/* Sort by col (-1: the order rows were added), keeping the selection. */
void        lkw_table_sort(lkw_widget *table, int col, bool descending);
int         lkw_table_sort_column(const lkw_widget *table, bool *descending);
/* After the user sorts from the header. */
void        lkw_table_on_sort(lkw_widget *table,
                              void (*fn)(lkw_widget *table, int col,
                                         bool descending, void *ud),
                              void *ud);
int         lkw_table_selected(const lkw_widget *table);
bool        lkw_table_is_selected(const lkw_widget *table, int row);
void        lkw_table_select(lkw_widget *table, int row, bool on);
int         lkw_table_cursor(const lkw_widget *table);
void        lkw_table_on_select(lkw_widget *table, lkw_callback fn, void *ud);
void        lkw_table_on_activate(lkw_widget *table, lkw_callback fn,
                                  void *ud);
void        lkw_table_on_context(lkw_widget *table, lkw_context_fn fn,
                                 void *ud);
/* A row's box and a column's header box, in window coordinates. */
lkw_rect    lkw_table_row_rect(const lkw_widget *table, int row);
lkw_rect    lkw_table_header_rect(const lkw_widget *table, int col);

/* ---- Text editor ------------------------------------------------------------ */

/* Multi-line text editor. Put it in a scrolled view to scroll: only the
 * visible lines are drawn, so long texts are cheap. Lines wrap at the
 * view's width when wrapping is on (set the view's natural size, as the
 * text no longer gives a width); otherwise long lines scroll sideways.
 * Keys as in the text field, plus Up/Down, Page Up/Down, Ctrl+Home/End,
 * Return (a line break; Ctrl+Return goes to the default button), Tab
 * (four spaces; Ctrl+Tab moves the focus), Ctrl+Z undo, Ctrl+Y or
 * Ctrl+Shift+Z redo. Triple click selects a line. Tabs in inserted text
 * become four spaces and CR LF becomes LF. Positions are byte offsets
 * into the UTF-8 text. Program changes do not call on_change. */
lkw_widget *lkw_text_editor_new(lkw_widget *parent, const char *text);
/* Replace the whole text (caret at the start, undo history cleared). */
void        lkw_text_editor_set_text(lkw_widget *ed, const char *text);
/* A malloc'd NUL-terminated copy; *len (may be NULL) gets its length. */
char       *lkw_text_editor_get_text(const lkw_widget *ed, size_t *len);
size_t      lkw_text_editor_length(const lkw_widget *ed);
void        lkw_text_editor_set_wrap(lkw_widget *ed, bool wrap);
void        lkw_text_editor_set_editable(lkw_widget *ed, bool editable);
/* Replace the selection with text, as one undoable step. */
bool        lkw_text_editor_insert(lkw_widget *ed, const char *text);
/* Select [start, end) (the caret goes to end); offsets past the end mean
 * the end, so SIZE_MAX selects to it. */
void        lkw_text_editor_select(lkw_widget *ed, size_t start, size_t end);
void        lkw_text_editor_selection(const lkw_widget *ed, size_t *start,
                                      size_t *end);
size_t      lkw_text_editor_caret(const lkw_widget *ed);
bool        lkw_text_editor_undo(lkw_widget *ed);  /* false: nothing to undo */
bool        lkw_text_editor_redo(lkw_widget *ed);
/* The clipboard, as Ctrl+X, Ctrl+C and Ctrl+V do (for Edit menus): false
 * if there was nothing to do (no selection, read-only, empty clipboard).
 * Like other program changes, they do not call on_change. */
bool        lkw_text_editor_cut(lkw_widget *ed);
bool        lkw_text_editor_copy(lkw_widget *ed);
bool        lkw_text_editor_paste(lkw_widget *ed);
int32_t     lkw_text_editor_line_count(const lkw_widget *ed); /* logical */
/* The caret's logical line and column (characters), from 0. */
void        lkw_text_editor_caret_position(const lkw_widget *ed, int32_t *line,
                                           int32_t *column);
void        lkw_text_editor_on_change(lkw_widget *ed, lkw_callback fn, void *ud);

/* ---- Dialogs ------------------------------------------------------------------
 *
 * Modal child windows of `parent` that close themselves after calling
 * fn with the answer. They return the dialog's window (NULL on failure).
 */

typedef enum lkw_msg_kind {
    LKW_MSG_INFO = 0,
    LKW_MSG_WARNING,
    LKW_MSG_ERROR,
    LKW_MSG_QUESTION
} lkw_msg_kind;

/* Message box buttons (and answers). */
#define LKW_MSG_OK     (1u << 0)
#define LKW_MSG_CANCEL (1u << 1)
#define LKW_MSG_YES    (1u << 2)
#define LKW_MSG_NO     (1u << 3)

/* A message with an icon for its kind and buttons in the order OK, Yes,
 * No, Cancel (0: OK alone). The first button is the default; Escape and
 * the close button answer Cancel, else No, else the first button. Long
 * lines wrap; '\n' breaks lines. Not resizable. */
lkw_window *lkw_message_box(lkw_window *parent, lkw_msg_kind kind,
                            const char *title, const char *text,
                            uint32_t buttons,
                            void (*fn)(lkw_window *box, uint32_t button,
                                       void *ud),
                            void *ud);
lkw_widget *lkw_message_box_button(lkw_window *box, uint32_t button);

/* Motif-style file selection box: a filter ("directory/pattern", with
 * '*', '?' and [...]), the directory's subdirectories and its files that
 * match, and a selection field. A directory clicked shows in the
 * filter, double-clicked opens; a file clicked goes into the selection,
 * double-clicked chooses it. Filter (or Return in the filter field)
 * reads the directory again. OK with a directory selected opens it.
 * Names starting with '.' show only when the pattern does. fn gets the
 * chosen path, or NULL when canceled. filter: a filter, a directory, or
 * NULL for the current directory. */
lkw_window *lkw_file_box(lkw_window *parent, const char *title,
                         const char *filter,
                         void (*fn)(lkw_window *box, const char *path,
                                    void *ud),
                         void *ud);
typedef enum lkw_file_box_part {
    LKW_FILE_BOX_FILTER = 0,   /* text field */
    LKW_FILE_BOX_DIRS,         /* list */
    LKW_FILE_BOX_FILES,        /* list */
    LKW_FILE_BOX_SELECTION,    /* text field */
    LKW_FILE_BOX_OK,           /* buttons */
    LKW_FILE_BOX_FILTER_BUTTON,
    LKW_FILE_BOX_CANCEL
} lkw_file_box_part;
/* A part of the box, to change it (say, the OK button's label to
 * "Save" and a file name in the selection). */
lkw_widget *lkw_file_box_get(lkw_window *box, lkw_file_box_part part);

/* ---- Drawing ---------------------------------------------------------------- */

/* The Indigo Magic palette shared with the server's decorations. */
#define LKW_COLOR_FACE        0xAAAAAAu
#define LKW_COLOR_FACE_LIGHT  0xC8C8C8u
#define LKW_COLOR_HIGHLIGHT   0xE6E6E6u
#define LKW_COLOR_SHADOW      0x5A5A5Au
#define LKW_COLOR_OUTLINE     0x1E1E1Eu
#define LKW_COLOR_TEXT        0x000000u
#define LKW_COLOR_TEXT_DIM    0x7A7A7Au
#define LKW_COLOR_SELECT      0x98A6C6u /* selection, focus color */
#define LKW_COLOR_SELECT_LIGHT 0xD6DEEEu
#define LKW_COLOR_FIELD       0xE8E4D8u /* text field, list background */

lk_ctx     *lkw_painter_ctx(lkw_painter *p);
lk_display *lkw_painter_display(lkw_painter *p);
/* The font size of the widget being drawn: the list is set to it before
 * the widget's draw is called, so lk_text and the lkw_draw_text calls
 * draw in it. Measure with these (or lkw_widget_text_width). */
uint32_t    lkw_painter_font_size(lkw_painter *p);
int32_t     lkw_painter_text_width(lkw_painter *p, uint32_t face,
                                   const char *text, size_t len);
int32_t     lkw_painter_line_height(lkw_painter *p);
/* Draw only inside r as well (within the current clip) until restored
 * with what this returns. */
lkw_rect    lkw_painter_clip(lkw_painter *p, lkw_rect r);
void        lkw_painter_restore(lkw_painter *p, lkw_rect saved);
/* 1-pixel bevel on the edges of r: raised (light top-left) or sunken. */
void lkw_draw_bevel(lkw_painter *p, lkw_rect r, bool sunken);
/* A face with a soft gradient and a bevel, as server buttons have. */
void lkw_draw_button_face(lkw_painter *p, lkw_rect r, uint32_t face,
                          bool pressed);
/* The keyboard focus mark: a 1-pixel ring just inside r. */
void lkw_draw_focus(lkw_painter *p, lkw_rect r);
/* UTF-8 text with its top-left at (x, y); disabled text is etched. */
void lkw_draw_text(lkw_painter *p, int32_t x, int32_t y, const char *text,
                   uint32_t color, bool disabled);
/* Text centered in r. */
void lkw_draw_text_centered(lkw_painter *p, lkw_rect r, const char *text,
                            uint32_t color, bool disabled);
/* Text width / line height with the server's fonts, at its default
 * size (widgets measure at their own: lkw_widget_text_width). */
int32_t lkw_text_width(lk_display *d, const char *text);
/* The same in a face (LK_FACE_REGULAR or LK_FACE_BOLD). The list is left
 * in the regular face. */
void    lkw_draw_text_face(lkw_painter *p, uint32_t face, int32_t x, int32_t y,
                           const char *text, uint32_t color, bool disabled);
int32_t lkw_text_width_face(lk_display *d, uint32_t face, const char *text);
int32_t lkw_line_height(lk_display *d);

/* ---- Windows ------------------------------------------------------------------ */

/* A top-level window of client size w x h, with an empty root widget
 * that fills it. parent: NULL, or a window to make this a child of
 * (dialogs). Returns NULL on failure.
 *
 * With w and h both 0 the window opens at its content's natural size:
 * the server window is created when the window is first drawn (or when
 * lkw_window_lk is first called), so build the content first.
 *
 * After every layout the library tells the server the content's minimum
 * size (size hints), so the user cannot make the window too small. */
lkw_window *lkw_window_create(lkw_app *app, const char *title, int32_t w,
                              int32_t h, lkw_window *parent);
void        lkw_window_destroy(lkw_window *win);
/* The root widget: a plain container; put the window's content in it. */
lkw_widget *lkw_window_root(lkw_window *win);
lkw_app    *lkw_window_app(lkw_window *win);
int         lkw_window_set_title(lkw_window *win, const char *title);
const char *lkw_window_title(const lkw_window *win);
/* NULL when offline. Creates a natural-size window's server window now. */
lk_window  *lkw_window_lk(lkw_window *win);
lkw_size    lkw_window_size(const lkw_window *win);
/* Not resizable: the window keeps its content's natural size (message
 * boxes, small dialogs). */
void        lkw_window_set_resizable(lkw_window *win, bool resizable);
/* A dialog (a window with a parent) that blocks its parent's input
 * while open: the server raises and focuses it when the parent is
 * clicked, and the parent's widgets get no input. */
void        lkw_window_set_modal(lkw_window *win, bool modal);
/* F10 and Alt with the menu bar's mnemonics go to the widgets as keys
 * instead of opening the menu bar (accelerators still work): for a
 * terminal, whose programs want those keys. */
void        lkw_window_set_menu_keys_to_client(lkw_window *win, bool on);
/* Further hints for the server: maximum size and resize steps (0 =
 * none). The minimum always comes from the content. */
void        lkw_window_set_limits(lkw_window *win, int32_t max_w,
                                  int32_t max_h, int32_t step_w,
                                  int32_t step_h);
/* The size hints last computed: min w, h, max w, h, step w, h. */
void        lkw_window_hints(const lkw_window *win, int32_t hints[6]);
lkw_widget *lkw_window_focus(const lkw_window *win);
/* Whether the server has given the window the keyboard focus (offline:
 * false until a FOCUS event is dispatched). */
bool        lkw_window_has_focus(const lkw_window *win);
/* Return activates the default button, Escape the cancel button. */
void        lkw_window_set_default(lkw_window *win, lkw_widget *w);
void        lkw_window_set_cancel(lkw_window *win, lkw_widget *w);
/* Called on the window's close button. Default (NULL): destroy it, and
 * quit the app when no windows are left. */
void        lkw_window_on_close(lkw_window *win,
                                void (*fn)(lkw_window *win, void *ud),
                                void *ud);
/* The window's menu bar and pop-up menus (a copy is kept; m stays
 * yours). Use this rather than lk_window_set_menus, which would drop the
 * library's own pop-up menus. Item ids must be below LKW_MENU_ID_BASE. */
int         lkw_window_set_menus(lkw_window *win, const lk_menus *m);
/* Open one of those menus (its index, not the bar) as a pop-up at (x, y)
 * in the window; a choice comes to on_menu like the bar's. */
int         lkw_window_popup_menu(lkw_window *win, int menu, int32_t x,
                                  int32_t y);
/* The server's clipboard (plain UTF-8 text), as the text widgets use
 * it: only a focused window may set or read it. Offline, the app keeps
 * it. set: LK_OK or a negative error. get: a copy to free(), "" when
 * empty, NULL when it cannot be read. */
int         lkw_clipboard_set(lkw_window *win, const char *text);
char       *lkw_clipboard_get(lkw_window *win);
/* Called for LK_EVENT_MENU with the application's item ids. */
void        lkw_window_on_menu(lkw_window *win,
                               void (*fn)(lkw_window *win, uint32_t id,
                                          void *ud),
                               void *ud);

/* ---- The application ------------------------------------------------------------- */

/* Connect to the server (name as for lk_connect). NULL on failure. */
lkw_app    *lkw_app_create(const char *display, const char *app_name);
/* No server: for tests. Text is measured with the font at font_path;
 * windows exist only locally; feed events with lkw_window_dispatch and
 * render with lkw_window_render. */
lkw_app    *lkw_app_create_offline(const char *font_path);
/* The same with font chains, as lk_display_offline_fonts. */
lkw_app    *lkw_app_create_offline_fonts(const char *const *paths, uint32_t n,
                                         const char *const *bold_paths,
                                         uint32_t nbold);
/* The same with several sizes, as lk_display_offline_sizes. */
lkw_app    *lkw_app_create_offline_sizes(const lk_offline_size *sizes,
                                         uint32_t n, uint32_t default_px);
void        lkw_app_destroy(lkw_app *app);
lk_display *lkw_app_display(lkw_app *app);
/* The font size of every widget that sets none (0: the server's
 * default; see lkw_widget_set_font_size). Windows are laid out again. */
void        lkw_app_set_font_size(lkw_app *app, uint32_t px);
/* The size those widgets use: always one the server offers. */
uint32_t    lkw_app_font_size(const lkw_app *app);

/* Run until lkw_app_quit or the last window closes. Returns 0, or a
 * negative LK_* error if the connection failed. */
int         lkw_app_run(lkw_app *app);
/* Handle what is pending, waiting at most timeout_ms (-1: until
 * something happens): events, timers, then redraw. Returns 1 while
 * running, 0 once quit, or a negative error. */
int         lkw_app_step(lkw_app *app, int timeout_ms);
void        lkw_app_quit(lkw_app *app);

/* Timers: fn runs after ms milliseconds, then every ms if repeat. */
typedef uint32_t lkw_timer;
lkw_timer   lkw_timer_add(lkw_app *app, uint32_t ms, bool repeat,
                          void (*fn)(void *ud), void *ud);
void        lkw_timer_remove(lkw_app *app, lkw_timer t);

/* Descriptors to wait on with the server (a pipe, a socket, a pty):
 * fn runs from lkw_app_step when fd is ready for what `events` asks
 * (LKW_WATCH_READ, LKW_WATCH_WRITE). revents says which; hang-ups and
 * errors come as LKW_WATCH_READ | LKW_WATCH_HUP, so a read finds them.
 * fn may add and remove watches, its own included. The app does not
 * own fd: remove the watch before closing it. 0 on failure. Offline
 * apps never wait, so their watches never run. */
typedef uint32_t lkw_watch;
#define LKW_WATCH_READ  1u
#define LKW_WATCH_WRITE 2u
#define LKW_WATCH_HUP   4u
lkw_watch   lkw_watch_add(lkw_app *app, int fd, uint32_t events,
                          void (*fn)(int fd, uint32_t revents, void *ud),
                          void *ud);
/* Change what a watch waits for (0: nothing, for now). */
void        lkw_watch_set_events(lkw_app *app, lkw_watch w, uint32_t events);
void        lkw_watch_remove(lkw_app *app, lkw_watch w);

/* ---- Offline use (tests) -------------------------------------------------------- */

/* Deliver an event as if it came from the server. */
void        lkw_window_dispatch(lkw_window *win, const lk_event *ev);
/* Lay out and draw now; returns the display list (valid until the next
 * render). */
const void *lkw_window_render(lkw_window *win, size_t *len);
/* Resize as a CONFIGURE event from the server would. */
void        lkw_window_resize(lkw_window *win, int32_t w, int32_t h);
/* Run due timers as if `ms` milliseconds had passed (offline only). */
void        lkw_app_advance(lkw_app *app, uint32_t ms);
/* Offline: the pixels of a bitmap a rendered list draws (an image's
 * handle), for tests that rasterize lists. False if unknown. */
bool        lkw_app_offline_bitmap(lkw_app *app, lk_handle handle,
                                   int32_t *w, int32_t *h,
                                   const uint32_t **pixels,
                                   const uint8_t **mask);

#ifdef __cplusplus
}
#endif

#endif /* UKIYOE_LKW_H */
