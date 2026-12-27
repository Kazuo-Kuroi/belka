// SPDX-License-Identifier: MIT
//
// lkw.hpp - C++11 binding for the widget library (lkw.h), header-only.
//
// Ownership follows the C library:
//   - lkw::app owns the application and everything in it (movable, not
//     copyable). Destroying it destroys every window and widget.
//   - Windows and widgets belong to the tree: lkw::window and the widget
//     classes are small non-owning handles that can be copied freely. A
//     window or widget lives until it is destroyed (destroy()), its window
//     goes, or the app goes; a handle to it must not be used after that.
//
// Callbacks are std::function objects. Each is kept with its widget (or
// window) and released when that is freed. They must not throw: an
// exception leaving a callback calls std::terminate.
//
// Creating something the library refuses (no memory, a bad parent)
// throws std::runtime_error.
//
//   lkw::app app("", "hello");
//   lkw::window win(app, "Hello", 300, 200);
//   lkw::vbox box(win.root());
//   lkw::label(box, "Hello, world");
//   lkw::button(box, "Quit", [&] { app.quit(); });
//   return app.run();
#ifndef UKIYOE_LKW_HPP
#define UKIYOE_LKW_HPP

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "ukiyoe/lk.hpp"
#include "ukiyoe/lkw.h"

namespace lkw {

using rect = lkw_rect;
using size = lkw_size;

namespace detail {

inline lkw_widget *made(lkw_widget *w)
{
    if (!w)
        throw std::runtime_error("cannot create widget");
    return w;
}

// Keep f with widget w until w is freed; returns where it is kept.
template <class F> F *keep(lkw_widget *w, F f)
{
    F *p = new F(std::move(f));
    if (!lkw_widget_on_destroy(
            w, [](lkw_widget *, void *ud) { delete static_cast<F *>(ud); },
            p)) {
        delete p;
        throw std::bad_alloc();
    }
    return p;
}

// C callbacks calling std::functions kept with keep().
inline void call0(lkw_widget *, void *ud) noexcept
{
    auto &f = *static_cast<std::function<void()> *>(ud);
    if (f)
        f();
}

// Callbacks that report a value read back from the widget.
template <class T> struct value_fn {
    std::function<void(T)> fn;
    T (*get)(const lkw_widget *);
};
template <class T> inline void call_value(lkw_widget *w, void *ud) noexcept
{
    auto *v = static_cast<value_fn<T> *>(ud);
    if (v->fn)
        v->fn(v->get(w));
}
template <class T>
inline value_fn<T> *keep_value(lkw_widget *w, std::function<void(T)> fn,
                               T (*get)(const lkw_widget *))
{
    return keep(w, value_fn<T>{ std::move(fn), get });
}
inline bool get_check(const lkw_widget *w) { return lkw_check_get(w); }
inline int get_radio(const lkw_widget *w) { return lkw_radio_get(w); }
inline int32_t get_slider(const lkw_widget *w) { return lkw_slider_get(w); }
inline int get_option(const lkw_widget *w) { return lkw_option_menu_get(w); }
inline int32_t get_scrollbar(const lkw_widget *w) { return lkw_scrollbar_get(w); }

inline std::function<void()> *keep0(lkw_widget *w, std::function<void()> fn)
{
    return keep(w, std::move(fn));
}

} // namespace detail

// ---- Widgets ---------------------------------------------------------------

class widget {
public:
    widget() : w_(nullptr) {}
    explicit widget(lkw_widget *w) : w_(w) {}

    lkw_widget *get() const { return w_; }
    explicit operator bool() const { return w_ != nullptr; }

