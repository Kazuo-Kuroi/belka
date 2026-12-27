// SPDX-License-Identifier: MIT
//
// lk.hpp - C++11 binding: thin, header-only RAII wrappers over lk.h and
// lk_display.h.
//
// Objects are movable, not copyable. Constructors that talk to the server
// throw std::runtime_error (or std::bad_alloc) on failure; other calls
// return the C API's LK_* codes. A display must outlive the windows and
// bitmaps made from it.
#ifndef UKIYOE_LK_HPP
#define UKIYOE_LK_HPP

#include <cstddef>
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "ukiyoe/lk.h"
#include "ukiyoe/lk_display.h"

namespace lk {

using color  = lk_color;
using handle = lk_handle;
using point  = lk_point;

inline constexpr color rgb(unsigned r, unsigned g, unsigned b)
{
    return ((r & 0xFFu) << 16) | ((g & 0xFFu) << 8) | (b & 0xFFu);
}

class display_list {
public:
    display_list() : ctx_(lk_ctx_create())
    {
        if (!ctx_)
            throw std::bad_alloc();
    }
    ~display_list() { lk_ctx_destroy(ctx_); }

    display_list(const display_list &) = delete;
    display_list &operator=(const display_list &) = delete;
    display_list(display_list &&o) noexcept : ctx_(o.ctx_) { o.ctx_ = nullptr; }
    display_list &operator=(display_list &&o) noexcept
    {
        if (this != &o) {
            lk_ctx_destroy(ctx_);
            ctx_ = o.ctx_;
            o.ctx_ = nullptr;
        }
        return *this;
    }

    void reset() { lk_ctx_reset(ctx_); }
    int error() const { return lk_ctx_error(ctx_); }

    // Finished list bytes; nullptr if the list is in an error state.
    const void *data(std::size_t *len) { return lk_ctx_data(ctx_, len); }

    int clear(color c) { return lk_clear(ctx_, c); }
    int pixel(int32_t x, int32_t y, color c) { return lk_pixel(ctx_, x, y, c); }
    int line(int32_t x0, int32_t y0, int32_t x1, int32_t y1, color c)
    {
        return lk_line(ctx_, x0, y0, x1, y1, c);
    }
    int rect(int32_t x, int32_t y, int32_t w, int32_t h, color c)
    {
        return lk_rect(ctx_, x, y, w, h, c);
    }
    int fill_rect(int32_t x, int32_t y, int32_t w, int32_t h, color c)
    {
        return lk_fill_rect(ctx_, x, y, w, h, c);
    }
    int ellipse(int32_t x, int32_t y, int32_t w, int32_t h, color c)
    {
        return lk_ellipse(ctx_, x, y, w, h, c);
    }
    int fill_ellipse(int32_t x, int32_t y, int32_t w, int32_t h, color c)
    {
        return lk_fill_ellipse(ctx_, x, y, w, h, c);
    }
    int polygon(const std::vector<point> &pts, color c)
    {
        return lk_polygon(ctx_, pts.data(), static_cast<uint32_t>(pts.size()), c);
    }
    int fill_polygon(const std::vector<point> &pts, color c)
    {
        return lk_fill_polygon(ctx_, pts.data(),
                               static_cast<uint32_t>(pts.size()), c);
    }
    int bitmap(handle h, int32_t x, int32_t y) { return lk_bitmap(ctx_, h, x, y); }
    int text(int32_t x, int32_t y, color c, const std::string &utf8)
    {
        return lk_text(ctx_, x, y, c, utf8.data(), utf8.size());
    }
    int clip(int32_t x, int32_t y, int32_t w, int32_t h)
    {
        return lk_clip(ctx_, x, y, w, h);
    }
    int unclip() { return lk_unclip(ctx_); }
    int font(uint32_t face) { return lk_font(ctx_, face); }
    int fill_rect_gradient(int32_t x, int32_t y, int32_t w, int32_t h,
                           color top, color bottom)
    {
        return lk_fill_rect_gradient(ctx_, x, y, w, h, top, bottom);
    }

