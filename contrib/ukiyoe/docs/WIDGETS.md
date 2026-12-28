# The Ukiyo-e widget library

`libukiyoe-widgets` (prefix `lkw_`, header [`lkw.h`](../include/ukiyoe/lkw.h))
is a retained widget toolkit in the Motif/Xt tradition, built only on
libukiyoe's public API. You create widgets once in a tree, attach callbacks,
and the library routes events to them and redraws the window's display list
when something changes. Widgets draw on the client side. Menus, option menu
pop-ups and tooltips are drawn by the server.

A C++11 binding, [`lkw.hpp`](../include/ukiyoe/lkw.hpp), is header-only.

Examples:

- [`examples/gallery.cpp`](../examples/gallery.cpp) (`ukiyoe-gallery`) shows
  every widget through the C++ binding, all usable from the keyboard.
- [`examples/demo.c`](../examples/demo.c) (`ukiyoe-demo`) is a C
  application: a drawing canvas made of custom widget classes, and a text
  editor with files, file boxes and message boxes.

## A first program

C:

```c
#include "ukiyoe/lkw.h"

static void quit(lkw_widget *w, void *ud) { (void)w; lkw_app_quit(ud); }

int main(void)
{
    lkw_app *app = lkw_app_create(NULL, "hello");
    if (!app)
        return 1;
    lkw_window *win = lkw_window_create(app, "Hello", 0, 0, NULL);
    lkw_widget *root = lkw_window_root(win);
    lkw_container_set_padding(root, 12);
    lkw_container_set_spacing(root, 8);
    lkw_label_new(root, "Hello, world");
    lkw_widget *b = lkw_button_new(root, "Quit", quit, app);
    lkw_window_set_default(win, b);
    int rc = lkw_app_run(app);
    lkw_app_destroy(app);
    return rc < 0;
}
```

C++:

```cpp
#include "ukiyoe/lkw.hpp"

int main()
{
    lkw::app app("", "hello");
    lkw::window win(app, "Hello");
    lkw::container root = win.root();
    root.set_padding(12);
    lkw::label(root, "Hello, world");
    lkw::button quit(root, "Quit", [&] { app.quit(); });
    win.set_default(quit);
    return app.run() < 0;
}
```

Link with `ukiyoe_widgets` (which brings `ukiyoe`).

A window created with size 0 x 0 opens at its content's natural size, so
build the content before the first `lkw_app_run` or `lkw_app_step`. The
library tells the server the content's minimum size, so the user cannot make
the window too small. Closing a window destroys it by default, and the
application quits when its last window is gone.

## Timers and descriptors

`lkw_timer_add(app, ms, repeat, fn, ud)` calls `fn` after `ms`
milliseconds, once or repeatedly, until `lkw_timer_remove`.

`lkw_watch_add(app, fd, events, fn, ud)` calls `fn(fd, revents, ud)`
from the loop when a descriptor is ready, so a program can read a pipe, a
socket or a pty without a thread of its own. `events` is
`LKW_WATCH_READ`, `LKW_WATCH_WRITE` or both; a hang-up or error comes as
`LKW_WATCH_READ | LKW_WATCH_HUP`, so the read that follows sees it.
`lkw_watch_set_events` changes what is watched (0 pauses it, as a terminal
does for writing once its output is sent), and `lkw_watch_remove` ends it;
`fn` may remove its own watch. The library never closes the descriptor:
remove the watch before closing it.
`ukiyoe-term` watches each window's pty this way.

## Ownership and lifetimes

- The app owns its windows; a window owns its widget tree. Destroying a
  widget destroys its children.
- Widgets are freed after the current event, so a callback may destroy the
  widget that called it, or its window.
- `lkw_widget_on_destroy(w, fn, ud)` runs `fn` when `w` is freed, for
  releasing what its callbacks use. The C++ binding keeps every
  `std::function` this way, so callbacks live exactly as long as their
  widget.
- In C++, `lkw::app` owns (movable, not copyable); windows and widgets are
  non-owning handles that may be copied. A handle must not be used after
  its widget is destroyed. Creating something the library refuses throws
  `std::runtime_error`. Callbacks must not throw.

## The widgets