    void destroy()
    {
        lkw_widget_destroy(w_);
        w_ = nullptr;
    }
    // Font size in pixels (0 inherits); see lkw_widget_set_font_size.
    void set_font_size(uint32_t px) { lkw_widget_set_font_size(w_, px); }
    uint32_t font_size() const { return lkw_widget_font_size(w_); }
    int32_t text_width(const std::string &t,
                       uint32_t face = LK_FACE_REGULAR) const
    {
        return lkw_widget_text_width(w_, face, t.data(), t.size());
    }
    int32_t line_height() const { return lkw_widget_line_height(w_); }
    void set_visible(bool v) { lkw_widget_set_visible(w_, v); }
    void set_enabled(bool e) { lkw_widget_set_enabled(w_, e); }
    bool visible() const { return w_->visible; }
    bool enabled() const { return w_->enabled; }
    bool focused() const { return w_->focused; }
    void set_tooltip(const std::string &t)
    {
        lkw_widget_set_tooltip(w_, t.c_str());
    }
    std::string tooltip() const
    {
        const char *t = lkw_widget_tooltip(w_);
        return t ? t : "";
    }
    void focus() { lkw_widget_focus(w_); }
    void set_stretch(int32_t sx, int32_t sy) { lkw_widget_set_stretch(w_, sx, sy); }
    void set_align(lkw_align ax, lkw_align ay) { lkw_widget_set_align(w_, ax, ay); }
    void redraw() { lkw_widget_redraw(w_); }
    void relayout() { lkw_widget_relayout(w_); }
    rect bounds() const { return w_->rect; }
    // Call fn when the widget is freed.
    void on_destroy(std::function<void()> fn)
    {
        auto *p = new std::function<void()>(std::move(fn));
        if (!lkw_widget_on_destroy(
                w_,
                [](lkw_widget *, void *ud) {
                    std::unique_ptr<std::function<void()>> f(
                        static_cast<std::function<void()> *>(ud));
                    if (*f)
                        (*f)();
                },
                p)) {
            delete p;
            throw std::bad_alloc();
        }
    }

protected:
    lkw_widget *w_;
};

// Boxes, grids and group boxes: padding and spacing.
class container : public widget {
public:
    container() {}
    explicit container(lkw_widget *w) : widget(w) {}
    void set_padding(int32_t p) { lkw_container_set_padding(w_, p); }
    void set_spacing(int32_t s) { lkw_container_set_spacing(w_, s); }
};

class hbox : public container {
public:
    hbox() {}
    explicit hbox(lkw_widget *w) : container(w) {}
    explicit hbox(const widget &parent, int32_t spacing = 6)
        : container(detail::made(lkw_hbox_new(parent.get(), spacing)))
    {
    }
};

class vbox : public container {
public:
    vbox() {}
    explicit vbox(lkw_widget *w) : container(w) {}
    explicit vbox(const widget &parent, int32_t spacing = 6)
        : container(detail::made(lkw_vbox_new(parent.get(), spacing)))
    {
    }
};

class grid : public container {
public:
    grid() {}
    explicit grid(lkw_widget *w) : container(w) {}
    grid(const widget &parent, int32_t columns, int32_t hspacing = 6,
         int32_t vspacing = 6)
        : container(detail::made(
              lkw_grid_new(parent.get(), columns, hspacing, vspacing)))
    {
    }
    void attach(const widget &child, int32_t col, int32_t row,
                int32_t col_span = 1, int32_t row_span = 1)
    {
        lkw_grid_attach(w_, child.get(), col, row, col_span, row_span);
    }
};

class fixed : public widget {
public:
    fixed() {}
    explicit fixed(lkw_widget *w) : widget(w) {}
    explicit fixed(const widget &parent)
        : widget(detail::made(lkw_fixed_new(parent.get())))
    {
    }
    void put(const widget &child, int32_t x, int32_t y, int32_t w = 0,
             int32_t h = 0)
    {
        lkw_fixed_put(w_, child.get(), x, y, w, h);
    }
};

class spacer : public widget {
public:
    spacer() {}
    explicit spacer(lkw_widget *w) : widget(w) {}
    spacer(const widget &parent, int32_t w, int32_t h)
        : widget(detail::made(lkw_spacer_new(parent.get(), w, h)))
    {
    }
};

class group_box : public container {
public:
    group_box() {}
    explicit group_box(lkw_widget *w) : container(w) {}
    group_box(const widget &parent, const std::string &title)
        : container(detail::made(lkw_group_box_new(parent.get(), title.c_str())))
    {
    }
};

class separator : public widget {
public:
    separator() {}
    explicit separator(lkw_widget *w) : widget(w) {}
    explicit separator(const widget &parent, bool vertical = false)
        : widget(detail::made(lkw_separator_new(parent.get(), vertical)))
    {
    }
};

class label : public widget {
public:
    label() {}
    explicit label(lkw_widget *w) : widget(w) {}
    label(const widget &parent, const std::string &text)
        : widget(detail::made(lkw_label_new(parent.get(), text.c_str())))
    {
    }
    void set_text(const std::string &t) { lkw_label_set_text(w_, t.c_str()); }
    std::string text() const { return lkw_label_get(w_); }
    void set_bold(bool b) { lkw_label_set_bold(w_, b); }
    void set_justify(lkw_align j) { lkw_label_set_justify(w_, j); }
};

class button : public widget {
public:
    button() {}
    explicit button(lkw_widget *w) : widget(w) {}
    button(const widget &parent, const std::string &text,
           std::function<void()> on_click = nullptr)
        : widget(detail::made(
              lkw_button_new(parent.get(), text.c_str(), nullptr, nullptr)))
    {
        if (on_click)
            set_on_click(std::move(on_click));
    }
    void set_label(const std::string &t) { lkw_button_set_label(w_, t.c_str()); }
    void set_on_click(std::function<void()> fn)
    {
        lkw_button_on_click(w_, detail::call0, detail::keep0(w_, std::move(fn)));
    }
};

class check : public widget {
public:
    check() {}
    explicit check(lkw_widget *w) : widget(w) {}
    check(const widget &parent, const std::string &text, bool checked = false,
          std::function<void(bool)> on_toggle = nullptr)
        : widget(detail::made(lkw_check_new(parent.get(), text.c_str(), checked,
                                            nullptr, nullptr)))
    {
        if (on_toggle)
            set_on_toggle(std::move(on_toggle));
    }
    bool checked() const { return lkw_check_get(w_); }
    void set_checked(bool c) { lkw_check_set(w_, c); }
    void set_on_toggle(std::function<void(bool)> fn)
    {
        lkw_check_on_toggle(w_, detail::call_value<bool>,
                            detail::keep_value(w_, std::move(fn), detail::get_check));
    }
};

class radio_group : public container {
public:
    radio_group() {}
    explicit radio_group(lkw_widget *w) : container(w) {}
    explicit radio_group(const widget &parent, bool vertical = true,
                         std::function<void(int)> on_change = nullptr)
        : container(detail::made(
              lkw_radio_group_new(parent.get(), vertical, nullptr, nullptr)))
    {
        if (on_change)
            set_on_change(std::move(on_change));
    }
    widget add(const std::string &text)
    {
        return widget(detail::made(lkw_radio_add(w_, text.c_str())));
    }
    int selected() const { return lkw_radio_get(w_); }
    void select(int i) { lkw_radio_set(w_, i); }
    void set_on_change(std::function<void(int)> fn)
    {
        lkw_radio_group_on_change(
            w_, detail::call_value<int>,
            detail::keep_value(w_, std::move(fn), detail::get_radio));
    }
};

class slider : public widget {
public:
    slider() {}
    explicit slider(lkw_widget *w) : widget(w) {}
    slider(const widget &parent, bool vertical, int32_t min, int32_t max,
           int32_t value, std::function<void(int32_t)> on_change = nullptr)
        : widget(detail::made(lkw_slider_new(parent.get(), vertical, min, max,
                                             value, nullptr, nullptr)))
    {
        if (on_change)
            set_on_change(std::move(on_change));
    }
    int32_t value() const { return lkw_slider_get(w_); }
    void set_value(int32_t v) { lkw_slider_set(w_, v); }
    void set_steps(int32_t step, int32_t page) { lkw_slider_set_steps(w_, step, page); }
    void set_on_change(std::function<void(int32_t)> fn)
    {
        lkw_slider_on_change(
            w_, detail::call_value<int32_t>,
            detail::keep_value(w_, std::move(fn), detail::get_slider));
    }
};

class progress : public widget {
public:
    progress() {}
    explicit progress(lkw_widget *w) : widget(w) {}
    explicit progress(const widget &parent)
        : widget(detail::made(lkw_progress_new(parent.get())))
    {
    }
    void set(int32_t value, int32_t max) { lkw_progress_set(w_, value, max); }
};

class option_menu : public widget {
public:
    option_menu() {}
    explicit option_menu(lkw_widget *w) : widget(w) {}
    option_menu(const widget &parent, const std::vector<std::string> &items,
                int selected = 0, std::function<void(int)> on_change = nullptr)
        : widget(make(parent, items, selected))
    {
        if (on_change)
            set_on_change(std::move(on_change));
    }
    int selected() const { return lkw_option_menu_get(w_); }
    void select(int i) { lkw_option_menu_set(w_, i); }
    void set_on_change(std::function<void(int)> fn)
    {
        lkw_option_menu_on_change(
            w_, detail::call_value<int>,
            detail::keep_value(w_, std::move(fn), detail::get_option));
    }

private:
    static lkw_widget *make(const widget &parent,
                            const std::vector<std::string> &items, int sel)
    {
        std::vector<const char *> v;
        for (const auto &s : items)
            v.push_back(s.c_str());
        return detail::made(lkw_option_menu_new(parent.get(), v.data(),
                                                static_cast<int>(v.size()),
                                                sel, nullptr, nullptr));
    }
};

class text_field : public widget {
public:
    text_field() {}
    explicit text_field(lkw_widget *w) : widget(w) {}
    explicit text_field(const widget &parent, const std::string &text = "")
        : widget(detail::made(lkw_text_field_new(parent.get(), text.c_str())))
    {
    }
    std::string text() const { return lkw_text_field_get(w_); }
    void set_text(const std::string &t) { lkw_text_field_set(w_, t.c_str()); }
    void select(int32_t start, int32_t end) { lkw_text_field_select(w_, start, end); }
    void selection(int32_t &start, int32_t &end) const
    {
        lkw_text_field_selection(w_, &start, &end);
    }
    int32_t caret() const { return lkw_text_field_caret(w_); }
    void set_password(bool p) { lkw_text_field_set_password(w_, p); }
    void set_max_length(int32_t chars) { lkw_text_field_set_max_length(w_, chars); }
    void set_editable(bool e) { lkw_text_field_set_editable(w_, e); }
    void set_on_change(std::function<void()> fn)
    {
        lkw_text_field_on_change(w_, detail::call0, detail::keep(w_, std::move(fn)));
    }
    void set_on_activate(std::function<void()> fn)
    {
        lkw_text_field_on_activate(w_, detail::call0,
                                   detail::keep(w_, std::move(fn)));
    }
};

class scrollbar : public widget {
public:
    scrollbar() {}
    explicit scrollbar(lkw_widget *w) : widget(w) {}
    scrollbar(const widget &parent, bool vertical,
              std::function<void(int32_t)> on_change = nullptr)
        : widget(detail::made(
              lkw_scrollbar_new(parent.get(), vertical, nullptr, nullptr)))
    {
        if (on_change)
            set_on_change(std::move(on_change));
    }
    void set(int32_t value, int32_t page, int32_t total)
    {
        lkw_scrollbar_set(w_, value, page, total);
    }
    void set_step(int32_t step) { lkw_scrollbar_set_step(w_, step); }
    int32_t value() const { return lkw_scrollbar_get(w_); }
    void set_on_change(std::function<void(int32_t)> fn)
    {
        lkw_scrollbar_on_change(
            w_, detail::call_value<int32_t>,
            detail::keep_value(w_, std::move(fn), detail::get_scrollbar));
    }
};

// Children created with a scrolled view as their parent go into its
// viewport.
class scrolled : public widget {
public:
    scrolled() {}
    explicit scrolled(lkw_widget *w) : widget(w) {}
    explicit scrolled(const widget &parent)
        : widget(detail::made(lkw_scrolled_new(parent.get())))
    {
    }
    void set_natural_size(int32_t w, int32_t h)
    {
        lkw_scrolled_set_natural_size(w_, w, h);
    }
    void scroll_to(int32_t x, int32_t y) { lkw_scrolled_scroll_to(w_, x, y); }
    size offset() const { return lkw_scrolled_offset(w_); }
    rect viewport() const { return lkw_scrolled_viewport(w_); }
};

class list : public widget {
public:
    list() {}
    explicit list(lkw_widget *w) : widget(w) {}
    explicit list(const widget &parent, bool multiple = false,
                  std::function<void()> on_select = nullptr)
        : widget(detail::made(lkw_list_new(parent.get(), multiple, nullptr,
                                           nullptr)))
    {
        if (on_select)
            set_on_select(std::move(on_select));
    }
    int add(const std::string &t) { return lkw_list_add(w_, t.c_str()); }
    void clear() { lkw_list_clear(w_); }
    int count() const { return lkw_list_count(w_); }
    std::string item(int i) const
    {
        const char *t = lkw_list_item(w_, i);
        return t ? t : "";
    }
    int selected() const { return lkw_list_selected(w_); }
    bool is_selected(int i) const { return lkw_list_is_selected(w_, i); }
    void select(int i, bool on = true) { lkw_list_select(w_, i, on); }
    int cursor() const { return lkw_list_cursor(w_); }
    void set_on_select(std::function<void()> fn)
    {
        lkw_list_on_select(w_, detail::call0, detail::keep0(w_, std::move(fn)));
    }
    void set_on_activate(std::function<void()> fn)
    {
        lkw_list_on_activate(w_, detail::call0, detail::keep(w_, std::move(fn)));
    }
};

// A non-owning handle to a picture for widgets (icons): XRGB pixels,
// w x h, and an optional mask of h rows of (w + 7) / 8 bytes. The app
// frees its images when it is destroyed; destroy() frees one sooner,
// once no widget shows it.
class image {
public:
    image() : i_(nullptr) {}
    explicit image(lkw_image *i) : i_(i) {}
    image(lkw_app *a, int32_t w, int32_t h, const uint32_t *pixels,
          const uint8_t *mask = nullptr)
        : i_(lkw_image_new(a, w, h, pixels, mask))
    {
        if (!i_)
            throw std::runtime_error("cannot create image");
    }
    lkw_image *get() const { return i_; }
    explicit operator bool() const { return i_ != nullptr; }
    lkw::size size() const { return lkw_image_size(i_); }
    void destroy()
    {
        lkw_image_destroy(i_);
        i_ = nullptr;
    }

private:
    lkw_image *i_;
};

namespace detail {
struct context_fn {
    std::function<void(int, int32_t, int32_t)> fn;
};
inline void call_context(lkw_widget *, int i, int32_t x, int32_t y,
                         void *ud) noexcept
{
    auto *c = static_cast<context_fn *>(ud);
    if (c->fn)
        c->fn(i, x, y);
}
struct rename_fn {
    std::function<bool(int, const std::string &)> fn;
};
inline bool call_rename(lkw_widget *, int i, const char *name,
                        void *ud) noexcept
{
    auto *r = static_cast<rename_fn *>(ud);
    try {
        return r->fn && r->fn(i, name);
    } catch (...) {
        return false;
    }
}
struct sort_fn {
    std::function<void(int, bool)> fn;
};
inline void call_sort(lkw_widget *, int col, bool desc, void *ud) noexcept
{
    auto *f = static_cast<sort_fn *>(ud);
    if (f->fn)
        f->fn(col, desc);
}
} // namespace detail

class icon_view : public widget {
public:
    icon_view() {}
    explicit icon_view(lkw_widget *w) : widget(w) {}
    explicit icon_view(const widget &parent,
                       std::function<void()> on_select = nullptr)
        : widget(detail::made(lkw_icon_view_new(parent.get(), nullptr,
                                                nullptr)))
    {
        if (on_select)
            set_on_select(std::move(on_select));
    }
    int add(const std::string &label, image icon = image())
    {
        return lkw_icon_view_add(w_, label.c_str(), icon.get());
    }
    void clear() { lkw_icon_view_clear(w_); }
    int count() const { return lkw_icon_view_count(w_); }
    std::string label(int i) const
    {
        const char *t = lkw_icon_view_label(w_, i);
        return t ? t : "";
    }
    void set_label(int i, const std::string &l)
    {
        lkw_icon_view_set_label(w_, i, l.c_str());
    }
    void set_icon(int i, image icon) { lkw_icon_view_set_icon(w_, i, icon.get()); }
    int selected() const { return lkw_icon_view_selected(w_); }
    bool is_selected(int i) const { return lkw_icon_view_is_selected(w_, i); }
    void select(int i, bool on = true) { lkw_icon_view_select(w_, i, on); }
    int cursor() const { return lkw_icon_view_cursor(w_); }
    void rename(int i) { lkw_icon_view_rename(w_, i); }
    bool renaming() const { return lkw_icon_view_renaming(w_); }
    rect item_rect(int i) const { return lkw_icon_view_item_rect(w_, i); }
    int item_at(int32_t x, int32_t y) const
    {
        return lkw_icon_view_item_at(w_, x, y);
    }
    void set_on_select(std::function<void()> fn)
    {
        lkw_icon_view_on_select(w_, detail::call0,
                                detail::keep0(w_, std::move(fn)));
    }
    void set_on_activate(std::function<void()> fn)
    {
        lkw_icon_view_on_activate(w_, detail::call0,
                                  detail::keep0(w_, std::move(fn)));
    }
    // fn(index or -1, x, y): a right press, in window coordinates.
    void set_on_context(std::function<void(int, int32_t, int32_t)> fn)
    {
        lkw_icon_view_on_context(
            w_, detail::call_context,
            detail::keep(w_, detail::context_fn{ std::move(fn) }));
    }
    // fn(index, new name): true accepts it.
    void set_on_rename(std::function<bool(int, const std::string &)> fn)
    {
        lkw_icon_view_on_rename(
            w_, detail::call_rename,
            detail::keep(w_, detail::rename_fn{ std::move(fn) }));
    }
};

class table : public widget {
public:
    table() {}
    explicit table(lkw_widget *w) : widget(w) {}
    table(const widget &parent, int columns, bool multiple = false,
          std::function<void()> on_select = nullptr)
        : widget(detail::made(lkw_table_new(parent.get(), columns, multiple,
                                            nullptr, nullptr)))
    {
        if (on_select)
            set_on_select(std::move(on_select));
    }
    void set_column(int col, const std::string &title, int32_t width = 0,
                    int align = LKW_TABLE_LEFT)
    {
        lkw_table_set_column(w_, col, title.c_str(), width, align);
    }
    int add(const std::vector<std::string> &cells, image icon = image())
    {
        std::vector<const char *> c;
        for (const auto &s : cells)
            c.push_back(s.c_str());
        // Missing cells are empty.
        int n = columns_();
        while (static_cast<int>(c.size()) < n)
            c.push_back(nullptr);
        return lkw_table_add(w_, c.data(), icon.get());
    }
    void set_cell(int row, int col, const std::string &t)
    {
        lkw_table_set_cell(w_, row, col, t.c_str());
    }
    std::string cell(int row, int col) const
    {
        const char *t = lkw_table_cell(w_, row, col);
        return t ? t : "";
    }
    void set_key(int row, int col, int64_t key) { lkw_table_set_key(w_, row, col, key); }
    void set_tag(int row, intptr_t tag) { lkw_table_set_tag(w_, row, tag); }
    intptr_t tag(int row) const { return lkw_table_tag(w_, row); }
    void clear() { lkw_table_clear(w_); }
    int count() const { return lkw_table_count(w_); }
    void sort(int col, bool descending = false) { lkw_table_sort(w_, col, descending); }
    int sort_column(bool *descending = nullptr) const
    {
        return lkw_table_sort_column(w_, descending);
    }
    int selected() const { return lkw_table_selected(w_); }
    bool is_selected(int row) const { return lkw_table_is_selected(w_, row); }
    void select(int row, bool on = true) { lkw_table_select(w_, row, on); }
    int cursor() const { return lkw_table_cursor(w_); }
    rect row_rect(int row) const { return lkw_table_row_rect(w_, row); }
    rect header_rect(int col) const { return lkw_table_header_rect(w_, col); }
    void set_on_select(std::function<void()> fn)
    {
        lkw_table_on_select(w_, detail::call0, detail::keep0(w_, std::move(fn)));
    }
    void set_on_activate(std::function<void()> fn)
    {
        lkw_table_on_activate(w_, detail::call0, detail::keep0(w_, std::move(fn)));
    }
    void set_on_context(std::function<void(int, int32_t, int32_t)> fn)
    {
        lkw_table_on_context(
            w_, detail::call_context,
            detail::keep(w_, detail::context_fn{ std::move(fn) }));
    }
    // fn(column, descending): after the user sorts from the header.
    void set_on_sort(std::function<void(int, bool)> fn)
    {
        lkw_table_on_sort(w_, detail::call_sort,
                          detail::keep(w_, detail::sort_fn{ std::move(fn) }));
    }

private:
    int columns_() const { return lkw_table_columns(w_); }
};

class text_editor : public widget {
public:
    text_editor() {}
    explicit text_editor(lkw_widget *w) : widget(w) {}
    explicit text_editor(const widget &parent, const std::string &text = "")
        : widget(detail::made(lkw_text_editor_new(parent.get(), text.c_str())))
    {
    }
    std::string text() const
    {
        std::size_t n = 0;
        char *t = lkw_text_editor_get_text(w_, &n);
        if (!t)
            throw std::bad_alloc();
        std::string s(t, n);
        std::free(t);
        return s;
    }
    void set_text(const std::string &t) { lkw_text_editor_set_text(w_, t.c_str()); }
    std::size_t length() const { return lkw_text_editor_length(w_); }
    void set_wrap(bool w) { lkw_text_editor_set_wrap(w_, w); }
    void set_editable(bool e) { lkw_text_editor_set_editable(w_, e); }
    bool insert(const std::string &t) { return lkw_text_editor_insert(w_, t.c_str()); }
    void select(std::size_t start, std::size_t end)
    {
        lkw_text_editor_select(w_, start, end);
    }
    void selection(std::size_t &start, std::size_t &end) const
    {
        lkw_text_editor_selection(w_, &start, &end);
    }
    std::size_t caret() const { return lkw_text_editor_caret(w_); }
    bool undo() { return lkw_text_editor_undo(w_); }
    bool redo() { return lkw_text_editor_redo(w_); }
    bool cut() { return lkw_text_editor_cut(w_); }
    bool copy() { return lkw_text_editor_copy(w_); }
    bool paste() { return lkw_text_editor_paste(w_); }
    int32_t line_count() const { return lkw_text_editor_line_count(w_); }
    void caret_position(int32_t &line, int32_t &column) const
    {
        lkw_text_editor_caret_position(w_, &line, &column);
    }
    void set_on_change(std::function<void()> fn)
    {
        lkw_text_editor_on_change(w_, detail::call0,
                                  detail::keep(w_, std::move(fn)));
    }
};

// ---- Windows ---------------------------------------------------------------

class app;

// A non-owning handle to a window. Callbacks set on it are kept with its
// root widget.
class window {
public:
    window() : w_(nullptr) {}
    explicit window(lkw_window *w) : w_(w) {}
    // parent: nullptr, or the window this is a dialog of.
    window(app &a, const std::string &title, int32_t w = 0, int32_t h = 0,
           const window *parent = nullptr);

