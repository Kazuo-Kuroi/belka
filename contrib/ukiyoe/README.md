# Ukiyo-e

A minimalist stacking display server, windowing system and toolkit in the
spirit of IRIX 4Dwm and Motif. See [ARCHITECTURE_PLAN.md](ARCHITECTURE_PLAN.md).

Ukiyo-e's code is MIT licensed. The bundled fonts, compiled from GNU Unifont
and prerendered from Noto Sans, are distributed under the SIL Open Font
License 1.1; see [third_party/README.md](third_party/README.md).

## Building

Requires a C11 compiler, a C++11 compiler (for the C++ bindings and the
gallery) and CMake 3.16 or later.

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

`cmake --install build --prefix ~/.local` installs the programs, the
default `chestrc` and `filetypes`, the fonts, the libraries and the
headers; [docs/DESKTOP.md](docs/DESKTOP.md#installed-files) lists them.

Options:

- `-DUKIYOE_SANITIZE=ON`: build with AddressSanitizer and UBSan. With
  GCC this needs `libasan`/`libubsan`; clang brings its own runtime:
  `CC=clang CXX=clang++ cmake -S . -B build-asan -DUKIYOE_SANITIZE=ON`.
- `-DUKIYOE_WERROR=ON`: treat warnings as errors.
- `-DUKIYOE_BELKA=AUTO|ON|OFF`: build the Belka backend. `AUTO` builds it
  when Belka's libdisplay (`display.h`) and `<sys/input.h>` are found.
- `-DUKIYOE_UKDM=AUTO|ON|OFF`: build `ukdm`, the display manager on
  Belka. `AUTO` builds it when Belka's libdisplay (`display.h`),
  `<sys/input.h>` and `crypt` are found.

## Running

On an existing desktop (X11 or Wayland) with SDL2 installed, the server
opens a window holding the Ukiyo-e desktop (the nested backend):

```sh
./build/ukiyoe --size 1024x768          # add --scale 2 on a large screen
./build/ukiyoe-demo                     # in another terminal
```

`ukiyoe-demo` opens a Sketch window (draw with the mouse, pick pens from
the toolbar or the right-button menu) and a Notes window (a text editor
that opens and saves files). Move windows by the title bar, resize from the
edges, use the buttons in the title bar, and switch or restore windows from
the taskbar. `ukiyoe-gallery` shows every widget, all usable from the
keyboard alone. `ukiyoe-hello --animate` is a small client that draws for
itself without the widget library.

On the Linux console (a text VT, no desktop running) it drives the display
directly through KMS:

```sh
./build/ukiyoe --probe                 # what it would use; changes nothing
./build/ukiyoe & sleep 1; ./build/ukiyoe-demo &
```

Ctrl+Alt+Backspace quits; Ctrl+Alt+F1..F12 switch VTs. Keyboard layout:
`--kb-layout de` (or `$XKB_DEFAULT_LAYOUT`). This needs a logind seat
(a local login) or the `video` and `input` groups.

On Belka it drives the display through Belka's display driver (`skld
-S`), with libdisplay: in a session `ukdm` started, on the connection
it was handed (`$DSP_FD`); as root, on the driver's socket
(`$DSP_SOCKET`, else `/var/run/display`). The desktop takes the
display's preferred mode. Keys come from Belka's evdev devices with a
built-in US layout; Ctrl+Alt+Backspace quits.

`--backend headless` runs with no display at all.
`--exec COMMAND` (repeatable) starts a program once the server is
listening, through `/bin/sh -c` with `UKIYOE_DISPLAY` set.
The toolchest at the top-left starts programs (Files, the Trash, the
demos) and logs out; Alt+F1 opens it from the keyboard. The server puts
its own folder first on `PATH`, so a build that is not installed finds
its programs by name. Its menus come from `~/.config/ukiyoe/chestrc`, an IRIX-like
file (the default is [`data/chestrc`](data/chestrc)); `--chestrc PATH`
chooses another, and `ukiyoe --check-chestrc PATH` reports its errors.
`ukiyoe-files [FOLDER...]` is the file manager: a window per folder,
shown as icons or as a list (View), with Back, Up and a path field
(`~` is the home folder); double-click or Return opens a folder in
the window and a file with its type's command. It notices changes
every two seconds. Edit has Cut, Copy and Paste (as `file://` lines
on the clipboard), Duplicate, Rename (F2), Move to Trash (Delete) and
Delete Permanently; `ukiyoe-files --trash` (or Go > Trash) opens the
freedesktop Trash to restore or empty it.
`ukiyoe-open FILE...` opens files by their type, as the file manager
does. Types come from `~/.config/ukiyoe/filetypes`, then the default
[`data/filetypes`](data/filetypes). `ukiyoe-open --type FILE` prints a
file's type, and `--check PATH` reports a filetypes file's errors.
`ukiyoe-demo FILE` opens a text file in Notes.
[docs/DESKTOP.md](docs/DESKTOP.md) is the guide to using the desktop,
with the `chestrc` and `filetypes` references.
`--dump FILE` writes the last rendered desktop as a PPM image on exit.
The server listens on `$XDG_RUNTIME_DIR/ukiyoe-0` (without
`XDG_RUNTIME_DIR`, in `/tmp/ukiyoe-UID`, a folder of the user's own,
mode 0700, that the server makes). Clients connect with
`lk_connect()` from [`lk_display.h`](include/ukiyoe/lk_display.h); see
[`examples/hello.c`](examples/hello.c). Most applications use the widget
library instead: see [docs/WIDGETS.md](docs/WIDGETS.md),
[`examples/demo.c`](examples/demo.c) (C) and
[`examples/gallery.cpp`](examples/gallery.cpp) (C++).