    lk_ctx *get() { return ctx_; }

private:
    lk_ctx *ctx_;
};

// ---- Display, windows, menus, bitmaps -------------------------------------

using event = lk_event;

class window;

class display {
public:
    // Connect: name as for lk_connect (nullptr: $UKIYOE_DISPLAY or default).
    explicit display(const char *name = nullptr, const char *app_name = "")
        : d_(lk_connect(name, app_name))
    {
        if (!d_)
            throw std::runtime_error("cannot connect to the Ukiyo-e server");
    }
    ~display() { lk_disconnect(d_); }

    display(const display &) = delete;
    display &operator=(const display &) = delete;
    display(display &&o) noexcept : d_(o.d_) { o.d_ = nullptr; }
    display &operator=(display &&o) noexcept
    {
        if (this != &o) {
            lk_disconnect(d_);
            d_ = o.d_;
            o.d_ = nullptr;
        }
        return *this;
    }

    // 1 with ev filled, 0 on timeout, or a negative LK_* error.
    int next_event(event &ev, int timeout_ms = -1)
    {
        return lk_next_event(d_, &ev, timeout_ms);
    }
    int flush() { return lk_flush(d_); }
    int fd() const { return lk_display_fd(d_); }
    int32_t screen_width() const
    {
        int32_t w, h;
        lk_screen_size(d_, &w, &h);
        return w;
    }
    int32_t screen_height() const
    {
        int32_t w, h;
        lk_screen_size(d_, &w, &h);
        return h;
    }
    int line_height() const { return lk_line_height(d_); }
    int32_t text_width(const std::string &utf8)
    {
        return lk_text_width(d_, utf8.data(), utf8.size());
    }
    int32_t text_width(uint32_t face, const std::string &utf8)
    {
        return lk_text_width_face(d_, face, utf8.data(), utf8.size());
    }

    lk_display *get() { return d_; }

private:
    lk_display *d_;
};

class menus {
public:
    menus() : m_(lk_menus_create())
    {
        if (!m_)
            throw std::bad_alloc();
    }
    ~menus() { lk_menus_destroy(m_); }
    menus(const menus &) = delete;
    menus &operator=(const menus &) = delete;
    menus(menus &&o) noexcept : m_(o.m_) { o.m_ = nullptr; }
    menus &operator=(menus &&o) noexcept
    {
        if (this != &o) {
            lk_menus_destroy(m_);
            m_ = o.m_;
            o.m_ = nullptr;
        }
        return *this;
    }

    // Index of a new menu (the menu bar is 0), or a negative error.
    int add_menu() { return lk_menus_add_menu(m_); }
    int add_item(int menu, uint32_t id, const std::string &label,
                 uint32_t flags = 0, int submenu = -1, uint32_t key = 0,
                 uint32_t mods = 0)
    {
        return lk_menus_add_item(m_, menu, id, label.c_str(), flags, submenu,
                                 key, mods);
    }
    int add_separator(int menu) { return lk_menus_add_separator(m_, menu); }
    void set_flags(uint32_t id, uint32_t flags, uint32_t mask)
    {
        lk_menus_set_flags(m_, id, flags, mask);
    }
    uint32_t flags(uint32_t id) const { return lk_menus_flags(m_, id); }

    const lk_menus *get() const { return m_; }

private:
    lk_menus *m_;
};

class window {
public:
    window(display &d, int32_t width, int32_t height, const std::string &title,
           window *parent = nullptr)
        : w_(lk_window_create(d.get(), width, height, title.c_str(),
                              parent ? parent->w_ : nullptr))
    {
        if (!w_)
            throw std::runtime_error("cannot create window");
    }
    ~window() { lk_window_destroy(w_); }
    window(const window &) = delete;
    window &operator=(const window &) = delete;
    window(window &&o) noexcept : w_(o.w_) { o.w_ = nullptr; }
    window &operator=(window &&o) noexcept
    {
        if (this != &o) {
            lk_window_destroy(w_);
            w_ = o.w_;
            o.w_ = nullptr;
        }
        return *this;
    }