    lkw_window *get() const { return w_; }
    explicit operator bool() const { return w_ != nullptr; }

    // The root container: put the content in it.
    container root() const { return container(lkw_window_root(w_)); }
    void destroy()
    {
        lkw_window_destroy(w_);
        w_ = nullptr;
    }
    lk_window *lk() const { return lkw_window_lk(w_); }
    size client_size() const { return lkw_window_size(w_); }
    widget focus() const { return widget(lkw_window_focus(w_)); }
    void set_resizable(bool r) { lkw_window_set_resizable(w_, r); }
    void set_modal(bool m) { lkw_window_set_modal(w_, m); }
    void set_limits(int32_t max_w, int32_t max_h, int32_t step_w = 0,
                    int32_t step_h = 0)
    {
        lkw_window_set_limits(w_, max_w, max_h, step_w, step_h);
    }
    void set_default(const widget &b) { lkw_window_set_default(w_, b.get()); }
    void set_cancel(const widget &b) { lkw_window_set_cancel(w_, b.get()); }
    int set_menus(const lk::menus &m) { return lkw_window_set_menus(w_, m.get()); }
    int popup_menu(int menu, int32_t x, int32_t y)
    {
        return lkw_window_popup_menu(w_, menu, x, y);
    }
    int set_title(const std::string &t) { return lkw_window_set_title(w_, t.c_str()); }
    int set_clipboard(const std::string &t)
    {
        return lkw_clipboard_set(w_, t.c_str());
    }
    std::string clipboard() const
    {
        char *t = lkw_clipboard_get(w_);
        std::string s = t ? t : "";
        free(t);
        return s;
    }
    std::string title() const { return lkw_window_title(w_); }