| Widget | C | C++ | Keyboard |
|---|---|---|---|
| Boxes, grid | `lkw_hbox_new`, `lkw_vbox_new`, `lkw_grid_new` | `hbox`, `vbox`, `grid` | – |
| Fixed placement | `lkw_fixed_new` | `fixed` | – |
| Spacer, separator | `lkw_spacer_new`, `lkw_separator_new` | `spacer`, `separator` | – |
| Group box | `lkw_group_box_new` | `group_box` | – |
| Label | `lkw_label_new` (bold, justify) | `label` | – |
| Push button | `lkw_button_new` | `button` | Space; Return/Escape as default/cancel |
| Check box | `lkw_check_new` | `check` | Space |
| Radio group | `lkw_radio_group_new`, `lkw_radio_add` | `radio_group` | one Tab stop; arrows |
| Slider | `lkw_slider_new` | `slider` | arrows, Page Up/Down, Home/End |
| Progress bar | `lkw_progress_new` | `progress` | – |
| Option menu | `lkw_option_menu_new` | `option_menu` | Space opens; Up/Down step |
| Scrollbar | `lkw_scrollbar_new` | `scrollbar` | on its own: arrows along it, Page Up/Down, Home/End |
| Scrolled view | `lkw_scrolled_new` | `scrolled` | its content's keys |
| List | `lkw_list_new` | `list` | arrows, Shift extends, Ctrl+Space toggles, Return activates |
| Icon view | `lkw_icon_view_new`, `lkw_icon_view_add` | `icon_view` | arrows in the grid, Shift extends, Ctrl moves, Ctrl+A, Return activates, F2 renames |
| Table | `lkw_table_new`, `lkw_table_add` | `table` | as the list, plus Ctrl+A; click a title to sort |
| Text field | `lkw_text_field_new` | `text_field` | editing keys, Ctrl+A/C/X/V, Return |
| Text editor | `lkw_text_editor_new` | `text_editor` | as the field, plus Return, Tab, Ctrl+Z/Y; Ctrl+Tab leaves |
| Message box | `lkw_message_box` | `message_box` | Return default, Escape cancel |
| File selection box | `lkw_file_box` | `file_box` | Tab through filter, lists, selection, buttons |

Callbacks passed at creation can be replaced later: `lkw_button_on_click`,
`lkw_check_on_toggle`, `lkw_radio_group_on_change`, `lkw_slider_on_change`,
`lkw_option_menu_on_change`, `lkw_scrollbar_on_change`, `lkw_list_on_select`,
`lkw_list_on_activate`, the icon view's and table's `_on_select`,
`_on_activate` and `_on_context`, `lkw_icon_view_on_rename`,
`lkw_table_on_sort`, `lkw_text_field_on_change` / `_on_activate` and
`lkw_text_editor_on_change`. Callbacks report user actions only: setting a
value from the program does not call them.

Children of a scrolled view go into its viewport. A list, icon view, table
or text editor scrolls when it is put in one; only the visible rows are
drawn.

### Images, icon views and tables

An `lkw_image` is a picture for widgets to draw (icons): XRGB pixels up to
256 x 256 and an optional 1-bit mask, both copied. It is uploaded to the
server the first time it is drawn and shared by every widget that shows
it. Images belong to the app and are freed with it; `lkw_image_destroy`
frees one sooner, once no widget shows it. Custom widgets draw them with
`lkw_draw_image`. The C++ `lkw::image` is a handle, like `lkw::window`.

The **icon view** lays out icons (up to 32 x 32) with labels in a grid
that flows to its width. Labels wrap at spaces, `-`, `_` and `.` to two
lines, then end in an ellipsis. Selection follows the list's rules.
Dragging from empty space draws a rubber band: with Ctrl it toggles, and
with Ctrl or Shift it keeps what was selected. Double-click or Return
calls `on_activate`. A right press calls `on_context` with the icon
(selecting it first unless it is selected) or -1, and window coordinates
for a pop-up menu.

With `lkw_icon_view_on_rename` set, F2, or a second slow click on the
label of the only selected icon, edits the name in place. Return, or
leaving the field, asks the callback, which accepts the name by returning
true. Escape cancels.

```c
lkw_widget *view = lkw_icon_view_new(lkw_scrolled_new(root), NULL, NULL);
lkw_image *folder = lkw_image_new(app, 32, 32, pixels, mask);
lkw_icon_view_add(view, "Documents", folder);
lkw_icon_view_on_rename(view, rename_file, NULL); /* return true if done */
```

