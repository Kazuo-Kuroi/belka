// SPDX-License-Identifier: MIT
//
// gallery - every widget in the toolkit, through the C++ binding.
//
//   ukiyoe-gallery [--display NAME] [--selftest]
//
// Everything works from the keyboard alone: Tab and Shift+Tab move the
// focus through every control in reading order, Space and Return press,
// the arrow keys change values, and the menus open with F10 (server
// side) or their shortcuts. A status line at the bottom says what the
// last control did. --selftest builds the window, lets the server draw
// it and exits (for tests).
//
// Defining GALLERY_NO_MAIN leaves out main() so a test can include this
// file and build the gallery offline.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "ukiyoe/lkw.hpp"

namespace gallery {

enum : uint32_t { MENU_QUIT = 1, MENU_ABOUT = 2, MENU_RESET = 3 };

struct ui {
    lkw::app *app = nullptr;
    std::vector<uint32_t> sizes; // the server's font sizes
    lkw::window win;
    lkw::window dialog; // the last dialog opened
    lkw::label heading, status, value_label;
    lkw::button press, disabled;
    lkw::check enable, bold;
    lkw::radio_group size;
    lkw::slider slider, vslider;
    lkw::progress progress;
    lkw::option_menu scheme;
    lkw::scrollbar scroll;
    lkw::text_field name, password;
    lkw::scrolled list_view, editor_view;
    lkw::list list;
    lkw::text_editor editor;
    lkw::button info, warning, error, question, open;
    int presses = 0;
};

inline std::string itos(long v)
{
    char b[24];
    std::snprintf(b, sizeof b, "%ld", v);
    return b;
}

inline void say(ui &g, const std::string &s) { g.status.set_text(s); }

inline void set_value(ui &g, int32_t v)
{
    g.progress.set(v, 100);
    g.value_label.set_text("Value: " + itos(v));
}

// Select the application's text size in the size group.
inline void select_size(ui &g)
{
    uint32_t px = g.app->font_size();
    for (std::size_t i = 0; i < g.sizes.size(); i++)
        if (g.sizes[i] == px)
            g.size.select(static_cast<int>(i));
}

// The list and the editor show as many lines at every text size: their
// natural sizes were chosen at 13 px (line height 18).
inline void size_views(ui &g)
{
    int32_t lh = g.list.line_height();
    g.list_view.set_natural_size(130 * lh / 18, 110 * lh / 18);
    g.editor_view.set_natural_size(200 * lh / 18, 110 * lh / 18);
}

inline void build_buttons(ui &g, const lkw::widget &parent)
{
    lkw::group_box box(parent, "Buttons");
    g.press = lkw::button(box, "Press Me", [&g] {
        g.presses++;
        say(g, "Pressed " + itos(g.presses) +
                   (g.presses == 1 ? " time" : " times"));
    });
    g.press.set_tooltip("A push button: click it, or Space when focused");
    g.disabled = lkw::button(box, "Disabled", [&g] {
        say(g, "The once-disabled button was pressed");
    });
    g.disabled.set_enabled(false);
    g.enable = lkw::check(box, "Enable the button above", false,
                          [&g](bool on) {
                              g.disabled.set_enabled(on);
                              say(g, on ? "Button enabled" : "Button disabled");
                          });
    g.bold = lkw::check(box, "Bold heading", true, [&g](bool on) {
        g.heading.set_bold(on);
        say(g, on ? "Heading in bold" : "Heading in regular");
    });
    lkw::separator{ box };
    // The text size of the whole application: one choice per size the
    // server offers.
    g.size = lkw::radio_group(box, true);
    for (uint32_t px : g.sizes)
        g.size.add(itos(px) + " px text");
    select_size(g);
    g.size.set_tooltip("A radio group: the arrow keys choose the text size");
    g.size.set_on_change([&g](int i) {
        if (i < 0 || i >= static_cast<int>(g.sizes.size()))
            return;
        g.app->set_font_size(g.sizes[i]);
        size_views(g);
        say(g, "Text size: " + itos(g.sizes[i]) + " px");
    });
}

inline void build_values(ui &g, const lkw::widget &parent)
{
    lkw::group_box box(parent, "Values");
    box.set_stretch(1, 0);
    lkw::hbox row(box);
    lkw::vbox col(row, 4);
    col.set_stretch(1, 0);
    g.value_label = lkw::label(col, "");
    g.slider = lkw::slider(col, false, 0, 100, 40, [&g](int32_t v) {
        g.vslider.set_value(v);
        set_value(g, v);
        say(g, "Slider at " + itos(v));
    });
    g.slider.set_tooltip("Left/Right step, Page Up/Down page, Home/End");
    g.progress = lkw::progress(col);
    g.vslider = lkw::slider(row, true, 0, 100, 40, [&g](int32_t v) {
        g.slider.set_value(v);
        set_value(g, v);
        say(g, "Vertical slider at " + itos(v));
    });
    set_value(g, 40);

    lkw::hbox opt(box);
    lkw::label(opt, "Scheme:");
    g.scheme = lkw::option_menu(opt, { "Indigo", "Granite", "Sand", "Ukiyo" },
                                0, [&g](int i) {
                                    say(g, "Scheme " + itos(i + 1) + " of 4");
                                });
    g.scheme.set_tooltip("An option menu: Space opens it, Up/Down steps");

    lkw::label(box, "Scrollbar:");
    g.scroll = lkw::scrollbar(box, false, [&g](int32_t v) {
        say(g, "Scrollbar at " + itos(v));
    });
    g.scroll.set(0, 10, 100);
}

inline void build_text(ui &g, const lkw::widget &parent)
{
    lkw::group_box box(parent, "Text");
    box.set_stretch(1, 1);
    lkw::grid form(box, 2);
    lkw::label(form, "Name:");
    g.name = lkw::text_field(form, "Hokusai");
    g.name.set_stretch(1, 0);
    g.name.set_on_activate([&g] { say(g, "Hello, " + g.name.text()); });
    g.name.set_tooltip("Return greets");
    lkw::label(form, "Password:");
    g.password = lkw::text_field(form, "");
    g.password.set_password(true);
    g.password.set_on_change([&g] {
        say(g, "Password: " + itos(static_cast<long>(g.password.text().size())) +
                   " bytes");
    });

    lkw::hbox row(box);
    row.set_stretch(1, 1);
    g.list_view = lkw::scrolled(row);
    g.list = lkw::list(g.list_view, true);
    static const char *const views[] = {
        "Fuji from Kanaya",   "The Great Wave",   "Red Fuji",
        "Rainstorm",          "Ejiri",            "Kajikazawa",
        "Mishima Pass",       "Lake Suwa",        "Inume Pass",
        "Shichiri Beach",     "Umezawa Manor",    "Senju",
        "Tama River",         "Hodogaya",         "Ushibori",
    };
    for (const char *v : views)
        g.list.add(v);
    g.list.set_on_select([&g] {
        int n = 0;
        for (int i = 0; i < g.list.count(); i++)
            n += g.list.is_selected(i);
        say(g, itos(n) + (n == 1 ? " view selected" : " views selected"));
    });
    g.list.set_on_activate([&g] {
        say(g, "Opened \"" + g.list.item(g.list.cursor()) + "\"");
    });
    g.list.set_tooltip("Ctrl+Space toggles, Shift extends, Return opens");

    g.editor_view = lkw::scrolled(row);
    g.editor_view.set_stretch(1, 1);
    g.editor = lkw::text_editor(g.editor_view, "Thirty-six views,\n"
                                    "one mountain.\n\n"
                                    "Type here; Ctrl+Tab leaves.");
    g.editor.set_wrap(true);
    g.editor.set_on_change([&g] {
        say(g, "Editor: " + itos(g.editor.line_count()) + " lines");
    });
    size_views(g);
}

inline void build_dialogs(ui &g, const lkw::widget &parent)
{
    lkw::group_box box(parent, "Dialogs");
    struct kind {
        lkw::button *b;
        const char *label, *title, *text;
        lkw_msg_kind k;
        uint32_t buttons;
    };
    const kind kinds[] = {
        { &g.info, "Information...", "Information",
          "The gallery shows every widget in the toolkit.", LKW_MSG_INFO,
          LKW_MSG_OK },
        { &g.warning, "Warning...", "Warning",
          "This is only a warning; nothing will happen.", LKW_MSG_WARNING,
          LKW_MSG_OK | LKW_MSG_CANCEL },
        { &g.error, "Error...", "Error", "Something went wrong (not really).",
          LKW_MSG_ERROR, LKW_MSG_OK },
        { &g.question, "Question...", "Question", "Do you like woodblock prints?",
          LKW_MSG_QUESTION, LKW_MSG_YES | LKW_MSG_NO | LKW_MSG_CANCEL },
    };
    for (const kind &k : kinds) {
        std::string title = k.title, text = k.text;
        lkw_msg_kind mk = k.k;
        uint32_t buttons = k.buttons;
        *k.b = lkw::button(box, k.label, [&g, title, text, mk, buttons] {
            g.dialog = lkw::message_box(g.win, mk, title, text, buttons, [&g](uint32_t b) {
                say(g, std::string("Answer: ") +
                           (b == LKW_MSG_OK    ? "OK"
                            : b == LKW_MSG_YES ? "Yes"
                            : b == LKW_MSG_NO  ? "No"
                                               : "Cancel"));
            });
        });
    }
    g.open = lkw::button(box, "Open File...", [&g] {
        g.dialog = lkw::file_box(g.win, "Open File", "", [&g](bool ok, const std::string &p) {
            say(g, ok ? "Chose " + p : std::string("No file chosen"));
        });
    });
    g.open.set_tooltip("A Motif-style file selection box");
}

inline void reset(ui &g)
{
    g.enable.set_checked(false);
    g.disabled.set_enabled(false);
    g.bold.set_checked(true);
    g.heading.set_bold(true);
    g.app->set_font_size(0);
    select_size(g);
    size_views(g);
    g.slider.set_value(40);
    g.vslider.set_value(40);
    set_value(g, 40);
    g.scheme.select(0);
    g.scroll.set(0, 10, 100);
    g.presses = 0;
    say(g, "Reset");
}

inline lk::menus make_menus()
{
    lk::menus m;
    int file = m.add_menu(), help = m.add_menu();
    m.add_item(0, 0, "File", 0, file);
    m.add_item(0, 0, "Help", 0, help);
    m.add_item(file, MENU_RESET, "Reset", 0, -1, LK_KEY_A + ('r' - 'a'),
               LK_MOD_CTRL);
    m.add_separator(file);
    m.add_item(file, MENU_QUIT, "Quit", 0, -1, LK_KEY_A + ('q' - 'a'),
               LK_MOD_CTRL);
    m.add_item(help, MENU_ABOUT, "About the Gallery");
    return m;
}

// Build the gallery in a new window of app. g must stay where it is
// while the window lives (the callbacks refer to it).
inline void build(lkw::app &app, ui &g)
{
    g.app = &app;
    g.sizes = app.font_sizes();
    g.win = lkw::window(app, "Widget Gallery");
    lkw::container root = g.win.root();
    root.set_padding(8);
    root.set_spacing(8);
    g.heading = lkw::label(root, "Ukiyo-e widget gallery \xE6\xB5\xAE\xE4\xB8\x96\xE7\xB5\xB5");
    g.heading.set_bold(true);

    lkw::hbox top(root, 8);
    build_buttons(g, top);
    build_values(g, top);
    lkw::hbox middle(root, 8);
    middle.set_stretch(1, 1);
    build_text(g, middle);
    build_dialogs(g, middle);

    lkw::separator{ root };
    g.status = lkw::label(root, "Tab moves through every control.");

    g.win.set_menus(make_menus());
    g.win.on_menu([&g, &app](uint32_t id) {
        switch (id) {
        case MENU_QUIT:
            app.quit();
            break;
        case MENU_RESET:
            reset(g);
            break;
        case MENU_ABOUT:
            g.dialog = lkw::message_box(g.win, LKW_MSG_INFO, "About the Gallery",
                             "Ukiyo-e widget gallery\n"
                             "Every widget, from mouse or keyboard.");
            break;
        }
    });
    g.press.focus();
}

} // namespace gallery

#ifndef GALLERY_NO_MAIN
int main(int argc, char **argv)
{
    std::string display;
    bool selftest = false;
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--display") && i + 1 < argc)
            display = argv[++i];
        else if (!std::strcmp(argv[i], "--selftest"))
            selftest = true;
        else {
            std::fprintf(stderr, "usage: %s [--display NAME] [--selftest]\n",
                         argv[0]);
            return 2;
        }
    }
    try {
        lkw::app app(display, "ukiyoe-gallery");
        gallery::ui g;
        gallery::build(app, g);
        if (selftest) {
            // Let the window open and draw, press a few things, and leave.
            for (int i = 0; i < 20 && app.step(20) > 0; i++) {
            }
            g.slider.set_value(75);
            gallery::set_value(g, 75);
            for (int i = 0; i < 10 && app.step(20) > 0; i++) {
            }
            if (!g.win.lk()) {
                std::fprintf(stderr, "ukiyoe-gallery: no window\n");
                return 1;
            }
            std::puts("ukiyoe-gallery: selftest ok");
            return 0;
        }
        int r = app.run();
        return r < 0 ? 1 : 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "ukiyoe-gallery: %s\n", e.what());
        return 1;
    }
}
#endif