    // True if the event is for this window.
    bool is(const event &ev) const { return ev.window == w_; }

    int submit(display_list &dl, uint32_t flags = 0)
    {
        return lk_window_submit(w_, dl.get(), flags);
    }
    int set_title(const std::string &t) { return lk_window_set_title(w_, t.c_str()); }
    int32_t width() const
    {
        int32_t w, h;
        lk_window_size(w_, &w, &h);
        return w;
    }
    int32_t height() const
    {
        int32_t w, h;
        lk_window_size(w_, &w, &h);
        return h;
    }
    int set_menus(const menus &m) { return lk_window_set_menus(w_, m.get()); }
    int clear_menus() { return lk_window_set_menus(w_, nullptr); }
    int popup_menu(int menu, int32_t x, int32_t y)
    {
        return lk_window_popup_menu(w_, menu, x, y);
    }
    int set_text_input(bool on, int32_t x = 0, int32_t y = 0, int32_t w = 0,
                       int32_t h = 0)
    {
        return lk_window_set_text_input(w_, on ? 1 : 0, x, y, w, h);
    }
    int set_size_hints(int32_t min_w, int32_t min_h, int32_t max_w = 0,
                       int32_t max_h = 0, int32_t inc_w = 0, int32_t inc_h = 0)
    {
        return lk_window_set_size_hints(w_, min_w, min_h, max_w, max_h, inc_w,
                                        inc_h);
    }
    int set_modal(bool modal) { return lk_window_set_modal(w_, modal ? 1 : 0); }
    int set_tooltips(const std::vector<lk_tooltip> &tips)
    {
        return lk_window_set_tooltips(w_, tips.data(),
                                      static_cast<uint32_t>(tips.size()));
    }
    int clipboard_set(const std::string &utf8)
    {
        return lk_clipboard_set(w_, utf8.data(), utf8.size());
    }
    // LK_OK with text filled, or an error (LK_EREFUSED if not focused).
    int clipboard_get(std::string &text)
    {
        char *t = nullptr;
        size_t n = 0;
        int rc = lk_clipboard_get(w_, &t, &n);
        if (rc == LK_OK)
            text.assign(t, n);
        std::free(t);
        return rc;
    }

    lk_window *get() { return w_; }

private:
    lk_window *w_;
};

class bitmap {
public:
    // Upload width x height XRGB pixels (stride in pixels, 0 = width) and
    // an optional mask (see lk_bitmap_create).
    bitmap(display &d, int32_t width, int32_t height, const uint32_t *pixels,
           int32_t stride = 0, const uint8_t *mask = nullptr)
        : d_(d.get()), h_(0)
    {
        if (lk_bitmap_create(d_, width, height, pixels, stride, mask, &h_) !=
            LK_OK)
            throw std::runtime_error("cannot create bitmap");
    }
    ~bitmap()
    {
        if (h_)
            lk_bitmap_destroy(d_, h_);
    }
    bitmap(const bitmap &) = delete;
    bitmap &operator=(const bitmap &) = delete;
    bitmap(bitmap &&o) noexcept : d_(o.d_), h_(o.h_) { o.h_ = 0; }
    bitmap &operator=(bitmap &&o) noexcept
    {
        if (this != &o) {
            if (h_)
                lk_bitmap_destroy(d_, h_);
            d_ = o.d_;
            h_ = o.h_;
            o.h_ = 0;
        }
        return *this;
    }

    handle get() const { return h_; }

private:
    lk_display *d_;
    handle      h_;
};

} // namespace lk

#endif // UKIYOE_LK_HPP