    // The close button; without one the window is destroyed.
    void on_close(std::function<void()> fn)
    {
        auto *p = detail::keep(lkw_window_root(w_), std::move(fn));
        lkw_window_on_close(
            w_,
            [](lkw_window *, void *ud) {
                auto &f = *static_cast<std::function<void()> *>(ud);
                if (f)
                    f();
            },
            p);
    }
    // Menu items chosen, by id.
    void on_menu(std::function<void(uint32_t)> fn)
    {
        auto *p = detail::keep(lkw_window_root(w_), std::move(fn));
        lkw_window_on_menu(
            w_,
            [](lkw_window *, uint32_t id, void *ud) {
                auto &f = *static_cast<std::function<void(uint32_t)> *>(ud);
                if (f)
                    f(id);
            },
            p);
    }

    // Offline use (tests).
    void dispatch(const lk_event &e) { lkw_window_dispatch(w_, &e); }
    const void *render(std::size_t &len) { return lkw_window_render(w_, &len); }
    void resize(int32_t w, int32_t h) { lkw_window_resize(w_, w, h); }

private:
    lkw_window *w_;
};

// ---- The application -------------------------------------------------------

class app {
public:
    // Connect to the server: display "" means the default.
    explicit app(const std::string &display = "",
                 const std::string &name = "")
        : a_(lkw_app_create(display.empty() ? nullptr : display.c_str(),
                            name.empty() ? nullptr : name.c_str())),
          timers_(new timer_map)
    {
        if (!a_)
            throw std::runtime_error("cannot connect to the display server");
    }
    // No server (tests): fonts as for lkw_app_create_offline_fonts.
    static app offline(const std::vector<std::string> &fonts,
                       const std::vector<std::string> &bold = {})
    {
        std::vector<const char *> f, b;
        for (const auto &s : fonts)
            f.push_back(s.c_str());
        for (const auto &s : bold)
            b.push_back(s.c_str());
        lkw_app *a = lkw_app_create_offline_fonts(
            f.data(), static_cast<uint32_t>(f.size()), b.data(),
            static_cast<uint32_t>(b.size()));
        if (!a)
            throw std::runtime_error("cannot create offline app");
        return app(a);
    }
    // No server, several sizes: as lkw_app_create_offline_sizes.
    static app offline_sizes(const std::vector<lk_offline_size> &sizes,
                             uint32_t default_px)
    {
        lkw_app *a = lkw_app_create_offline_sizes(
            sizes.data(), static_cast<uint32_t>(sizes.size()), default_px);
        if (!a)
            throw std::runtime_error("cannot create offline app");
        return app(a);
    }
    // Take over an app created with the C API.
    explicit app(lkw_app *a) : a_(a), timers_(new timer_map)
    {
        if (!a_)
            throw std::runtime_error("no app");
    }
    ~app() { lkw_app_destroy(a_); }
    app(const app &) = delete;
    app &operator=(const app &) = delete;
    app(app &&o) noexcept : a_(o.a_), timers_(std::move(o.timers_))
    {
        o.a_ = nullptr;
    }
    app &operator=(app &&o) noexcept
    {
        if (this != &o) {
            lkw_app_destroy(a_);
            a_ = o.a_;
            o.a_ = nullptr;
            timers_ = std::move(o.timers_);
        }
        return *this;
    }