A **table** shows rows of cells under a header of column titles. The
header stays at the top when the table scrolls. Columns fit their
widest title or cell unless given a width, and the last takes the room
left. The first column can show a 16 x 16 icon. Cells align left or
right (`LKW_TABLE_RIGHT`, for numbers).

Clicking a title sorts by that column; clicking it again reverses the
order. Cells with a key (`lkw_table_set_key`: sizes, times) sort by it,
ahead of cells without one; the rest sort by text, ignoring case and
comparing runs of digits by value ("file9" before "file10"). The sort is
stable, and the selection and cursor follow their rows.

Row indices are positions as shown, so they change when the table is
sorted. Use `lkw_table_set_tag` to find your data from a row.
`lkw_table_sort(t, -1, false)` restores the order rows were added in.

## Layout

Containers size their children from what the children measure. Along a
box's axis each child gets its natural size, and extra space goes to
children with a stretch (`lkw_widget_set_stretch`), in proportion. When
space is short, children shrink toward their minimum. Across the axis, a
child fills the space unless aligned (`lkw_widget_set_align`). A grid's
children flow into cells left to right unless attached to a cell.
Containers have padding and spacing. Layout runs again whenever the window
is resized or a widget asks (`lkw_widget_relayout`).

## Font sizes

The server offers its fonts in a few sizes (11, 13, 16 and 20 px by
default) and announces one as the default. Every widget draws and
measures its text in its font size:

- the size set on it with `lkw_widget_set_font_size`, else
- the size set on its nearest ancestor (so a size on a container or on
  the window's root reaches everything inside), else
- the application's, `lkw_app_set_font_size`, else
- the server's default.

A size is asked for in pixels, and the nearest size the server offers is
used (the smaller on a tie), so a program never asks for one that is not
there; `lkw_widget_font_size` tells which. 0 inherits again. `lk_font_sizes`
lists what the server offers. Changing a size lays the window out again:
labels, buttons, fields, lists and editors measure at the new size,
check boxes and radio buttons grow with the text, and the server grows a
window that no longer fits its content. Scroll bars, sliders and other
non-text parts keep their sizes. Dialogs follow the application's size.

The gallery's size buttons change the application's size; the demo's
Notes window has View > *N* px text, which changes the editor's size
alone.

The server's own title bars, menus, taskbar and tooltips use its default
size, and grow with it from 16 px up.

### The monospace faces

`LK_FACE_MONO` and `LK_FACE_MONO_BOLD` (set with `lk_font` in a custom
widget's draw function) are a fixed-width face in one size, GNU Unifont
unless the server was started with `--mono-font`; `lk_font_size` does not
change them. `lk_mono_cell(display, &w, &h)` gives the cell: 8 by 16
pixels with Unifont, and wide (East Asian) characters take two cells.
The bold face is the regular one drawn twice, a pixel apart, so it keeps
the same cells. A server with no monospace fonts draws them in the regular
face of its default size. `ukiyoe-term` draws its screen this way.

## The keyboard

- Tab and Shift+Tab move the focus through the focusable widgets in tree
  order; Ctrl+Tab does so from widgets that take Tab themselves (the
  editor). `lkw_widget_focus` on a container focuses its first focusable
  widget (a radio group: its selected button).
- Return activates the window's default button (`lkw_window_set_default`)
  unless the focused widget uses it; Escape activates the cancel button.
- Menu accelerators and F10 / Alt+letter for the menu bar are handled by
  the server. An accelerator's key does not reach the focused widget, so an
  Edit menu with Ctrl+C must copy itself: the editor has
  `lkw_text_editor_cut` / `_copy` / `_paste` for that.
  `lkw_window_set_menu_keys_to_client(win, true)` gives F10 and
  Alt+letter to the widgets instead (the accelerators still work), for a
  terminal whose programs use those keys.
- `lkw_window_has_focus` says whether the window has the keyboard focus,
  for widgets that draw differently without it (the terminal's cursor
  becomes an outline).
- Text arrives already composed by the server's input method; editing
  widgets show a composition in progress at the caret.

## Menus, pop-ups and tooltips

`lkw_window_set_menus` gives a window its menu bar and pop-up menus (item ids
below `LKW_MENU_ID_BASE`); `lkw_window_on_menu` receives the choices.
`lkw_window_popup_menu(win, menu, x, y)` opens one of those menus at a
point, as the demo's canvas does on the right button. Use these rather than
the `lk_` calls, which would drop the library's own option-menu pop-ups.

The text widgets cut, copy and paste through the server's clipboard
themselves. Other commands use `lkw_clipboard_set(win, text)` and
`lkw_clipboard_get(win)` (a copy to `free`), as the file manager does
with `file://` lines; only the focused window may use the clipboard.

`lkw_widget_set_tooltip` gives a widget a tooltip. After each layout the
library tells the server where the visible widgets with tooltips are; the
server shows the tip after the pointer rests.

## Dialogs

Dialogs are modal child windows that close themselves after calling back
with the answer:

```c
static void answered(lkw_window *box, uint32_t button, void *ud)
{
    if (button == LKW_MSG_YES)
        save(ud);
}
lkw_message_box(win, LKW_MSG_QUESTION, "Notes", "Save the changes?",
                LKW_MSG_YES | LKW_MSG_NO | LKW_MSG_CANCEL, answered, doc);
```

The file selection box calls back with the chosen path, or NULL when
canceled. `lkw_file_box_get` reaches its parts: the demo's Save As relabels
OK to "Save" and puts a suggested name in the selection field.

Your own dialogs are windows with a parent: `lkw_window_set_modal` blocks the
parent, and `lkw_window_set_resizable(win, false)` keeps them at their
natural size.

## Custom widgets

A widget class is a struct that starts with `lkw_widget` and a table of
functions:

```c
typedef struct {
    lkw_widget base;
    int        value;
} meter;

static void meter_measure(lkw_widget *w, lkw_size *min, lkw_size *nat)
{
    *min = (lkw_size){ 40, 12 };
    *nat = (lkw_size){ 120, 12 };
}

static void meter_draw(lkw_widget *w, lkw_painter *p)
{
    lkw_rect r = w->rect;
    lk_ctx *c = lkw_painter_ctx(p);
    lk_fill_rect(c, r.x, r.y, r.w * ((meter *)w)->value / 100, r.h, 0x3070B0);
    lkw_draw_bevel(p, r, true);
}

static const lkw_class meter_class = {
    "meter", sizeof(meter), NULL, meter_measure, NULL, meter_draw, NULL, NULL,
};

meter *m = (meter *)lkw_widget_new(&meter_class, parent);
```

- `draw` paints inside `w->rect`, in window coordinates; the painter clips
  to it. `lkw_draw_bevel`, `lkw_draw_button_face`, `lkw_draw_focus` and
  `lkw_draw_text` draw in the toolkit's style; the `LKW_COLOR_*` constants
  are its palette.
- Measure text at the widget's size: `lkw_widget_text_width` and
  `lkw_widget_line_height` in `measure`, or the painter's
  `lkw_painter_text_width` and `lkw_painter_line_height` in `draw`. The
  list is already at the widget's size when `draw` is called, so
  `lkw_draw_text` and `lk_text` draw in it. (`lkw_text_width` and
  `lkw_line_height` measure at the server's default size.) A widget that
  keeps widths should check `lkw_widget_font_size` in `measure`, since an
  ancestor's size can change.
- `event` gets pointer events (a pressed widget keeps getting motion until
  release), keys and text when focused, and wheel events. Return true when
  the event was used. Set `base.focusable` to take the keyboard focus and
  draw `lkw_draw_focus` while `w->focused`.
- `activate` is the widget's action when it is a default or cancel button.
- Call `lkw_widget_redraw` when the look changes and `lkw_widget_relayout`
  when the size does.

The demo's canvas, pen swatches and About picture are complete examples.

## Testing without a server

`lkw_app_create_offline_fonts` (one size) or
`lkw_app_create_offline_sizes` (several, like a server's) makes an app with
no server: windows exist only locally, `lkw_window_dispatch` delivers events as if from the server,
`lkw_window_render` returns the display list, and `lkw_app_advance` runs
timers and frees what was destroyed. The test suite drives the gallery and
the demo this way (`tests/test_gallery.cpp`, `tests/test_demo.c`), checking
goldens and every keyboard path. Their goldens are drawn with the
server's default fonts at every size (`tests/golden_render.c`), at 13 and
at 20 px.