Text is drawn from bitmap fonts at 11, 13, 16 and 20 px: Noto Sans,
Noto Sans CJK, then GNU Unifont for the rest of Unicode. The Noto strikes
are kept prerendered in `fonts/`, so FreeType is not needed to build.
With FreeType's development package installed,
`cmake --build build --target ukiyoe_regenerate_strikes` (Noto Sans) and
`ukiyoe_regenerate_cjk_strikes` (Noto Sans CJK, downloaded and checked)
render them again; see [fonts/README.md](fonts/README.md).

Building the nested backend needs the SDL2 development package
(`SDL2-devel` / `libsdl2-dev`); `-DUKIYOE_SDL=OFF` builds without it.

## Releases and the HTML documentation

`tools/release.sh` makes a release from the committed tree:
`dist/ukiyoe-VERSION.tar.xz` (the version is `project()`'s in
`CMakeLists.txt`), its SHA-256 checksum, and `dist/site/`, the web pages
with the tarball beside them. The tarball carries the guides as HTML in
`docs/html`, which `cmake --install` puts in `share/doc/ukiyoe/html`.
`tools/release.sh --test` also builds the tarball and runs its tests.
It needs git, GNU tar, xz and Python 3; building from the tarball needs
none of them.

`tools/site/mkdocs.py OUTDIR` builds the HTML pages alone, from
`docs/site/` (the project page, the stylesheet and the pictures) and the
Markdown guides. `tools/site/screenshots.sh` remakes the pictures from a
built tree, with a headless server.

## Layout

| Path | Contents |
|---|---|
| `include/ukiyoe/lk.h` | Public C API: the `lk_` display list builder |
| `include/ukiyoe/lk_display.h` | Public C API: connecting, windows, events |
| `include/ukiyoe/lk.hpp` | C++11 header-only binding |
| `include/ukiyoe/lkw.h`, `lkw.hpp` | The widget library's C API and its C++11 binding |
| `src/common/` | Wire formats, protocol framing, transport, fonts and text layout, starting programs |
| `src/client/` | `libukiyoe`, the library applications link |
| `src/widgets/` | `libukiyoe-widgets`: the widget tree, layout, widgets and dialogs |
| `src/server/` | Event loop, windows, validator, rasterizer, text drawing, backends |
| `src/desktop/` | The desktop's shared parts (file types, icons, file operations and the Trash), `ukiyoe-files` and `ukiyoe-open` |
| `tools/` | Build-time tools: `ukfontc` (BDF or Unifont `.hex` to `.ukf`), `ukunigen` (Unicode tables), `ukttfc` (outline font to bitmap strike, optional); `release.sh`; `site/`, which builds the HTML documentation |
| `third_party/` | Vendored Unifont (all planes), Noto Sans and Unicode data, and Noto Sans CJK's licence, with provenance |
| `fonts/` | The Noto Sans and Noto Sans CJK strikes prerendered by `ukttfc`, compiled at build time; [the fonts README](fonts/README.md) describes every face |
| `examples/` | `hello` (raw `lk_`), `demo` (widgets, C), `gallery` (widgets, C++) |
| `docs/` | [Using the desktop](docs/DESKTOP.md) and [the widget library guide](docs/WIDGETS.md); `site/`, the project page, stylesheet and pictures of the HTML documentation |
| `tests/` | Unit, golden-image, fuzz and install tests; `tests/fonts/` holds a tiny test font |

## Golden images

`tests/golden/*.ppm` are reference renders. After an intended rasterizer
change, regenerate them and inspect the result before committing:

```sh
cd build/tests && UKIYOE_UPDATE_GOLDEN=1 ./test_raster
```