    lkw_app *get() const { return a_; }
    lk_display *display() const { return lkw_app_display(a_); }
    int run() { return lkw_app_run(a_); }
    int step(int timeout_ms = -1) { return lkw_app_step(a_, timeout_ms); }
    void quit() { lkw_app_quit(a_); }
    void advance(uint32_t ms) { lkw_app_advance(a_, ms); }
    // Font size of widgets that set none (0: the server's default).
    void set_font_size(uint32_t px) { lkw_app_set_font_size(a_, px); }
    uint32_t font_size() const { return lkw_app_font_size(a_); }
    // The sizes the server offers, smallest first.
    std::vector<uint32_t> font_sizes() const
    {
        uint32_t px[32];
        int n = lk_font_sizes(lkw_app_display(a_), px, 32);
        return std::vector<uint32_t>(px, px + (n > 0 ? n : 0));
    }

    // fn after ms milliseconds, then every ms if repeat. Returns 0 on
    // failure.
    lkw_timer add_timer(uint32_t ms, bool repeat, std::function<void()> fn)
    {
        std::shared_ptr<timer_rec> r(new timer_rec);
        r->map = timers_.get();
        r->repeat = repeat;
        r->fn = std::move(fn);
        lkw_timer t = lkw_timer_add(a_, ms, repeat, fire, r.get());
        if (t) {
            r->id = t;
            (*timers_)[t] = r;
        }
        return t;
    }
    void remove_timer(lkw_timer t)
    {
        lkw_timer_remove(a_, t);
        timers_->erase(t);
    }

private:
    struct timer_rec;
    typedef std::map<lkw_timer, std::shared_ptr<timer_rec>> timer_map;
    struct timer_rec {
        timer_map *map;
        lkw_timer id;
        bool repeat;
        std::function<void()> fn;
    };
    static void fire(void *ud) noexcept
    {
        auto *r = static_cast<timer_rec *>(ud);
        auto it = r->map->find(r->id);
        if (it == r->map->end())
            return;
        std::shared_ptr<timer_rec> hold = it->second; // fn may remove it
        if (!r->repeat)
            r->map->erase(it);
        if (hold->fn)
            hold->fn();
    }

    lkw_app *a_;
    std::unique_ptr<timer_map> timers_;
};

inline window::window(app &a, const std::string &title, int32_t w, int32_t h,
                      const window *parent)
    : w_(lkw_window_create(a.get(), title.c_str(), w, h,
                           parent ? parent->get() : nullptr))
{
    if (!w_)
        throw std::runtime_error("cannot create window");
}

// ---- Dialogs ---------------------------------------------------------------

// A message box (see lkw_message_box); fn gets the button, LKW_MSG_*.
inline window message_box(const window &parent, lkw_msg_kind kind,
                          const std::string &title, const std::string &text,
                          uint32_t buttons = LKW_MSG_OK,
                          std::function<void(uint32_t)> fn = nullptr)
{
    auto *p = new std::function<void(uint32_t)>(std::move(fn));
    lkw_window *box = lkw_message_box(
        parent.get(), kind, title.c_str(), text.c_str(), buttons,
        [](lkw_window *, uint32_t b, void *ud) {
            auto &f = *static_cast<std::function<void(uint32_t)> *>(ud);
            if (f)
                f(b);
        },
        p);
    if (!box) {
        delete p;
        throw std::runtime_error("cannot create message box");
    }
    detail::keep(lkw_window_root(box),
                 std::unique_ptr<std::function<void(uint32_t)>>(p));
    return window(box);
}

inline widget message_box_button(const window &box, uint32_t button)
{
    return widget(lkw_message_box_button(box.get(), button));
}

// A file selection box (see lkw_file_box): fn(true, path) when a file
// is chosen, fn(false, "") when cancelled. filter "": the current
// directory.
inline window file_box(const window &parent, const std::string &title,
                       const std::string &filter,
                       std::function<void(bool, const std::string &)> fn)
{
    typedef std::function<void(bool, const std::string &)> F;
    auto *p = new F(std::move(fn));
    lkw_window *box = lkw_file_box(
        parent.get(), title.c_str(), filter.empty() ? nullptr : filter.c_str(),
        [](lkw_window *, const char *path, void *ud) {
            auto &f = *static_cast<F *>(ud);
            if (f)
                f(path != nullptr, path ? path : "");
        },
        p);
    if (!box) {
        delete p;
        throw std::runtime_error("cannot create file box");
    }
    detail::keep(lkw_window_root(box), std::unique_ptr<F>(p));
    return window(box);
}

inline widget file_box_get(const window &box, lkw_file_box_part part)
{
    return widget(lkw_file_box_get(box.get(), part));
}

} // namespace lkw

#endif // UKIYOE_LKW_HPP
