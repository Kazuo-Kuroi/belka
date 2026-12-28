# Architectural Plan for Ukiyo-e

Ukiyo-e, aka ukiyoe, is a concept for, what GNU/Linux would term, a combination of:

- A Display Server, e.g. an application that handles window boundaries, mouse/keyboard focus and policy
- A Windowing System, e.g. an application that draws and manages windows
- A Toolkit, e.g. the primitives and bits to build it.

Written in C11, with C11 and C++11 bindings. Licensed under the MIT license. Targets Linux first, then other Unix-like OSes.

# What Ukiyo-e is NOT

Ukiyo-e is not a Wayland compositor, an X11 window manager, a directfb primitive or a reimplementation of NeWS.

Ukiyo-e is not network transparent and has no concept of that.

Ukiyo-e is not concerned with modern graphical paradigms, accessibility or UI/UX standards.

# What Ukiyo-e's conceptual design is

A minimalist windowing and display system inspired by Motif, OpenLOOK, IRIX 4Dwm and other old X11 window managers and toolkits.

It is a stacking window system exclusively, with zero tiling. Windows are drawn in Z order from back to front. The root window (the background image and the shell's taskbar) is Z position 0, and then it is incremented from there.

Ukiyo-e retains only the state necessary for window management, input delivery, resource ownership and deterministic replay of application drawing commands.

The desktop is reconstructed in its entirety on every dirty frame, in ascending Z order. Ukiyo-e does not retain per-window rasterized contents, maintain damage regions, perform occlusion culling, construct a graphical scene graph or composite independently rendered window surfaces.

**The finished desktop image is the only buffered image.** There is no per-window buffer of any kind, and windows are never held as finished textures (the Wayland model is explicitly out of scope).

# Process model

Ukiyo-e is a client/server system:

- **`ukiyoe`**, the server: one process, single threaded event loop. It contains the display server, the windowing system, the rasterizer, and the desktop shell.
- **`libukiyoe`**, the client library: applications link it and talk to the server over IPC. It contains the protocol, the `lk_` display list builder and the client-side widgets.

The desktop shell runs inside the server process and is the only privileged component.

# Technical Details: The Server

The server handles mouse and keyboard focus, keeps track of the X, Y and Z positions of the windows, and handles events.

The server owns all rasterization. Applications describe graphical contents but do not directly render into display memory.

The effective clipping region is always the intersection of the application's requested rectangle and the window's client area. No clipping stacks, arbitrary shapes, masks or region algebra are necessary.

## IPC transport

The transport is abstracted behind one internal interface with two implementations:

- **Unix domain sockets**: the default on every platform.
- **STREAMS**: optional, compiled in only on platforms where it makes sense (e.g. illumos/Solaris), selected at build time.

The protocol is a versioned, length-prefixed binary message format and is identical over both transports.

The transport interface is `src/common/uk_transport.h`, implemented by `uk_transport_unix.c`. CMake option `UKIYOE_TRANSPORT` selects the implementation; only `unix` exists so far.

## Connecting

- **Socket location:** the socket is `$XDG_RUNTIME_DIR/ukiyoe-0` by default. `$UKIYOE_DISPLAY` or `--display` can give another name, or a path if it contains `/`. The socket is created with mode 0700.
- **One server per socket:** the server holds an exclusive lock on `<socket>.lock`, so a second server fails instead of taking over the socket. A socket left behind by a crashed server is detected through the lock and replaced.
- **Same user only:** connections from other users are refused, using `SO_PEERCRED` on Linux and `getpeereid` on BSD and macOS.
- **Server limits** (configurable):
  - 64 clients and 64 windows per client.
  - A client whose unsent events exceed 1 MiB is disconnected.

## Protocol v0

`src/common/uk_proto.h` is the reference.

**Message format:** every message has a 12-byte header: size, opcode, descriptor count, serial.
- Fields are in native byte order.
- Strings are UTF-8 with a length prefix, padded to 4 bytes.
- File descriptors travel with `SCM_RIGHTS` and are queued per connection. Each message says how many of the queued descriptors it takes.

**Requests:**

| Request | Purpose |
|---|---|
| `HELLO` | Version handshake; must come first |
| `CREATE_WINDOW` | Create a window (id chosen by the client, optional parent, requested size, title) |
| `DESTROY_WINDOW` | Destroy a window and its children |
| `SET_TITLE` | Change the title |
| `SUBMIT_LIST` | Replace the window's display list; optionally ask for `FRAME_DONE` |
| `PONG` | Answer a `PING` |
| `SET_MENUS` | Replace the window's menus: menu bar, drop-downs, submenus and pop-ups as one table |
| `POPUP_MENU` | Open one of the window's menus as a pop-up at a client-area point (focused window only) |
| `SET_CLIPBOARD` | Copy UTF-8 text to the clipboard (focused window only) |
| `GET_CLIPBOARD` | Read the clipboard; answered by `CLIPBOARD` |
| `CREATE_BITMAP` | Upload a bitmap, inline or through a sealed `memfd` |
| `DESTROY_BITMAP` | Destroy a bitmap (deferred while a current list draws it) |
| `SET_TEXT_INPUT` | Turn text input on or off for a window and give its caret rectangle |

**Events:**

| Event | Purpose |
|---|---|
| `WELCOME` | Handshake reply: screen size, list limits, line height, font paths |
| `CONFIGURE` | The window's client-area size, after create or a server resize |
| `ERROR` | A request failed |
| `FRAME_DONE` | The latest list with that flag is on screen |
| `PING` | Liveness check |
| `CLOSE_REQUEST` | The user asked to close the window |
| `FOCUS` | Focus gained or lost |
| `POINTER` | Motion, press, release or leave, in client-area coordinates |
| `KEY` | Physical key (USB HID usage), modifiers, pressed or released; to the focused window |
| `TEXT` | Committed UTF-8 text input; to the focused window |
| `STATE` | Minimized / maximized state changed |
| `MENU_SELECT` | A menu item was chosen, or its accelerator pressed |
| `CLIPBOARD` | The clipboard text, or "denied" |
| `PREEDIT` | Text being composed by the input method, with its cursor |

**Error handling:**
- **Protocol violations** disconnect the client: bad framing, an unknown opcode, a request before `HELLO`, leftover payload bytes, descriptors where none are expected, or a different major version.
- **Semantic errors** produce an `ERROR` event and the request has no effect: an unknown or duplicate window id, a bad size, title or parent, a rejected display list, or a window limit.

**Other rules:**
- **Placement and size** are decided by the server. It clamps the requested size to the desktop and cascades new windows.
- **FRAME_DONE** is sent once the frame containing the list has been presented. If a newer submit replaces a pending one, only the newer serial is reported.
- **Unresponsive clients:** the server pings each client every 5 s. A client that hasn't answered by the next ping is marked unresponsive and logged; the close-and-kill prompt comes with decorations. `libukiyoe` answers pings while the application waits for events.

## Display list cost budget

Besides the byte and command limits, every list is checked against a drawing-cost budget when submitted.

- **Cost measure:** each command is charged roughly the pixels it can touch after clipping to the largest possible client area (the screen), plus per-row and per-glyph overheads. TEXT costs 320 per byte.
- **Budget:** 16 screens' worth of pixels by default (`cost_factor`).
- **Effect:** a list cannot make every frame slow, whatever its byte size. A list over budget is rejected with `UK_DL_E_TOO_COSTLY`.

## Shared memory

Large payloads (bitmap resources) may be transferred through shared memory, with the descriptor passed over the transport (`SCM_RIGHTS` on sockets, `I_SENDFD` on STREAMS). The isolation rules are:

1. Shared memory is a **transfer mechanism only**. On upload, the server validates the header and dimensions and then copies the pixels into server-owned memory. Display lists never reference client memory.
2. The server maps client memory read-only and unmaps it once the copy is done.
3. On Linux, uploads must use a sealed `memfd` (`F_SEAL_SHRINK`, `F_SEAL_GROW`, `F_SEAL_WRITE`); unsealed descriptors are rejected. On platforms without sealing, the copy is guarded against `SIGBUS` from a client truncating the object.
4. A client can only reference resources it created. There is no way to read from, or copy out of, another client's resources, windows or the desktop.

## Security

- An application draws only within its own windows' client areas.
- An application receives input only while one of its windows has focus.
- Global key bindings belong to the shell only.
- Only the shell starts programs, and only those named in the user's own `chestrc`; no request lets a client make the server run anything.
- Every display list, resource and message is validated at submission. Invalid submissions are rejected whole, and the previous valid state is kept.

# Technical Details: The Toolkit

The toolkit is two layers:

1. **Server side:** a fixed set of graphics primitives, server-side decorations, server-side menus and server-side text. There is no toolkit selection; GTK, Qt or other toolkits are not planned.
2. **Client side:** a small widget library in `libukiyoe` (button, label, scrollbar, text field, list, check/radio) whose only output is `lk_` display lists. Widgets are never drawn by the server.

In general, the paradigm is that 2D graphics and text should be capable of being done without GPU hardware acceleration.

## Text

Unicode bitmap glyph rendering with limited character composition and pair kerning, rather than a general-purpose text shaping engine.

- Latin, Cyrillic, Greek and CJK left-to-right writing is supported as prerendered bitmaps in a lookup table.
- Fonts are compiled at build time from BDF (or, later, prerendered offline from an outline font whose license allows it) into an internal glyph table format. There is no runtime outline rasterizer.
- A limited composition table handles normalization such as n + ◌̃ = ñ.
- Pair kerning is supported where the font provides it (proportional faces).
- The replacement glyph � is used for unsupported writing systems (anything requiring shaping, RTL or vertical text) and for abusive combining sequences: more than 2 combining marks on one base character renders as �.
- **Initial font: GNU Unifont** (under its OFL 1.1 option), the only face until Milestone 3. It is monospaced (8×16, 16×16 for wide characters), so pair kerning has no effect with it.
- Font lookup is designed as a fallback chain from the start. More faces under favourable licenses, or faces prerendered from TTFs where the license allows, are added ahead of Unifont later, with Unifont remaining the wide-coverage fallback.
- **Since Milestone 3, step 9:** the UI face is **Noto Sans at 13 px**, prerendered from the OFL outline font, kerned, regular and bold, ahead of Unifont (CJK and everything else). Display lists choose the regular or the bold chain with `FONT`.

### Text implementation

- **Sources** are vendored unmodified in `third_party/`: Unifont 18.0.02 BDF plus its combining-offset list (GNU signature checked), and `UnicodeData.txt` from Unicode 18.0.0. Provenance and hashes are in `third_party/README.md`.
- **Build-time tools**, written in C so no scripting language is needed:
  - `ukfontc` compiles BDF (or, since Milestone 4, Unifont's `.hex`) into `.ukf`. This is a little-endian file with a sorted glyph index, a kerning table and 1-bit bitmaps.
  - `ukunigen` generates the combining-mark, format-character and composition tables.
- **The compiled `unifont.ukf` is distributed under the OFL with `OFL-1.1.txt`.** Ukiyo-e's own code stays MIT.
- **Layout is shared code** (`src/common/uk_text.c`), used by both server and client library. Text a client measures is therefore exactly the text the server draws. `lk_text_width()` loads the font files the server lists in `WELCOME` and runs the same layout.
- **Layout rules**, in order:
  1. Controls, format characters (Cf, e.g. ZWJ, BOM) and variation selectors are skipped.
  2. Code points are grouped into clusters, each a base followed by its marks.
  3. A cluster with more than 2 marks, or with any code point outside the supported scripts, becomes �.
  4. Leading marks are composed into the base while a canonical pair composition exists and a font has the result.
  5. Glyphs come from the fallback chain, then the chain's �, then a built-in box.
  6. Kerning applies only between consecutive bases from the same font.
  7. Remaining marks are overlaid and never advance the pen.
- **Supported scripts** are a fixed allow-list of Unicode blocks: Latin, Greek, Cyrillic, CJK, kana, Bopomofo, precomposed Hangul, punctuation and symbols; since Milestone 4, step 6, also Linear B and ancient symbols, Old Italic, Gothic, Deseret, mathematical letters, symbols and emoji (one glyph per code point), and the CJK extensions beyond the BMP. Everything else is �, including Hebrew, Arabic, Indic, Thai and conjoining Jamo.
- **Composition is limited:** two marks compose fully only in canonical order (e + U+0323 + U+0302 → ệ). In any other order the second mark is overlaid.
- **Kerning adjustments** are limited to ±64 px.
- **Prerendered faces (step 9):** `ukttfc` renders an outline font with FreeType's hinted monochrome rasterizer into BDF plus a kerning list, which `ukfontc` compiles as usual. The strikes are kept in `fonts/`, so FreeType is needed only to regenerate them. See step 9 below.
- **Faces:** the server has two fallback chains. Regular is the configured fonts. Bold is the configured bold fonts followed by the whole regular chain, so characters the bold font lacks (CJK) come from the regular fonts. `WELCOME` lists both, and `lk_text_width_face` measures in either.

## Text input

Key events carry both a keysym and UTF-8 text. Keymaps come from `xkbcommon`.

An **input method API** is defined (pre-edit string, commit string, candidate position), so CJK input methods can be added later. No input method is provided.

**Implemented in protocol 0.7:**
- **Client side:** a window that edits text sends `SET_TEXT_INPUT` with its caret rectangle, and sends it again when the caret moves.
  - While that window has the focus, key presses and typed text go to the input method first.
  - The input method may consume them, show composing text (`PREEDIT`: text plus cursor offset, at most 255 bytes; empty means none), and commit finished text as `TEXT`.
  - Windows that never turn text input on get plain `KEY` and `TEXT` events, as before.
- **Server side (`uk_im.h`):** an input method implements `key`, `text`, `activate` and `caret` (in desktop coordinates) and reports through a sink (`commit`, `preedit`). Ukiyo-e ships the pass-through input method; `uk_server_config.im_create` installs another.
- **Routing order:** keyboard Move/Size, open menus, the window manager's own keys (Alt+Space, Alt+F4, F10, Alt+mnemonic, accelerators), then the input method, then the client.
- **Losing text input:** when focus moves, a window turns text input off, or the window goes away, the input method is deactivated and the window's composition is cleared with an empty `PREEDIT`. The input method is told when the window moves, so its caret stays right.
- **Key releases:** a key whose press was used by any of the above doesn't have its release delivered either. Before this, menu and accelerator keys leaked their releases to clients.
- **Long text:** committed text longer than 255 bytes arrives as several `TEXT` events, split between whole characters.
- **Later:** SDL can report the host's own input method composition (`SDL_TEXTEDITING`). Forwarding it as an input method would let the nested backend use the host's CJK input.

## Clipboard

The server mediates a plain-text (UTF-8) clipboard. Richer types and drag-and-drop are deferred.

**Implemented in protocol 0.5:**
- **Storage:** `SET_CLIPBOARD` sends up to 1 MiB of UTF-8 and the server keeps its own copy, so the text survives the application that copied it. `GET_CLIPBOARD` is answered with a `CLIPBOARD` event carrying the request's serial.
- **Focus rule:** only the focused window may set or read the clipboard, so background applications can neither overwrite nor read it.
  - A refused set gets `ERROR` with the new code `DENIED`.
  - A refused get gets a `CLIPBOARD` reply marked denied.
- **Raised limits:** to fit a full clipboard, the largest event is now 1 MiB + 64 bytes, and a client's unsent-event limit is 3 MiB.
- **Client API:** `lk_clipboard_set`, and `lk_clipboard_get`, which blocks and returns a malloc'd copy.
- **Ordering caveat:** requests on different connections have no order relative to each other. A copy in one application followed immediately by a focus change caused by another can be refused. The tests synchronize explicitly for this reason.

# Technical Details: The Windowing System

The windowing system draws using the toolkit's primitives.

Windows are not composited. They are immediate mode. In order to retain the last set of commands, each window has a dedicated replaceable display list. There's no incremental updating: sending the server an update overwrites the display list.

The principles are atomic replacement, latest-valid-list-wins semantics, and retaining the previous visible desktop when a frame misses its presentation deadline.

The Z order determines priority. Z order is incremented from 0, with 0 being the root window, and is redrawn as overdraw.

Windows can have a single level of optional parent-child relationship. Parent and children are raised together and treated as a shared context.

**There is no damage tracking, occlusion culling or other optimization attempted. Ukiyo-e shall retain authoritative window, input, resource and drawing-command state only. Derived rasterization state shall not persist between desktop frames.**

**Window contents are represented by the most recently submitted complete drawing command list. The server retains instructions, not rasterized window contents, and reconstructs the desktop on every rendered frame.**

## Frame production

1. A global dirty flag is set by any state change (list replaced, window moved, focus changed, menu opened, etc.). The cursor is a hardware cursor and moving it does not dirty the frame.
2. On a dirty frame, the server draws the whole desktop into a **render buffer in ordinary system RAM** (XRGB8888), in ascending Z order.
3. The finished image is copied once into the free scanout buffer.
4. The scanout buffers are flipped on the blanking interval.
5. If the frame is not ready by the deadline, nothing is flipped and the previous desktop stays visible.

Rendering into system RAM matters because scanout memory (e.g. KMS dumb buffers) is often uncached or write-combined, so overdraw directly into it is slow.

The vblank/flip event is an ordinary event in the single threaded loop.

## Display list replay

Before replaying a window's list, the server fills that window's client area with the window background color. A list cannot leave pixels from windows below showing through.

# Display Lists

Ukiyo-e display lists are **data**, not a program. Arbitrary jumps, loops, recursion, application shaders and executable drawing instructions are not in scope.

Lists are validated when submitted, not when replayed. A list exceeding the per-list limits (maximum command count and maximum byte size, both server configured) is rejected and the previous list is kept. This bounds the cost of a full-desktop replay.

Proposed commands, built with `lk_` functions:

| Primitive     | Purpose                          |
|---------------|----------------------------------|
| CLEAR         | Fill the client area             |
| PIXEL         | Individual pixel                 |
| LINE          | Straight line                    |
| RECT          | Rectangle outline                |
| FILL_RECT     | Filled rectangle                 |
| ELLIPSE       | Ellipse outline                  |
| FILL_ELLIPSE  | Filled ellipse                   |
| POLYGON       | Polygon outline                  |
| FILL_POLYGON  | Filled polygon                   |
| BITMAP        | Draw bitmap resource             |
| TEXT          | Draw bitmap glyph sequence       |
| CLIP          | Set the one clip rectangle (format version 2) |
| FILL_RECT_VGRADIENT | Vertical gradient fill (format version 2) |
| FONT          | Choose the face for later text (format version 3) |
| FONT_SIZE     | Choose the font size for later text (format version 4) |

**Format version 2** (Milestone 3) adds `CLIP` and `FILL_RECT_VGRADIENT`.
- **`CLIP x y w h`** sets the single clip rectangle: every later command, `CLEAR`, text and bitmaps included, draws only inside it and the client area. A new `CLIP` replaces the old one; there is no stack. `lk_unclip` goes back to the whole client area. This is the "application's requested rectangle" of the clipping rule.
- **`FILL_RECT_VGRADIENT x y w h top bottom`** uses the server's exact integer interpolation. Clipping never changes the color of the rows it shows.
- **Versions:** the builder marks a list version 2 only when it uses one of these, so other lists stay version 1. Version-1 lists are still accepted, and the new commands in a version-1 list are rejected as unknown.
- **Cost:** `CLIP` costs 1, a gradient its visible area.

**Format version 3** (Milestone 3, step 9) adds `FONT face`: later `TEXT` commands use the regular (0) or bold (1) face; any other face is rejected. Like `CLIP`, it is state, not a stack, and every list starts regular. The builder marks a list version 3 only when it uses `FONT`; older lists are unchanged, and `FONT` in a version-1 or -2 list is an unknown command. It costs 1.

**Format version 4** (Milestone 4, step 3) adds `FONT_SIZE px`: later `TEXT` commands use the size named `px`, one the server announces in `WELCOME`, or its default size if `px` is 0.
- Face and size are independent state: `FONT` keeps the size and `FONT_SIZE` keeps the face. Every list starts regular at the default size.
- A size the server does not offer is rejected (`UK_DL_E_FONT_SIZE`), as an unknown face is, so a list never draws at a size its client did not measure.
- The builder marks a list version 4 only when it uses `FONT_SIZE`. Servers accept it from protocol 0.14.
- `FONT_SIZE` costs 1. `TEXT` now costs by the area of its size: 320 per byte at 16 px or less, scaled by (px / 16)² above that. Default-size text is costed at the server's default size.

Proposed command function structure:

```c
lk_fill_rect(ctx, x, y, w, h, color);
```

## Resources

- Bitmaps are XRGB8888 with an optional 1-bit mask (for icons). There is no alpha channel and no blending.
- Resources are owned by the client that created them and are referenced from lists by handle.
- A resource cannot be destroyed while a current list references it; the destroy takes effect when no current list references it.
- When a client disconnects, all its windows, lists and resources are released.

**Implemented in protocol 0.6:**
- **Upload:** `CREATE_BITMAP` takes a client-chosen handle, a size from 1 to 4096 in each direction, the pixels, and an optional mask whose rows are padded to whole bytes.
  - Up to 64 KiB, `lk_bitmap_create` sends the data inline.
  - Above that, it uses a `memfd`. The server requires shrink, grow and write seals and refuses anything less.
  - The server checks the size, maps the memory read-only, copies it into its own memory, and closes the descriptor straight away.
  - Platforms without file seals copy under a SIGBUS guard instead.
- **Destroying:** `DESTROY_BITMAP` follows the rule above. Bitmaps are reference-counted by the `BITMAP` commands in windows' current lists. A destroyed bitmap that is still drawn stays until no list uses it, but new lists can't reference it and its handle isn't free until then.
- **Validation:** a list may only use its own client's live bitmaps. A `BITMAP` command's drawing cost is its visible area.
- **Limits:** 1024 bitmaps and 64 MiB per client. Breaking them gives `LIMIT`. Bad sizes, handles or data, and unsealed or too-small descriptors, give `BAD_VALUE`. A descriptor where none belongs, or none where one is required, ends the connection.

# Coordinates and rendering

Upper left corner is 0,0 on an x,y plane. Positive X is right, positive Y is down. Signed 32-bit integers for coordinates. Application coordinates are relative to the client area, with half-open bounds for rectangles.

No subpixel positioning, antialiasing or DPI scaling planned.

RGB888 semantics for color, with XRGB8888 for the internal framebuffer.

## Rasterization rules

The rasterizer is specified pixel-exactly, so that replay is deterministic and can be tested against golden images:

- **Lines:** Bresenham, both endpoints drawn. Stated as a formula: with major-axis length `d` and minor-axis length `m`, step `i` (0..d) is at `minor = start + sign * floor((2·i·m + d) / (2·d))`, i.e. nearest pixel, ties away from the start point. The formula lets the rasterizer begin at the first step inside the clip box.
- **Rectangles:** half-open bounds; an outline is the 1-pixel border of the filled area. Zero width or height draws nothing.
- **Ellipses:** defined by a bounding rectangle. A pixel is in the filled ellipse when its center lies inside or on the inscribed ellipse; this is evaluated exactly in integers. The outline is the set of filled pixels at either end of their row, or with the pixel above or below outside the fill. (This replaces "midpoint algorithm", which has no single canonical form for even sizes.)
- **Polygon fill:** even-odd rule, sampled at pixel centers, with the top-left rule for centers exactly on an edge. Polygons sharing an edge cover each pixel exactly once.
- **Polygon outline:** closed; lines between consecutive points, last to first.

All of these are clipped analytically, so the work per command is bounded by the clip area, not by the coordinates a client sends.

## Format limits

To keep all rasterizer arithmetic exact in 64-bit integers:

- Coordinates: ±2^24.
- Rectangle width/height: 0..2^24.
- Ellipse width/height: 0..16384.
- Polygon points: 2..4096 (outline), 3..4096 (fill).
- TEXT: up to 4096 bytes of strict UTF-8 per command.
- Colors: `0x00RRGGBB`; a non-zero high byte is rejected.
- Per-list defaults (server configurable): 65536 commands, 4 MiB, and a drawing-cost budget of 16 screens of pixels (see "Display list cost budget").

# Window behavior

Windows use outlines to resize. The outline is drawn as part of each frame, not by XOR. Non-resizable windows are not supported at first. The server specifies minimums and maximums, not applications.

*Amended in Milestone 3:* applications may send **size hints**, which the server treats as advice and clamps. The server keeps the final say.

Windows are not borderless and do not extend past the desktop. Applications cannot reposition themselves.

During a resize, the last valid display list is used, clipped to the new client area, with any unused space filled with black. The application is notified of its new bounds and submits a replacement list.

Focus is click-to-focus by default, with focus-follows-pointer as an option (`--focus pointer`). With focus-follows-pointer, pointing at any part of a window focuses it without raising it. The desktop and taskbar leave the focus where it was ("sloppy" focus). Clicking still raises, and nothing changes focus while a button is held.

Close sends a close request to the application. If it does not respond within a timeout, the server offers to terminate it. Because lists are retained, a hung application's window keeps drawing.

**The "Not Responding" dialog (`uk_dialog.c`):** closing a window whose client has missed a ping opens a server-drawn dialog instead of sending the close request.
- **Look:** it's centered on the window and kept on the desktop. It shows a warning sign, "“Title” is not responding. Wait for it, or terminate it?", and **Terminate** and **Wait** buttons, with Wait as the default.
- **Modal:** while it's up, it takes the pointer and keyboard. Clicks elsewhere do nothing.
- **Keys:** Return, Escape and W choose Wait; T chooses Terminate. Buttons act on release, as in Motif.
- **Auto-close:** it closes by itself if the client answers a ping after all, or goes away.

## Decorations

Decorations are drawn and managed by the server, in a fixed IRIX 4Dwm-like style. The title bar is on top, laid out left to right as:

1. Window menu: a `-` inside a box.
2. Title.
3. Minimize: a small square.
4. Maximize: a large square.
5. Close: an `X`.

Each window has a resize frame with corner handles.

### Implementation (`src/server/uk_decor.c`)

Geometry, hit testing and drawing are pure functions of the window state.

- **Frame:** the border is 6 px. It is drawn as a dark outline, a raised bevel, the face color, and a sunken bevel around the title bar and client area.
- **Corners:** each corner handle reaches 28 px along each edge and is marked by notches.
- **Title bar:** 22 px high, with 19 px bevelled buttons:
  - menu: a raised bar;
  - minimize: a small raised square;
  - maximize: a large raised square;
  - close: an X.
- **Colors:** Indigo Magic-like grays; the focused window's face is light blue-gray.
- **Minimum client size:** 104 × 16. The server enforces it, so the title bar always holds its four buttons.

### Window management

- **Focus and raise:** a click anywhere on a window focuses and raises it. Keys and text go to the focused window. New windows open on top with the focus. When the focused window goes away, focus passes to the topmost remaining window.
- **Stacking groups:** a window is raised with its family: the parent, then its children in their existing order, then the clicked window on top. Child windows open offset from their parent.
- **Moving:** drag the title bar. Moving is opaque, since every frame is a full redraw anyway, and clamped so the frame stays on the desktop.
  - **Children move with their parent** when the user moves the parent, by dragging or keyboard Move; each child is kept on the desktop. A child moved on its own leaves its parent where it is.
  - Placement, maximize and size clamping move windows individually.
- **Resizing:** drag an edge or corner. A 3-pixel black/white/black outline shows the new frame. On release the window is resized and its client gets `CONFIGURE`. Until the client submits a list for the new size, its previous list is drawn at the old size and the new area is black.
- **Title bar buttons:** they act on release over the same button, as in Motif.
  - Maximize toggles between filling the desktop and the previous size. A maximized window can't be moved or resized.
  - Close sends `CLOSE_REQUEST`.
  - Double-clicking the menu button closes the window, as in Motif. The window menu itself comes with server menus in milestone 2.
  - Minimize hides the window's whole family (minimizing a child minimizes its parent) until it is restored from the taskbar.
- **Pointer events:** a press in a client area grabs the pointer for that window until every button is released, so drags outside the window keep reporting. Otherwise motion goes to the client area under the pointer, with `LEAVE` when the pointer moves out.
- **Cursor:** it follows the frame part under it: an arrow, resize arrows for edges and corners, a move cursor while dragging.

### Shading and shadow (Milestone 2, step 1)

- **Gradients:** title bars have a vertical gradient: blue-gray when focused, gray otherwise. Title-bar buttons, taskbar buttons and the taskbar itself have soft gradients that reverse when pressed. Gradients are exact integer interpolation (`uk_raster_vgradient`), a server drawing tool only; there is no display-list command for them.
- **Shadow:** a 5 px stippled drop shadow to the right of and below each frame (not for maximized windows). Every other pixel is set to black in a checkerboard aligned to desktop coordinates (`uk_raster_stipple`), so it doesn't shimmer as a window moves, and what lies underneath shows through without blending. The shadow is not part of the window for clicks.
- **Taskbar drawing order:** the taskbar is drawn after the windows, so their shadows never fall on it.

## Menus

Menus are server-drawn. An application declares its menu bar and menu trees as data (labels, mnemonics, accelerators, separators, enabled/checked state, submenus). The server draws the menu bar inside the window's frame, opens and tracks drop-down menus, and sends the application a single event naming the chosen item. Applications never draw menus or create popup windows.

Pop-up context menus use the same mechanism: the application asks the server to open a declared menu at a client-area position.

### Menu engine (`src/server/uk_menu.c`)

- **Data model:** a menu is a list of items. Each item has an id, a UTF-8 label, the byte offset of its mnemonic letter, optional accelerator text, flags (separator, disabled, check, radio, checked) and an optional submenu. Nesting goes up to 4 levels.
- **Look:**
  - A bevelled panel with the same stippled shadow as windows.
  - The highlighted item gets a raised blue-gray gradient.
  - Mnemonics are underlined and accelerators right-aligned. Disabled text is etched.
  - Check boxes are square; radio marks are SGI-style diamonds. Separators are etched lines, and submenus have an arrow.
- **Placement:** submenus open to the right of their item and flip to the left at the screen edge. Any menu that would run off the bottom moves up.
- **Pointer:**
  - Menus open on the press. You can drag to an item and release, or click to leave the menu open and then click an item.
  - Hovering an item that has a submenu opens it.
  - A press outside every menu closes them and goes no further.
- **Keyboard** (while a menu is open, it has the keyboard):
  - Up and Down move between selectable items, wrapping around.
  - Right opens a submenu; Left closes one level.
  - Return, Space and Enter choose the item.
  - Escape closes one level.
  - A mnemonic letter chooses its item.
  - Keys and text don't reach clients while a menu is open.

### Application menus (protocol 0.4)

- **`SET_MENUS`:** a window's menus travel as one table of up to 64 menus and 1024 items in total.
  - Menu 0 is the menu bar, and each of its titles opens a menu.
  - Each item has an id, a flags word, a mnemonic byte offset, a submenu index, an accelerator (HID key plus modifiers) and a label of at most 256 bytes.
- **Validation:** the whole table is checked before it's accepted. Anything that fails is rejected with `BAD_VALUE`, or `LIMIT` if it's too large:
  - a submenu must have a higher index than the menu containing it, so there can be no cycles;
  - menus nest at most 4 deep;
  - mnemonics must sit on a character boundary;
  - flags and modifiers must be known values;
  - every bar title needs a menu.
- **Accelerator text:** the server formats it ("Ctrl+Shift+N", "F1"), so every application shows accelerators the same way.
- **Resending:** apps update check marks and enabled states by sending the table again. This closes any of that window's menus that are open, because the data they show was replaced.
- **Menu bar:** drawn inside the frame (`UK_DECOR_MENUBAR`, 22 px) between the title bar and the client area.
  - Adding or removing it grows or shrinks the frame and keeps the client area's size. The client area moves down or up by the bar's height. A client is resized (with `CONFIGURE`) only if the taller frame no longer fits.
  - A press on a title opens its menu. Dragging along the bar switches menus, and releasing on the title leaves the menu open. Clicking the open title again closes it.
  - Left and Right move between titles when not on an item that has a submenu.
  - **F10** opens the first title. **Alt+mnemonic** opens that title. While a window's menus are closed, its **accelerators** send `MENU_SELECT` directly. Keys used this way never reach the client; disabled items' accelerators are ignored and the key is delivered.
- **Pop-ups (`POPUP_MENU`):** open at a client-area point, normally in answer to a press. The client gives up the pointer, receiving `LEAVE`.
  - Releasing any button on an item chooses it. A release within 300 ms of opening leaves the pop-up open, so a click posts it.
  - Only the focused window may open one, and not while a menu, drag or keyboard Move/Size is in progress.
- **Client API (`lk_display.h`):** `lk_menus` builds the table. A `&` marks the mnemonic letter and `&&` is a literal `&`. `lk_menus_set_flags`, `lk_window_set_menus` and `lk_window_popup_menu` complete it, and choices arrive as `LK_EVENT_MENU`.

### Window menu

- **Items:** Restore, Move, Size, Minimize, Maximize, Raise, Lower and Close (shown with its Alt+F4 accelerator).
- **Enabled items:** Restore only when the window is maximized; Move, Size and Maximize only when it isn't.
- **Opening and closing:**
  - It opens from the menu button just below the title bar, or with **Alt+Space** for the focused window.
  - Double-clicking the menu button still closes the window.
  - **Alt+F4** closes the focused window.
  - Both shortcuts are kept by the window manager and never reach clients.
- **Lower** sends the window's family to the bottom, and focus passes to the new topmost window.
- **Move and Size from the menu** use the keyboard:
  - Arrow keys move the window, or the right and bottom edges for Size (shown as the resize outline), by 10 px, or by 1 px with Shift.
  - Return or a click applies the change; Escape cancels it.

# The Desktop Shell

The desktop shell owns the root window and engages in privileged commands. It is a reference part of the display system and runs inside the server.

The shell also draws the **toolchest** at the top-left of the root window and starts the programs its menus name (Milestone 5). The shell draws a **taskbar on the root window**. Every top-level window has an entry on it; minimized windows are restored from it. There is no dock and there are no desktop icons for minimized windows. The taskbar's area is excluded from the area windows maximize into.

### Toolchest implementation (`uk_toolchest_*` in `src/server/uk_menu.c`)

- **The panel:** at (8, 8) on the root window, drawn before any window, so windows cover it. It has a "Toolchest" heading and one bevelled button per item of the `ToolChest` menu, stacked. A button with a menu has an arrow; separators are etched lines; disabled buttons are etched. Sizes follow the chrome font, as menus do.
- **The pointer:** a press on a button with a menu opens the menu beside the panel, level with the button, and sliding along the panel switches menus. As with menu bars, click to post a menu or drag and release on an item; a second click on the button closes it. A button that runs something (`f.exec` on the top menu) acts when released over it, like a push button.
- **The keyboard:** **Alt+F1** opens the first button's menu at its first item, whatever has the focus. Left and Right move between the buttons that have menus, as along a menu bar; the rest is the menu engine's.
- **Actions:** `f.exec`/`f.checkexec` start the command (`uk_server_spawn`); `f.restart` reloads the chestrc; `f.quit` asks first. `f.checkexec` items are checked against `$PATH` again whenever a menu opens.
- **New top-level windows** cascade from 16 px right of the panel instead of from the corner. The work area does not exclude the panel.
- **Log Out** is the server's modal dialog, which now takes its text as data and sizes itself from the chrome font: "Log out of Ukiyo-e? Every program will be ended.", with [Cancel] and the default [Log Out]. Return or L logs out, ending the server's loop. Escape or C cancels.
- **`--no-toolchest`** turns it off. The server's configuration has it off by default (`show_toolchest`), as the tests' servers do; the `ukiyoe` program turns it on.

### Taskbar implementation (`src/server/uk_shell.c`)

- **Layout:** a 28 px bar along the bottom of the desktop.
  - One bevelled button per top-level window, in creation order. Child windows have no button of their own.
  - Buttons are at most 180 px wide and narrow down as windows are added. Buttons that don't fit are not shown yet.
  - A clock (`HH:MM`, local time) sits on the right. The server redraws it each minute.
- **Button looks:**
  - The focused window's button is sunken and blue-gray.
  - A minimized window's button is darker and dimmed, with an outlined window glyph instead of a filled one.
- **Clicking a button:**
  - a minimized window is restored, raised and focused;
  - the focused window is minimized;
  - any other window is raised and focused.
- **Overflow:** task buttons shrink down to 64 px. With more windows than fit, as many as fit are shown, followed by a **window list button** (an up arrow).
  - The button opens a menu of every top-level window in creation order: the focused one marked, minimized ones labeled "(minimized)".
  - Choosing one restores it if needed, raises it and focuses it.
  - The menu closes if any window goes away while it's open.
- **Work area:** the desktop minus the bar. Placement, moving, resizing, size limits and maximizing all keep windows inside it.
- **Minimized windows:**
  - They are not drawn and can't be clicked. Focus passes to the topmost visible window.
  - `FRAME_DONE` for a minimized window waits until it is restored, so animating clients pause without doing anything special.
  - Clients are told through the `STATE` event.


# Multiple Monitors

Deferred to after the first release.

To render multiple monitors, a larger logical display is used. If the two monitors are side by side, then the logical display is added horizontally. Ditto for up and down.

Both monitors must use the same resolution and refresh rate for official support.

# Platform backends

Backends sit behind one internal interface (`src/server/uk_backend.h`):
- **Output:** `present()` copies the finished desktop out and flips.
- **Polling:** an optional descriptor to poll, and an optional maximum poll interval for backends that must be polled.
- **Input:** the backend delivers events to a sink that the server installs.

The backends:

1. **Headless:** no output and no input. `present()` copies into a front buffer that tests and `--dump` can read.
2. **Nested (SDL2):** for development, built when SDL2 is found (`UKIYOE_SDL=AUTO|ON|OFF`). The desktop runs in a window on the host desktop.
   - Output uses SDL's window surface, a plain CPU framebuffer, so no GPU or 3D API is involved.
   - `--scale N` gives integer zoom.
   - The host's cursor stands in for the hardware cursor.
   - SDL2 has no descriptor to poll, so input is polled every 4 ms.
   - It is the default when `DISPLAY` or `WAYLAND_DISPLAY` is set.
3. **Linux KMS/DRM** (`uk_backend_kms.c`, built when libdrm, libinput, libudev and xkbcommon are found; `UKIYOE_KMS=AUTO|ON|OFF`). It's the default when there is no host desktop.
   - **Output:** the first GPU with a connected display, in that display's preferred mode; the desktop takes its size.
     - Two dumb buffers: each finished desktop is copied into the one not on screen, followed by a page flip on vertical blank.
     - While a flip is pending, `present()` refuses, so the server's frame retry follows the display.
   - **Cursor:** a 64 × 64 hardware cursor plane with built-in images (`uk_cursor`: arrow, move, four resize arrows).
   - **Input:** libinput on the session's seat.
     - Keys go through `uk_keymap` (xkbcommon) and auto-repeat on a timer (500 ms, then 30/s).
     - Relative and absolute pointers are supported. The pointer position is clamped to the screen.
   - **Built-in keys:** Ctrl+Alt+F1–F12 switch VTs, and **Ctrl+Alt+Backspace quits**.
   - **Session** (`uk_session.c`):
     - Normally systemd-logind over D-Bus (libsystemd): take control of the session, open devices with `TakeDevice`, pause and resume on VT switches, switch VTs with `SwitchTo`.
     - libseat wasn't available on the development system, so logind is used directly.
     - Without a logind seat, devices are opened directly. That needs the `video` and `input` groups, and VT switching isn't available.
   - **Leaving and returning:** when the session goes inactive, flips stop, input is suspended, and keys and compose are reset. On return the mode is set again and the server gets `EXPOSE` for a full redraw. On exit the previous CRTC configuration is restored.
   - **Probe:** `ukiyoe --probe` lists GPUs, connectors and modes without taking over a display.
   - **Multiple monitors:** one output for now.
4. **Other OSes** come later, reusing KMS and libinput where available (e.g. FreeBSD).
5. **Belka**, the author's OS, once its graphics library (libgfx) and basic hardware graphics drivers exist. It is also the likely first target for the STREAMS transport.
   - Belka's display driver (`skld -S`) serves one client over libdisplay: modes, shared buffers presented with damage, a hardware cursor, and an event when a present is shown. `ukdm` (below) logs users in on it and hands the session its connection.

## Input events

Backends produce:
- pointer motion and buttons, in desktop coordinates;
- keys, with modifiers;
- committed text (UTF-8);
- expose: the output lost its contents and must be redrawn;
- quit.

**Keys are USB HID usage IDs** (keyboard page 0x07), so key codes are the same on every platform: SDL scancodes already are HID usages, and evdev codes map to them with a table. Keymaps (xkbcommon) are applied in the server when key delivery to clients is defined.

## Frame pacing

A frame is drawn only when the desktop is dirty, and at most once per frame interval (60 Hz by default).
- **Phase-locking:** the schedule is kept in microseconds. While frames keep coming, each deadline is the previous one plus the interval, so wake-up jitter doesn't accumulate. After an idle period the schedule resynchronizes.
- **Missed frames:** if `present()` fails, the previous desktop stays on screen and the server retries at the next interval.

# Build and bindings

- C11. Build system: CMake, minimum version 3.16. No Python is required to build.
- The C binding is the public header set.
- The C++11 binding is a thin, header-only RAII wrapper over the C API.
- Tests are run with CTest. Rasterizer tests compare against golden images.

# Shall-nots

Ordinary windows shall not be represented by independently rasterized surfaces.

The server shall not provide inter-window blending or graphical transformations.

Window decorations and menus shall be drawn and managed by the server.

The server shall not execute application-supplied graphical programs.

Applications shall not read pixels from, or copy from, any buffer they do not own.

The desktop shall not require a 3D graphics accelerator.

The windowing protocol shall not expose graphics hardware resource management.

Platform-specific accelerated rendering shall not alter the ordinary 2D rendering architecture.

New features shall not require weakening these architectural constraints.

# Milestone 1: first vertical slice

Done when a demo client opens two windows in the nested backend, and they can be moved, raised, resized, minimized to the taskbar and closed.

1. ✅ Repository skeleton: CMake, directory layout, MIT license, CI-able test target.
2. ✅ Display list format and validator, with the `lk_` builder in `libukiyoe`.
3. ✅ Software rasterizer for all primitives, with golden-image tests.
4. ✅ Bitmap font table compiler (BDF input, GNU Unifont) and TEXT rendering, with the fallback-chain lookup in place.
5. ✅ Server event loop, transport (Unix sockets), protocol v0. (Headless backend; placeholder decorations until step 7.)
6. ✅ SDL2 nested backend, input plumbing (pointer, keys as HID usages, text, expose, quit), example client `ukiyoe-hello`.
7. ✅ Decorations, move/raise/resize outline, focus, maximize, close; pointer, key and text delivery to clients (protocol 0.2).
8. ✅ Shell taskbar (window buttons, clock) and minimize/restore; work area; protocol 0.3 (`STATE`).
9. ✅ Demo client `ukiyoe-demo`: Sketch (draw, palette, clear) and Notes (typed, word-wrapped text; About... child dialog); relayout on resize. Client text measurement (`lk_text_width`).

**Milestone 1 is complete.**

# Milestone 2: a usable desktop on real hardware

**Done when** Ukiyo-e runs on a Linux virtual terminal through the KMS backend, and the demo:
- has a menu bar and the window menu;
- copies and pastes text between applications;
- shows a bitmap icon uploaded through shared memory;
- draws with the shaded look and stippled shadows.

Steps 1–8 can be tested headless and in the nested backend. Steps 9–10 need a real machine with a free VT, tested by hand.

1. ✅ **Look.**
   - Gradients and Indigo Magic-style shading on the frame, title bar, buttons and taskbar.
   - A stippled offset drop shadow to the right of and below each frame: a 50% checkerboard of dark pixels, with no blending.
   - Golden images are updated.
2. ✅ **Menu engine and the window menu.**
   - The server draws and tracks drop-down menus: highlight, cascading submenus, separators, disabled items, check marks, and keyboard navigation.
   - The window menu button opens Restore, Move, Size, Minimize, Maximize, Raise, Lower and Close. Move and Size can also be done with the arrow keys.
3. ✅ **Application menus.**
   - New requests:
     - `SET_MENUS`: a window's menu bar, sent as a tree of data: labels, mnemonics, accelerators, separators, enabled/checked/radio state, and submenus up to 4 deep.
     - `POPUP_MENU`: a context menu at a client-area position.
   - The answer comes as a single `MENU_SELECT` event naming the item.
   - The menu bar is drawn inside the frame, between the title bar and the client area. F10 and Alt+mnemonic open it. Accelerators are shown in menus and arrive as `MENU_SELECT`.
4. ✅ **Clipboard.**
   - `SET_CLIPBOARD` sends UTF-8 text (up to 1 MiB) and the server keeps its own copy, so it survives the application quitting.
   - `GET_CLIPBOARD` returns it in a `CLIPBOARD` event.
   - Shortcuts such as Ctrl+C and Ctrl+V are each application's business; the demo uses them.
5. ✅ **Bitmap resources.**
   - `CREATE_BITMAP` uploads XRGB8888 pixels with an optional 1-bit mask. Large bitmaps travel as a sealed `memfd` (Linux). Elsewhere they use a SIGBUS-guarded copy, and small ones may be sent inline.
   - `DESTROY_BITMAP` removes one.
   - Per-client limits on count and total bytes.
   - The validator checks that each handle belongs to the client. A `BITMAP` command's cost becomes its clipped area.
6. ✅ **Text input and input method API.**
   - `SET_TEXT_INPUT` turns text input on or off for a window and gives the caret rectangle, for placing a candidate window.
   - A `PREEDIT` event carries the uncommitted text and its cursor. Committed text stays `TEXT`.
   - The server has an internal input method interface with a pass-through implementation; no real input method is shipped.
7. ✅ **Window management loose ends.**
   - Closing an unresponsive client asks **Wait / Terminate** in a server-drawn dialog, replacing the current "second close kills it".
   - Focus-follows-pointer as an option.
   - Taskbar overflow shows a window-list menu.
   - Decide whether child windows move with their parent.
8. ✅ **Hardening.**
   - **Sanitizers:** the whole suite passes under AddressSanitizer, UBSan and LeakSanitizer, built with clang:
     `CC=clang CXX=clang++ cmake -DUKIYOE_SANITIZE=ON`. clang carries its own runtime, so GCC's `libasan` isn't needed.
     - The SDL test runs without leak checking, because SDL itself leaks about 3 KB at `SDL_Quit` (a bare SDL program shows the same leak).
     - Ukiyo-e's own SDL backend now calls `SDL_Quit` once nothing of SDL is in use.
   - **Protocol fuzzing:** `test_protofuzz` makes 20,000 raw connections to a live server.
     - Each sends bursts of every request type, often corrupted: flipped bytes, truncation, stray or missing descriptors, unknown opcodes, and random input events in between.
     - A normal client checks the server every 100 rounds, and no descriptors may be left open at the end.
     - It takes about 1 s normally and 2 s under the sanitizers.
   - **C++11 binding:** `lk.hpp` now also wraps `lk_display`, `lk_window`, `lk_menus` and bitmaps (RAII, movable, throwing constructors). `cxx_client` exercises it against a real server.
   - Originally planned for this step:
   - Run the suite under AddressSanitizer and UBSan; this needs `libasan` and `libubsan` installed.
   - Fuzz the server's request parsing.
   - Add C++ RAII wrappers for `lk_display` and `lk_window`.
9. ✅ **Keymaps.** Implemented as `uk_keymap` and `uk_hid`, built when xkbcommon is found on Linux:
   - **Key table:** a complete evdev → USB HID table (letters, digits, F1–F24, navigation, keypad, modifiers, and the Japanese and Korean international keys). It's checked to map no two keys to the same code.
   - **Layouts:** xkbcommon keymaps from rule names, defaulting to `$XKB_DEFAULT_*` or "us". The modifier state comes out as Shift, Ctrl, Alt and Super. AltGr is not Alt, so it types.
   - **Text:** a key press yields the text the layout produces. Ctrl, Alt and Super make the key a shortcut instead, and control characters stay keys.
   - **Dead keys:** these and compose sequences use xkbcommon's compose table for the locale, falling back to en_US.UTF-8.
   - **Auto-repeat:** each key carries whether the layout wants it to repeat; the KMS backend generates the repeats.
   - **Reset:** clears held keys and pending compose after a VT switch.
   - **Tests:** US and German layouts, Shift, Caps Lock, Ctrl shortcuts, AltGr, and the acute dead key (´ then e gives é).
   - xkbcommon in the server: keymap from configuration (rules, model, layout, variant, options) and modifier state.
   - Text produced from key events for backends without their own text input.
   - An evdev-to-HID key code table.
10. ✅ **Linux KMS/DRM backend** (see Platform backends). Confirmed working on real hardware: an AMD Renoir (Vega) integrated GPU, with output, hardware cursor and cursor shapes, keyboard and pointer input. The first test found that AMD reports a 256 × 256 cursor plane, so the cursor buffer now takes the size the driver reports.

**Milestone 2 is complete.**
   - Output: two dumb buffers with page flip, so frames are paced by real vblank events from the DRM descriptor instead of a timer.
   - The preferred mode of the first connected output.
   - A hardware cursor using built-in arrow, move and resize images.
   - Input from libinput; the session from libseat, including VT switching (stop drawing and release the device while switched away).
   - One monitor.

**Deferred:**
- STREAMS transport, until a system with STREAMS (illumos/Solaris, or Belka) is available to test it.
- Client-side widget library (Milestone 3, now complete).
- Multiple monitors.
- X11-style primary selection: select to copy, middle-click to paste.

# Milestone 3: the widget library

**Done when:**
- a widget gallery example shows every widget, all usable with the mouse and from the keyboard alone;
- `ukiyoe-demo` is rewritten on the widgets, with Notes using the text editor, a file box to open and save, and message boxes;
- every widget has golden-image and input tests.

**Decisions:**
- **Retained widget tree:** in the Motif/Xt tradition. An application creates widgets once in a parent/child tree and attaches callbacks. The library routes events to widgets and rebuilds a window's display list when something in it changes.
- **Box and grid layout:** horizontal and vertical boxes and a grid, with natural sizes, stretch factors, spacing and padding. Layout runs again on every `CONFIGURE`.
- **Separate library:** `libukiyoe-widgets` with the `lkw_` prefix, built only on libukiyoe's public API. Applications that draw for themselves don't carry it. C API with C++11 wrappers.
- **Scope:** the core widgets, a multi-line text editor and a file selection box.
- **Client-side drawing:** widgets are drawn by the client into its display list. Menus, including option menus, stay server-drawn through `SET_MENUS` and `POPUP_MENU`.
- **Look:** the Indigo Magic look of the server's decorations (grays, bevels, gradients), from a shared palette in a public header.

**Steps:**

1. ✅ **Display list additions** (format version 2):
   - `CLIP x y w h` sets the one clip rectangle that later commands are clipped to, intersected with the client area. There is no stack: the widget library sets it per widget. This is the "application's requested rectangle" from *Technical Details: The Server*.
   - `FILL_RECT_VGRADIENT x y w h top bottom` is the server's exact integer gradient, so widgets can match the decorations without faking gradients from thin rectangles.
   - Both get validator, cost (CLIP 1; gradient by clipped area), rasterizer and fuzz coverage. Version-1 lists are still accepted.
2. ✅ **Foundations** (`include/ukiyoe/lkw.h`, `src/widgets/`):
   - **Classes:** a widget class is a table of functions (destroy, measure, layout, draw, event, activate). A widget is a public struct, so applications can write their own widgets.
   - **Windows:** `lkw_window` holds one root widget and tracks focus, hover, pointer grab, and the default and cancel buttons.
   - **Painting:** widgets draw in window coordinates. The painter emits a `CLIP` for each widget, intersected with its parent's, so no widget can draw outside itself.
   - **Event routing:**
     - pointer events go to the widget under the pointer, with enter and leave;
     - a press focuses the widget and grabs the pointer until release;
     - keys, text and preedit go to the focused widget;
     - keys it doesn't use do Tab and Shift+Tab traversal (skipping hidden, disabled and non-focusable widgets), Return for the default button and Escape for the cancel button.
   - **Deferred destruction:** destroying a widget or window from a callback unlinks it at once and frees it after the event, so callbacks may destroy the widget that called them.
   - **`lkw_app`:** runs timers, and after each batch of events lays out and redraws only windows that changed.
   - **Offline mode:** `lkw_app_create_offline`, built on the new `lk_display_offline` (text measured with a real font, no server). Tests feed events with `lkw_window_dispatch` and render with `lkw_window_render`, replayed through the server's rasterizer.
   - **Theme:** the Indigo Magic palette, and drawing helpers for bevels, button faces, focus rings and etched disabled text.
   - Originally planned for this step:
   - **Library skeleton:** the `lkw_` widget base (measure, lay out, draw, handle events) and the tree.
   - **`lkw_app`:** wraps `lk_display`. It dispatches events to windows and widgets, redraws dirty windows into display lists, and runs timers such as caret blink.
   - **Focus:** keyboard focus within a window, Tab and Shift+Tab order, and default and cancel buttons (Return, Escape).
   - **Drawing:** the theme palette and helpers for bevels, gradients and focus rings.
   - **Offline test harness:** renders a widget tree to a display list and rasterizes it with the server's rasterizer, without a server. Synthetic `lk_event`s drive input.
3. ✅ **Layout and size hints** (protocol 0.8):
   - **Server:** one set of size limits per window (decoration minimum, hints, work area) is used by window creation, border dragging, keyboard Size, Maximize and menu-bar changes.
     - Border dragging moves only the dragged edges and snaps the outline to the resize steps (the nearest step, never past the limits or the desktop).
     - Limits are per axis: a window pinned on one axis keeps resizing on the other, and its borders show only the matching resize cursor. A window with both axes pinned by its hints is fixed-size: no resize cursor, no dragging, Maximize does nothing, and Size and Maximize are grayed in the window menu.
     - A maximized window fills the work area within its maximum, from the work area's top-left corner. New hints while maximized refit it; hints that make it fixed-size restore it.
     - Keyboard Size moves at least one resize step per key.
   - **Client:** `lk_window_set_size_hints` (C++: `set_size_hints`).
   - **Widget library:**
     - `lkw_hbox_new`, `lkw_vbox_new`, `lkw_grid_new` (auto-flow plus `lkw_grid_attach` with spans), `lkw_fixed_new` with `lkw_fixed_put`, `lkw_spacer_new`.
     - Per-widget `stretch_x`/`stretch_y`, `align_x`/`align_y` (fill, start, center, end) and container padding and spacing.
     - Space is shared deterministically: natural sizes first, extra space by stretch, shortfall taken from (natural − minimum) in proportion, remainder pixels to the first children.
     - Grid columns and rows take their size from single-cell children; spanning children then widen the tracks they cover.
     - The root is a vertical box. Layout runs lazily before drawing and before events are routed, so hit testing always sees current geometry.
     - After each layout the library sends the content's minimum as hints when it changes. `lkw_window_set_resizable(false)` pins the natural size; `lkw_window_set_limits` adds a maximum and resize steps.
     - **Natural-size windows:** `lkw_window_create(app, title, 0, 0, parent)` creates the server window when it is first drawn, or when `lkw_window_lk` is first called, at the content's natural size.
   - **Tests:** `test_hints` (server: minimum, maximum, steps, fixed, per-axis, maximize, capping), `test_layout` (offline geometry and a golden), and `lkw_e2e` (a natural-size fixed window against a real server).
   - Originally planned for this step:
   - **Layout:** boxes, grid, spacing, padding, alignment and stretch, with natural and minimum sizes. Layouts still clip gracefully if a window ends up smaller than their minimum.
   - **Protocol: `SET_SIZE_HINTS`** (window, minimum width and height, maximum width and height, width and height increments; 0 means no hint). It is advice the server clamps; the server keeps the final say.
     - Effective minimum: the larger of the server's own minimum (the decoration minimum) and the hint, capped at the work area.
     - Effective maximum: the smaller of the hint and the work area, never below the effective minimum.
     - Maximum equal to minimum gives a **fixed-size window**: the resize borders stop working and Maximize is disabled.
     - **Increments**, measured from the minimum size, make resizing snap to steps (e.g. a terminal's character cells). The outline snaps while dragging.
     - Applied immediately: if the current size falls outside the new range, the server resizes the window and sends `CONFIGURE`. The window menu's Size and Maximize follow the hints too.
   - **Widget library:** sends its layout's minimum automatically after every layout, plus fixed size for message boxes. Applications can add a maximum or increments.
4. ✅ **Basic widgets** (`src/widgets/lkw_basic.c`): label, push button, check box, radio group, separator, group box (a titled frame), slider, progress bar, and option menu (a button that opens a server pop-up menu).
   - **Callbacks** (`lkw_callback`) run on user changes only, never on `_set` calls. Strings are copied.
   - **Label:** several lines, justified start, center or end.
   - **Push button:** activated by click (release inside), Space, or Return/Escape as the window's default or cancel button. The default button has an outline ring.
   - **Check box and radio group:** sunken indicators, a square with a check mark and a Motif diamond. The radio group is a box with one Tab stop (the selected button); the arrow keys move the selection and wrap.
   - **Separator:** an etched line. **Group box:** an etched frame with its title set into the top edge, laying its children out as a vertical box.
   - **Slider:** horizontal or vertical (maximum at the top), a grooved thumb that drags, page steps on trough clicks, and arrow, Page Up/Down, Home and End keys. **Progress bar:** a gradient bar with the percentage.
   - **Option menu:** shows the chosen item and a Motif option indicator. A click or Space opens the items as a server pop-up below it, with the current item marked; Up and Down step through them without the pop-up.
   - **Window menus belong to the library now:** `lkw_window_set_menus` keeps a copy of the application's menus, and pop-ups are added to that set when they open. Item ids from `LKW_MENU_ID_BASE` (0xFF000000) up are the library's; choosing one goes to the widget that opened the pop-up as `LKW_EV_MENU`.
   - **Library and server additions:** `lk_menus_copy`. A menu set whose bar is empty shows no menu bar on the server, so windows without application menus can still have pop-ups. `lkw_container_set_spacing`.
   - **Tests:** `test_basic` (behavior of every widget offline and a golden of a small gallery) and `test_lkw_server`, where an option menu's pop-up runs on an in-process server with injected input next to a working application menu bar.
5. ✅ **Text field** (`src/widgets/lkw_text.c`): single line, with:
   - caret and selection (mouse drag, double-click a word, Shift+arrows, Home and End);
   - Ctrl+C, X and V through the server clipboard;
   - horizontal scrolling;
   - a password mode and a maximum length;
   - input method support: `SET_TEXT_INPUT` with the caret rectangle, and preedit shown at the caret.
   - **As built:**
     - Positions are byte offsets on character boundaries. The caret moves and deletes by cluster (a character with the combining marks after it). Ctrl+Left/Right and Ctrl+Backspace/Delete work by word.
     - Mouse: click, Shift+click, drag; double-click selects a word and dragging then extends by words; triple-click selects everything.
     - Typed and pasted text is cleaned: invalid UTF-8 and control characters are dropped, line breaks and tabs become spaces. The length limit counts characters; at most 4000 bytes (one display-list text command).
     - Password mode shows a bullet per character and refuses copy and cut. A field that is not editable still selects and copies.
     - An I-beam caret blinks every 530 ms while the field and its window have the focus. The text scrolls to keep the caret in view, without leaving empty space on the right.
     - Text input belongs to the focused widget: the field turns it on with its caret when drawn, and the library turns it off when the focus moves or the widget goes. The preedit is drawn underlined at the caret and is not part of the text.
     - Return calls the field's activate callback if it has one, otherwise the window's default button.
     - Library additions: `lkw_painter_clip`/`lkw_painter_restore` (nested clipping), an offline stand-in clipboard, and the app clock for double-click timing (virtual offline).
   - **Tests:** `test_text_field` (offline behavior, golden, caret blink) and `test_lkw_text_server` (a toy input method composing into a field on a real server, text input following the focus, copy and paste through the server's clipboard).
6. ✅ **Scrolling and lists** (`src/widgets/lkw_scroll.c`): Motif-style scrollbar (arrows, trough, thumb), scrolled view (a `CLIP` viewport over a larger child), and list (single or multiple selection, keyboard navigation, scroll to keep the selection visible).
   - **Scrollbar:** 17 px, arrow buttons with triangles, a darker sunken trough and a raised thumb (at least 12 px). Arrows step a line; the trough pages toward the pointer and stops when the thumb reaches it; both repeat after 300 ms, every 50 ms. The thumb drags.
   - **Scrolled view:** children created with the view as parent go into an internal viewport, so they are clipped to it by the ordinary per-widget clipping. Scrollbars appear only when needed (each one shown can make the other necessary). The child gets at least the viewport's size. The natural viewport size is the child's, capped at 400 × 300, or set with `lkw_scrolled_set_natural_size`. `lkw_widget_scroll_into_view` scrolls the nearest scrolled view just enough to show a rectangle.
   - **List:** rows of line height + 4. Single selection: click, drag, arrows. Multiple: Ctrl+click toggles, Shift+click and Shift+arrows extend from the anchor, Ctrl+arrows move the cursor alone, Ctrl+Space toggles. Page Up/Down move by the viewport's rows; the view follows the cursor. Double-click or Return activates. Only rows inside the clip are drawn, so a list's display list stays small however long it is.
   - **Wheel and touchpad scrolling** (protocol 0.9, added after this step):
     - `SCROLL` event: window, client-area position, dx, dy in 1/120 of a wheel notch (dy > 0 toward the end), modifiers, time. It goes to the client area under the pointer, or the window holding the pointer, without changing the focus. Nothing is sent while the server has the pointer (menus, the Not Responding dialog, moving or resizing). Older clients ignore it, as they ignore every event from a newer minor version.
     - **Backends:** SDL uses the precise wheel amounts (2.0.18 and later) and honors flipped wheels. KMS uses libinput's scroll events: wheels report 1/120 units directly; touchpad and on-button scrolling are scaled by 8 (about 15 units a notch) with remainders kept. The KMS backend now needs libinput 1.19 or later.
     - **Client:** `LK_EVENT_POINTER` with `LK_POINTER_SCROLL` and `scroll_x`, `scroll_y`.
     - **Widgets:** `LKW_EV_SCROLL` is offered to the widget under the pointer, then its parents, until one uses it. A scrolled view moves three lines a notch along each axis that has a scrollbar (Shift makes vertical turns horizontal) and otherwise lets an outer view have it; a scrollbar moves three steps a notch. Remainders are kept, so small touchpad amounts add up exactly.
     - **Tests:** wheel cases in `test_scroll` (amounts, remainders, clamping, Shift, scrollbars) and `test_lkw_server` (through the server: over the client area, not over the title bar).
   - **Tests:** `test_scroll` (scrollbar arrows, auto-repeat, paging and dragging; scrollbar choice and child placement; list keys, clicks, following, activation, multiple selection; a golden).
7. ✅ **Text editor** (`src/widgets/lkw_editor.c`): multi-line, built on a gap buffer.
   - Word wrap or none, with scrolling.
   - Selection, clipboard and input method as in the text field.
   - Undo and redo.
   - Only the visible lines go into the display list, so large documents stay within list limits.
   - **As built:**
     - **Storage and lines:** the text is a gap buffer (up to 16 MiB). A table of visual lines (start, end, width) is kept beside it. An edit re-wraps only the logical lines it touched and shifts the starts of the lines after them.
     - **Wrapping:** lines break after the last space that fits, or between clusters when a word is wider than the line. Widths are sums of per-cluster widths (ASCII widths cached), so lines can be measured and drawn piecewise. *Since step 9 a cluster's width includes the pair kerning the next cluster on the line gives it, so sums of widths are exact glyph origins.*
     - **Scrolling:** like the list, the editor goes inside a scrolled view. Unwrapped, its natural size is the text's. Wrapped, it takes the view's width, and its height follows on another layout pass. The window's layout now runs up to four passes until nothing asks for more.
     - **Keys:** as in the text field, plus Up/Down with a goal column, Page Up/Down (the caret and the view move by the viewport's lines), Home/End of the visual line, and Ctrl+Home/End.
       - Return breaks the line; Ctrl+Return goes to the default button, which the library now accepts with Ctrl.
       - Tab inserts four spaces; Ctrl+Tab and Shift+Tab move the focus, and traversal now accepts Ctrl.
       - Ctrl+Z undoes; Ctrl+Y and Ctrl+Shift+Z redo.
       - A read-only editor still moves, selects and copies.
     - **Mouse:** click, Shift+click, drag; double-click a word; triple-click a line with its line break.
     - **Undo:** records are merged for runs of typing (until a line break), Backspace and Delete. Any caret move, click or focus change starts a new record. The history holds 500 records. Undo puts the selection back as it was, and a new edit drops what could be redone.
     - **Drawing:** only lines inside the clip are drawn. Each line is drawn from the first cluster in the clip to the last, in text commands of at most `LK_TEXT_MAX` bytes. A selected line break shows as a space's width.
     - **Input method:** the preedit is drawn underlined over the text at the caret. Text input follows the caret as in the field.
     - **Caret scrolling:** deferred to the editor's layout, so it uses settled positions; this also works for program calls made before the first layout.
     - Pasted and typed text is cleaned: CR LF and CR become LF, a tab becomes four spaces, and invalid UTF-8 and control characters go. The UTF-8 and cleaning helpers moved to `lkw_utf8.c`, shared with the field.
   - **Tests:** `test_editor`:
     - typing, keys, undo and redo merging, cleaning, Tab and Ctrl+Tab, clipboard, mouse, preedit, read-only;
     - wrapping at spaces and inside words, and settling with the scrollbar;
     - 400 random edits, whose layout and display list must match the same text laid out afresh, then undone and redone completely;
     - a 10 000-line text, which draws under 4 KiB and pages correctly;
     - a golden.
8. ✅ **Dialogs** (`src/widgets/lkw_dialog.c`):
   - **Message box:** information, warning, error or question, with standard buttons. It's a child window, and its parent ignores input while it's open.
   - **File selection box** (Motif style): filter, directory list, file list and a selection field, using `<dirent.h>`.
   - **As built:**
     - **Modality (protocol 0.10):** `SET_MODAL` (window, flags; bit 0 = modal) applies to child windows only; a top-level window is `BAD_VALUE`.
       - While a modal child is shown, focusing or raising its parent (a click, the taskbar, focus-follows-pointer) goes to the child instead.
       - The parent's client area and menu bar get no presses, motion or wheel events.
       - The parent can still be moved, resized and minimized from its frame.
       - Client API: `lk_window_set_modal` and `lkw_window_set_modal`. The library also drops input, the close button and menu events for a window under a modal dialog. That is the only guard offline, and it lets a press in progress finish.
     - **Both dialogs:** modal child windows that call back with the answer and then close themselves (once only). Their content is a box of their own class that holds the state.
     - **Message box** (`lkw_message_box`):
       - Kinds: info, warning, error, question. Each has a 32 × 32 icon drawn from rectangles: a disc or triangle with a glyph.
       - Buttons come in the order OK, Yes, No, Cancel, all the same width (at least 72 px) and spread evenly.
       - The first button is the default and has the focus. Escape and the close button answer Cancel, else No, else the first button.
       - Text wraps at 360 px. The box is not resizable.
     - **File selection box** (`lkw_file_box`): filter field, Directories and Files lists, a selection field, and OK, Filter and Cancel.
       - The filter is "directory/pattern". Patterns use `*`, `?` and `[...]` (ranges, `!`), matched by the box itself rather than `fnmatch`.
       - Paths are cleaned up (`.`, `..`, repeated slashes) and stay relative if given relative.
       - Names starting with `.` show only for a pattern that starts with `.`.
       - A directory clicked shows in the filter; double-clicking it, or Return/Filter, reads it.
       - A file clicked goes into the selection; double-clicking it, Return in the selection, or OK chooses it. OK on a directory opens it instead.
       - An unreadable directory shows a message line.
       - It opens on the given filter, on a directory's files, or on the current directory. `lkw_file_box_get` returns the parts, for example to relabel OK as "Save" or prefill a name.
   - **Tests:** `test_dialog` (offline):
     - message box answers, blocking, wrapping, and a golden of the four kinds;
     - file box listing, patterns, hidden names, path cleanup, navigation, an unreadable directory, choosing and canceling, and a golden.
     - `test_lkw_server` adds a modal box on a real server: a click on the blocked parent focuses the box, and the parent works again once the box is answered.
9. ✅ **Fonts:** a proportional UI face, prerendered from OFL outline fonts (Noto Sans and/or Roboto).
   - A build-time tool (`ukttfc`) uses FreeType's monochrome hinted rendering to produce 1-bit `.ukf` strikes at a few pixel sizes (e.g. 12, 13 and 16 px), regular and bold, with the fonts' kerning pairs.
   - FreeType is needed only by that tool, never at runtime.
   - The fonts are vendored with their own `OFL.txt` (or, for an Apache-2.0 Roboto release, its license) and distributed under it.
   - Each family is checked for a Reserved Font Name before vendoring. A bitmap rasterization is a Modified Version under the OFL, so if a name is reserved, the strikes must be renamed.
   - The fallback chain becomes UI face, then Unifont (CJK and everything else).
   - Widgets and decorations gain a bold style.
   - **As built:**
     - **The face:** Noto Sans 2.015 (hinted TrueType), regular and bold, at **13 px only**. 12, 13 and 14 px were compared, and 13 px reads best against the 22 px title bar and 20 px menu items. Other sizes are one `ukttfc -s` away, but nothing can select a size yet. Its hinted line metrics give an 18 px line (ascent 14, descent 4), which also holds Unifont's 16 px CJK glyphs. Roboto was not needed.
     - **License check:** Noto Sans's `OFL.txt` declares no Reserved Font Name, so the strikes keep the name. They are a Modified Version under the OFL and ship with its `OFL.txt`. Provenance and hashes are in `third_party/README.md`.
     - **`tools/ukttfc`** (optional; built only when CMake finds FreeType):
       - Renders every BMP character the font maps, private use excepted, to BDF, using FreeType's hinted monochrome rasterizer (2875 glyphs).
       - Zero-advance glyphs (combining marks) are re-centered on the pen, so the layout centers them over the base.
       - FreeType reads only the old `kern` table, so the tool reads the GPOS `kern` feature itself: pair adjustment formats 1 and 2, also behind extension lookups, summed over lookups in order. Pairs are limited to Latin, Greek and Cyrillic letters, digits and punctuation, scaled to the strike and rounded; about 7 000 pairs per face are non-zero at 13 px. Fonts without GPOS fall back to `FT_Get_Kerning`.
       - `ukfontc` compiles the BDF and kerning list as for Unifont.
     - **Kept in the tree:** the strikes live in `fonts/` (BDF and `.kern`), so building needs no FreeType. The `ukiyoe_regenerate_strikes` target rebuilds them, and with FreeType 2.13.3 it reproduces them byte for byte.
     - **Default chains:** regular is Noto Sans 13, then Unifont; bold is Noto Sans Bold 13, then the regular chain. The installed copies are used, else the build tree's. `--font` replaces the regular chain and `--bold-font` sets bold fonts; with `--font` alone, bold falls back to the regular fonts.
     - **Protocol 0.11:** `WELCOME` appends the bold font paths. The client ignores anything a newer minor version appends after them.
     - **Display list format 3:** `FONT face`, described under *Display Lists*. The replay passes bold text to the hooks' `bold_ud` (the server's bold chain).
     - **Client API:**
       - `lk_font(ctx, LK_FACE_REGULAR | LK_FACE_BOLD)` and `lk_text_width_face`.
       - `lk_display_offline_fonts` and `lkw_app_create_offline_fonts` take whole chains.
       - C++: `ctx.font()`, and `display.text_width(face, s)`.
     - **Decorations:** window titles are bold. Menus and the taskbar stay regular.
     - **Widgets:**
       - `lkw_label_set_bold`.
       - `lkw_draw_text_face` and `lkw_text_width_face` for applications' own widgets. They set the face only around their text, so lists without bold text stay version 2.
     - **Kerning in editing widgets:**
       - Layout adds a pair's adjustment before the right-hand glyph, so the width of a prefix is not where the next glyph starts.
       - The text field now places the caret, the selection and the preedit underline at true glyph origins: the width up to and including the next cluster, less that cluster's own width.
       - The editor adds to each cluster's width the kerning the next cluster on the line gives it, measured as the pair's width less the two widths alone, and cached for ASCII pairs.
   - **Tests:**
     - `test_fonts`:
       - the strikes' metrics, coverage, kerning and marks, and the bold chain;
       - bold labels emit `FONT 1` and then `FONT 0`;
       - in both the text field and the editor, every one-character selection of "AVATAR To WAVE" starts exactly at the shared layout's glyph origin and reaches the next;
       - a golden of a bold title (with Unifont kanji) over regular and bold widgets.
     - `test_raster`: `FONT` switches the text hook's data, falls back without bold data, needs version 3 and a known face.
     - `test_fuzz` now mutates lists that contain `FONT`.
     - `test_editor` repeats the 400 random edits in kerned Noto Sans, against a fresh layout.
     - `cxx_e2e` runs the real server with its default fonts, so it checks the 18 px line, a kerned pair and the bold width arriving through `WELCOME`.
     - The existing tests and goldens keep Unifont-only configurations, so they are unchanged.
10. ✅ **Tooltips, drawn by the server as it draws menus:**
    - A client registers tooltip regions per window (rectangle and text), replaced as a whole like menus.
    - The server shows the tip after the pointer has rested about 600 ms, and hides it on movement, a click or a key.
    - The look is a small bevelled panel with a stippled shadow, kept on the desktop.
    - The widget library registers regions for widgets with a tooltip automatically after layout.
    - **As built:**
      - **Protocol 0.12:** `SET_TOOLTIPS` (window, count, then per tip a client-area rectangle and one line of UTF-8).
        - At most 1024 tips (else `LIMIT`) of at most 256 bytes each. A negative or oversized rectangle, or invalid UTF-8, is `BAD_VALUE`.
        - It replaces the window's set; count 0 removes them. Where rectangles overlap, the last one listed wins.
        - The client call is `lk_window_set_tooltips(w, tips, n)`, which checks the same limits first; C++ has `window.set_tooltips(vector)`.
      - **When a tip shows:**
        - The pointer must rest in a region of a client area that is not blocked by a modal child. The delay is `uk_server_config.tooltip_delay_ms`, default 600 ms.
        - Each movement restarts the wait. Moving to another region starts it afresh.
        - There are no tips while a menu, the dialog, keyboard Move/Size, a drag, a grab or a held button has the pointer.
      - **When it hides:**
        - Movement of more than 2 pixels from where it appeared hides it, so a jittery mouse does not.
        - A click, a key or the wheel hides it, and it stays hidden until the pointer moves to another region.
        - Replacing the regions hides it; it comes back after the delay if the pointer is still in one, keeping that suppression.
        - It also goes when a child turns modal over its window, and when its window is minimized or destroyed.
      - **Look (`src/server/uk_tooltip.c`):**
        - Text in the regular face on a pale cream panel, with the menus' outline and bevel and a 3-pixel stippled shadow.
        - Text wider than 480 pixels is cut.
        - The panel goes 20 pixels below the pointer, or above it when there is no room below, and is pushed back onto the screen at the edges.
        - It is drawn above windows, the taskbar and the resize outline, and below menus and the dialog.
      - **Widgets:**
        - `lkw_widget_set_tooltip` and `lkw_widget_tooltip`. Text is cleaned to one line (line breaks become spaces) and cut to 256 bytes between characters.
        - After each render the library lists the visible part of every visible widget with a tooltip, clipped by its ancestors (so scrolled-out rows drop out). Parents come before children, so a child's tip wins inside it.
        - It sends the list only when it changes, never an empty set to a new window, and again to a re-created server window.
    - **Tests:** `test_tooltip`:
      - on a headless server with a 100 ms delay:
        - no tip outside regions or before the delay;
        - jitter keeps a tip, and movement hides it until the pointer rests again;
        - a key or a click suppresses the tip until the pointer leaves the region;
        - the last overlapping region wins;
        - replacing and removing regions;
        - a tip near the screen's corner stays on screen;
        - a modal child, including one that turns modal while a tip is pending;
        - destroying the window with its tip up;
        - client argument checks;
        - a golden;
      - placement as a unit, including flipping above the pointer and cutting long text;
      - offline widget regions: order, hidden widgets, clipping and scrolling in a scrolled view, cleaning, cutting and removal;
      - a widget's tip shown on the real server through the library.
      - `test_protofuzz` also sends random `SET_TOOLTIPS`, with a 1 ms delay so tips show during the fuzz.
11. ✅ **C++ and examples:** C++11 wrappers for the widgets, the widget gallery example, `ukiyoe-demo` rewritten, and documentation.
    - **As built:**
      - **C++ binding** (`include/ukiyoe/lkw.hpp`, header-only):
        - `lkw::app` owns the application (movable, not copyable). It can connect, or be made offline with font chains (`app::offline`).
        - Windows and every widget class are small non-owning handles (`lkw::window`, `lkw::button`, `lkw::text_editor`, ...), copyable and default-constructible, so they can be members.
        - Callbacks are `std::function`s, typed per widget: `void(bool)` for a check box, `void(int32_t)` for a slider. They are kept with their widget through `lkw_widget_on_destroy` and freed with it. A one-shot timer releases its function when it fires, and removing a timer from its own callback is safe.
        - Dialogs are free functions: `message_box`, `file_box` (with `fn(ok, path)`) and `file_box_get`. Their callbacks are kept with the dialog's root.
        - Failures to create throw `std::runtime_error`; callbacks must not throw.
      - **C additions:**
        - `lkw_widget_on_destroy` (runs in the order added, before the class's destroy).
        - Setters for every creation-time callback: `lkw_button_on_click`, `lkw_check_on_toggle`, `lkw_radio_group_on_change`, `lkw_slider_on_change`, `lkw_option_menu_on_change`, `lkw_scrollbar_on_change` and `lkw_list_on_select`.
        - `lkw_text_editor_cut`, `_copy` and `_paste`, for Edit menus. Accelerators are taken by the server before the editor sees the keys. They return false when there is nothing to do, and do not call on_change.
        - `lkw_window_set_title`, `lkw_window_title` and `lkw_label_get`.
        - `lkw_window_popup_menu` opens one of the application's own menus as a pop-up.
        - `lkw_widget_focus` on a container focuses its first focusable widget, such as a radio group's selected button.
        - A scrollbar on its own (not in a scrolled view) is now a Tab stop: the arrow keys along it step, Page Up/Down page, Home/End go to the ends. A scrolled view's own bars stay mouse-only.
      - **Widget gallery** (`examples/gallery.cpp`, `ukiyoe-gallery`): written in C++ against the binding.
        - Group boxes hold every widget: buttons (one disabled until a check box enables it), check boxes, a radio group, linked horizontal and vertical sliders with a progress bar, an option menu, a scrollbar, plain and password text fields, a multiple-selection list and a wrapping editor.
        - A Dialogs group opens each message box kind and the file box.
        - It has File and Help menus, tooltips, and a status line that reports what each control did.
        - Every control is reachable with Tab, and each is operable from the keyboard.
        - `--selftest` runs it against a server. With `GALLERY_NO_MAIN`, a test includes the file.
      - **Demo** (`examples/demo.c`), rewritten in C on the widgets:
        - **Sketch:** a toolbar of six pen swatches, a Thick check box and Clear, over a canvas.
          - The canvas and the swatches are application-defined widget classes. Swatches are focusable: the arrow keys move along them and Space picks one.
          - The Pen menu and the check box stay in step, and the right button opens the Pen menu over the canvas (`lkw_window_popup_menu`).
        - **Notes:** the text editor in a scrolled view, with File (New, Open, Save, Save As, Close, Quit), Edit (Undo, Redo, Cut, Copy, Paste, Select All) and Help menus.
          - Open and Save As use file boxes; Save As relabels OK to "Save" and suggests a name.
          - Before replacing another existing file it asks; before New, Open, Close or Quit with unsaved changes it asks Save / Don't save / Cancel. Saving first through a Save As box carries on afterwards.
          - Files are written through a temporary file and renamed. Only strict UTF-8 without NUL bytes, up to 4 MB, is opened; anything else gets an error box.
          - The title shows the file name and `*` while modified.
        - **About:** an application-built modal dialog with the bitmap icon (uploaded through shared memory) in a custom widget, OK as both default and cancel.
        - `--selftest` saves a note and reads it back on a real server; with `DEMO_NO_MAIN`, a test includes the file.
      - **Documentation:** `docs/WIDGETS.md`, a guide covering a first program in C and C++, lifetimes, the widget table with each widget's keys, layout, the keyboard, menus and tooltips, dialogs, custom widget classes and offline testing. Its two first programs are compiled as a check. The README points to it and the examples.
    - **Tests:**
      - `test_gallery` (C++, offline):
        - a golden of the whole gallery;
        - Tab visits every control once in order, Shift+Tab goes back, and the disabled button is skipped until enabled;
        - each control operated from the keyboard alone, the File menu's Reset, a message box opened by Space that blocks the gallery and answers Cancel to Escape, a message box opened through the binding answered No, and a file box canceled;
        - the binding: replacing a callback, `on_destroy`, a callback destroying its own widget, one-shot, repeating and self-removing timers, and moving the app.
      - `test_demo` (offline):
        - goldens of Sketch and Notes;
        - strokes, including dragging out of the canvas;
        - swatches by keyboard and mouse, the pop-up's Pen menu, Thick in step with the menu, Clear;
        - Notes: Save on an untitled note through the box, the replace question (No, then Yes), no temporary files left, New with Cancel and with No, Open, Open with Yes (save first, then the box), a non-text file refused, Select All, Undo and Redo, the About box blocking Notes, and Close with Yes saving the file.
      - `test_lkw_text_server` adds the editor's cut, copy and paste through the real clipboard: nothing to do, undo of a paste, read-only, and pasting into a text field. It also checks the order of destroy notifications and that they run after the current event.
      - `gallery_e2e` and `demo_e2e` run both programs' `--selftest` against the real server.

**Milestone 3 is complete.**

**Open questions for this milestone:**
- **Size hints:** decided: clamped hints (step 3).

# Milestone 4: fonts ✅

**Done when:**
- the UI face comes in several sizes, regular and bold, and both display lists and the widget library can choose among them;
- a dedicated CJK face, with a bold weight, replaces Unifont's 16 px CJK glyphs at every size;
- every widget, the gallery and the demo lay out correctly at every size, with goldens at more than one size.

**Decisions:**
- **Fonts before the desktop shell:** the toolchest and file manager come after this milestone, since larger sizes change their layouts.
- **Sizes:** 11, 13 (the current default), 16 and 20 px.
- **CJK face:** Noto Sans CJK, with its bold.
- **Default size:** the server announces a default UI size (for accessibility and large screens), which applications follow unless they choose otherwise.
- **Fonts are mapped, not read** (step 1): all processes share one copy of each strike.
- **Storing the CJK strikes in the repository** (as `.tar.xz`). Measured with Noto Sans CJK JP: 42,220 BMP glyphs per strike.

  | Per strike | 11 px | 13 px | 16 px | 20 px |
  |---|---|---|---|---|
  | BDF | 5.6 MB | 6.3 MB | 6.8 MB | 8.5 MB |
  | compiled `.ukf` | 1.5 MB | 1.8 MB | 2.0 MB | 2.8 MB |
  | BDF, xz | 0.56 MB | 0.65 MB | 0.80 MB | 0.98 MB |

  Eight strikes (four sizes, two weights) are about 54 MB as BDF, 16 MB compiled, 6 MB as xz-compressed BDF.
  - **Decided:** commit the CJK BDF strikes as one `.tar.xz`, which CMake unpacks at build time (`cmake -E tar`, so no new build dependency) before `ukfontc` compiles them. The checkout grows by about 6 MB, and each regeneration adds about as much to the history.
  - **The outline fonts are not vendored** (the static OTFs are about 16 MB per weight): regenerating fetches pinned files and checks their SHA-256.
  - **No subsetting:** every BMP glyph the font maps, so rare ideographs never fall back to Unifont's 16 px design.
  - The variable `NotoSansCJK-VF.ttc` defaults to Thin, so prerendering must set the weight, or use the static Regular and Bold OTFs.

- **How a list chooses a size** (step 3): a separate `FONT_SIZE px` command in display list format 4, independent of `FONT face`; 0 is the default size, and sizes the server does not offer are rejected.

**Proposed steps:**
1. ✅ **Loading at scale:** mapped fonts (below).
2. ✅ **Sizes:** strikes at every size, the server's size table, `WELCOME` listing the sizes with the default, clients loading a size only when first used (below).
3. ✅ **Display list format 4:** `FONT_SIZE` in the builder, validator and replay (below). Client metrics per size came with step 2.
4. ✅ **CJK face:** Noto Sans CJK JP strikes at every size and weight, in a `.tar.xz`, and the fallback order (below).
5. ✅ **Widgets and the server's own UI:** a font size per widget, inherited, for the app or anything in it; every widget measures from it; goldens at a second size; a size switch in the gallery and the demo. The title bars, menus, taskbar and tooltips follow the default size (below).
6. ✅ **Unifont upper planes** as the last fallback, the fonts README and the documentation (below).

## Step 1: loading at scale ✅

**Measured first** (warm page cache, `-O2`, 16 cores). The fonts of today (Unifont, Noto Sans regular and bold) plus eight Noto Sans CJK strikes prerendered at 11, 13, 16 and 20 px:

| | Load time | Memory added per process |
|---|---|---|
| Today's three fonts, read into memory | 1.5 ms | 3.1 MB, private |
| With eight CJK strikes, read into memory | 11.7 ms | 18.7 MB, private |
| Today's three fonts, mapped | 0.3 ms | 1.1 MB, shared |
| With eight CJK strikes, mapped | 1.4 ms | 7.0 MB, shared |

Load time was never the problem; memory was, since the server and every client each held a private copy of every strike. Mapped, the pages are the page cache's, shared by all processes, and only the glyph tables (touched by validation) and the bitmaps actually drawn are read.

**As built:**
- **`uk_font_load_file`** maps the file read-only (`mmap`, `MAP_PRIVATE`) where the system has it (`_POSIX_MAPPED_FILES`), and reads it into memory otherwise or if mapping fails. It refuses anything that is not a regular file. `uk_font_load_buffer` (memory the caller hands over) is unchanged.
- **Validation** of the whole file at load is unchanged. **Every lookup now checks its record again**: a glyph whose bitmap would fall outside the font, or whose size exceeds the limit, is reported missing, and a kerning adjustment is clamped. A mapped file rewritten in place after loading can then give wrong glyphs but never a read outside the font.
- **Replacing font files.** Truncating a mapped file makes later reads fault, so font files must be replaced by renaming a new file over them. `ukfontc` now writes `out.tmp` and renames it, and removes it if it fails. Rebuilding the fonts while a server runs from the build tree is therefore safe. Package managers already install by renaming.

**Tests** (`test_text`):
- A font loaded from its file gives the same glyphs, bitmaps and kerning as one loaded from its bytes.
- After loading, a glyph record is corrupted (bitmap offset, then width) and a kerning adjustment set to 32767: the lookups report the glyph missing and clamp the kerning to 64.
- A directory and an empty file are refused.
- A loaded font keeps working, unchanged, after another file is renamed over it, and loading the path again gets the new file.
- All 35 tests pass in the normal, ASan and clang builds.

## Step 2: sizes ✅

**As built:**
- **Strikes.** Noto Sans regular and bold at 11, 13, 16 and 20 px in `fonts/` (`UKIYOE_UI_SIZES` in `CMakeLists.txt`), prerendered by `ukttfc` like the 13 px pair. Regenerating reproduced the 13 px files byte for byte. Line heights: 16, 18, 23 and 28 px.
- **The server's size table** (`uk_server_config.sizes`). Each size is named by its pixel size and has a regular chain and a bold chain. `default_px` names the default.
  - The old single chain (`font_paths`, `bold_font_paths`) still works, as one size named `default_px` (or 13).
  - The table is checked (names 1–255 and distinct, the default among them), sorted smallest first, and every font file is loaded once, however many sizes use it. Unifont is shared by all four.
  - **What draws at which size.** Display lists draw at the default size, which is also what clients measure by default. The server's own title bars, menus, taskbar and tooltips are laid out in fixed pixels for 13 px, so they stay at 13 px (`UK_CHROME_PX`) when it is offered; making them follow the default is step 5.
- **The server binary** offers every size built, each with Unifont as fallback, default 13. Options:
  - `--ui-size PX` picks the default.
  - `--font-size PX` starts a size of your own, followed by its `--font` and `--bold-font` paths. `--font` without `--font-size` is still one size.
  - `--bold-font` alone replaces the bold face at every built-in size.
- **Protocol 0.13.** `WELCOME` keeps its fields, which describe the default size, so 0.12 clients are unaffected. It then appends the default size and the table: per size, its name, line height, regular chain and bold chain.
- **Clients.**
  - `lk_font_sizes`, `lk_default_font_size`, `lk_line_height_sized` and `lk_text_width_sized`.
  - `lk_text_width`, `lk_text_width_face` and `lk_line_height` measure at the default size.
  - A size's fonts are loaded the first time it is measured, and each file once.
  - A 0.12 server's single chain becomes one size named `LK_FONT_SIZE_FALLBACK` (13).
- **Offline.** `lk_display_offline_sizes` takes a table of sizes and a default. It loads the default at once and the others when first used. `lk_display_offline_fonts` is one size named `LK_FONT_SIZE_FALLBACK`.
- **Not yet:** display lists cannot choose a size (step 3), and CJK and other Unifont fallback text stays at Unifont's 16 px at every size (step 4).

**Tests:**
- **`sizes`** (new):
  - Bad tables are refused: a repeated size, a default not offered, size 0, a missing file. The single-chain shorthand becomes one size named `default_px`.
  - A server given 20, 11 and 13, default 20: the client sees 11, 13 and 20 with the right default and line heights, measures each size exactly as the fonts do (regular and bold), and gets -1 for size 16 or a bad face. A list's text drawn on that server has the ink width of 20 px text, wider than at 13.
  - Offline, out of order: sorted, and a size's files are mapped (`/proc/self/maps`) only once it is measured. Bad offline tables are refused. The single-chain display is one size, 13.
  - The real server binary, run without options and with `--ui-size 20`, offers 11, 13, 16 and 20 with the default 13 or 20, and every size measures in bold.
  - A fake 0.12 server: the client has one size, 13, measuring regular and bold as before.
- **`fonts`:** every size has the same 2875 glyphs, line height and the advance of `M` grow with the size, and bold keeps regular's line metrics. New golden `font_sizes`: one line of Latin, Greek, Cyrillic and kana at each size, regular and bold.
- All 36 tests pass in the normal, ASan and clang builds, and the server-backed tests passed 5 repeats in each.

## Step 3: display list format 4 ✅

**As built:**
- **`FONT_SIZE px`** (op 15, 8 bytes), described under *Display Lists*. `lk_font_size(ctx, px)` emits it; `LK_FONT_SIZE_DEFAULT` (0) returns to the default size, and a size above 255 is an error in the builder.
- **Validator.** `uk_dl_limits` gains the offered sizes (`font_sizes`, `font_size_count`; NULL accepts 1–255) and `default_px`, for the cost of default-size text. `FONT_SIZE` in a list older than version 4 is an unknown command.
- **Replay.** `uk_raster_hooks` gains `font(ud, face, px)`, which returns the text hook's data for a face at a size (NULL skips the text). Without it, sizes are ignored and `ud` / `bold_ud` are used as before.
- **Server.** The hook finds the size's regular or bold chain; the validator gets the configured sizes, so lists can name only those.
- **Protocol 0.14:** servers accept format 4. No message changed.
- **Renamed:** step 2's offline size struct is now `lk_offline_size`, since `lk_font_size` is the command.

**Tests:**
- **`raster`:**
  - Builder: `FONT` alone stays version 3, `FONT_SIZE` makes version 4, and size 256 is refused.
  - Replay: the font hook gets each text's face and size (20 regular, 20 bold, default bold, 16 bold); `FONT` keeps the size and `FONT_SIZE` the face; a NULL from the hook skips the text; without the hook, sizes are ignored.
  - Validator: version 3 rejects `FONT_SIZE`; offered sizes are checked (the error names the right command), 0 is always allowed, and without a list 1–255 pass and 256 fails; a bad command size fails.
  - Cost: size 11 costs as 16 px, 32 px four times as much, and default-size text follows the limits' `default_px`.
- **`sizes`:** on a server offering 11, 13 and 20 (default 20), a list naming 16 is refused with `UK_DL_E_FONT_SIZE`. One list then draws text at the default, at 11, 13 and 20 by name, and bold at the default, each in its own color; every line's ink matches the width the client measures for that face and size and fits its line height.
- **`fuzz`** builds random `FONT_SIZE` commands (any size, or 0) and replays with a hook offering 0, 13 and 20. **`protofuzz`** submits lists with sizes 0, 13, 16 and 200 to a real server.
- All 36 tests pass in the normal, ASan and clang builds, and the server-backed tests passed 5 repeats in each.

## Step 4: the CJK face ✅

**As built:**
- **Source:** Noto Sans CJK JP 2.004, the static Regular and Bold OpenType fonts (Japanese default glyphs, for ideographs that differ by region). Not vendored: `tools/fetch_noto_cjk.cmake` downloads them, pinned by tag and SHA-256, only when regenerating. Their license is in `third_party/noto-cjk/`.
- **Strikes:** prerendered by `ukttfc` at 11, 13, 16 and 20 px in both weights, with Noto Sans's ascent and descent at each size (read from its BDF), so the two faces share a baseline and line height. 42,220 BMP characters each, as decided: no subsetting.
- **Storage:** the 16 BDF and kerning files in `fonts/notosanscjk-strikes.tar.xz` (6.0 MB). CMake unpacks it into the build tree and `ukfontc` compiles it, 16 MB of `.ukf` in all. `ukiyoe_regenerate_cjk_strikes` rebuilds the archive with fixed timestamps; run here, it reproduced the committed file byte for byte.
- **Fallback order** in the server's defaults: Noto Sans, Noto Sans CJK, Unifont; bold Noto Sans and bold Noto Sans CJK first for the bold face. Besides CJK, the many symbols Noto Sans lacks (arrows, circled numbers, ☃) now come at the size from the CJK face, and so does U+FFFD, which stands in for unsupported scripts. Only what neither face has, such as braille, still comes from Unifont at 16 px.
- **Installed** with the other fonts, plus `NotoSansCJK-OFL.txt`.
- **Quality:** good from 13 px up. At 11 px complex ideographs (嶽, 飾) lose detail, and bold more so; **decided:** kept as is, bold included, rather than drawing 11 px bold CJK in the regular weight. Hangul in this font is about 0.92 em wide.
- **Not changed:** the offline widget tests and their goldens still use Noto Sans and Unifont only, as before; step 5 moves them to the server's chains.

**Tests:**
- **`fonts`:** at every size both CJK strikes have 42,220 glyphs and Noto Sans's line metrics; ideographs, kana, the ideographic comma, a fullwidth letter and ☃ advance exactly one em in both weights, within the line height; Hangul is just under an em; braille is not in the face. Through the server's chains: two ideographs are two ems in regular and bold, braille is Unifont's 8 px, an Armenian letter becomes U+FFFD one em wide, and Latin text measures exactly as with Noto Sans alone. The `font_sizes` golden now shows kanji, kana, Hangul, ☃ and braille at each size and weight.
- **`sizes`:** the real server binary's chains include the CJK face: two ideographs measure two ems at every size, regular and bold.
- All 36 tests pass in the normal, ASan and clang builds, and the server-backed tests passed 5 repeats in each. An install puts the eight CJK strikes and their license in `share/ukiyoe/fonts`.

## Step 5: widgets and the server's own UI ✅

**As built:**
- **The server's chrome follows the default size.** `uk_chrome.h` derives every size from the chrome font's line height: title bar = line + 4, its buttons 3 less, resize corners, menu bar = line + 4, menu items = line + 2, taskbar = line + 10, widest task button, smallest client width. **None gets smaller than the 13 px design** (line height 18), so 11 and 13 px draw exactly as before and every existing golden is unchanged; from 16 px up bars, menus and the taskbar grow. Decorations, menus and the taskbar take these sizes (`uk_decor.chrome`, the fonts passed to the menu and taskbar layout); the old constants remain as the design values. The chrome now always uses the default size, and `UK_CHROME_PX` only names the default when the configuration gives none.
- **Widget font sizes** (`lkw.h`):
  - `lkw_widget_set_font_size(w, px)`; 0 inherits. The size used is the nearest ancestor's (the widget's own first), else the application's (`lkw_app_set_font_size`), else the server's default.
  - **Snapping:** a size asked for becomes the nearest the server offers (the smaller on a tie), so lists never name a size the server would refuse. `lkw_widget_font_size` and `lkw_app_font_size` give the size used.
  - **Measuring:** `lkw_widget_text_width(w, face, text, len)`, `lkw_widget_line_height(w)`, and the painter's `lkw_painter_text_width`, `lkw_painter_line_height` and `lkw_painter_font_size`. `lkw_text_width` and `lkw_line_height` still measure at the default size.
  - **Drawing:** before a widget's `draw`, the library sets the list to the widget's size, emitting `FONT_SIZE` only when it differs from what the list is in, and naming the default size as 0. A list all at the default never uses format 4.
  - Every built-in widget measures at its size. The text editor and the list keep widths, so they measure again when their size changes. Check box and radio indicators grow with the line height (13 px at the design size). Message box lines wrap at a width that scales with the application's size.
  - `lkw_app_create_offline_sizes` (offline, several sizes), C++ wrappers (`widget::set_font_size`, `font_size`, `text_width`, `line_height`; `app::offline_sizes`, `set_font_size`, `font_size`, `font_sizes`), and `lk_menus_flags` (with `lk::menus::flags`) to read a menu item's flags back.
- **Gallery:** the radio group that only reported Small/Medium/Large now offers one choice per size the server has ("13 px text") and sets the application's size; the list and editor views keep showing as many lines at every size. The heading shows 浮世絵 in bold.
- **Demo:** Notes has a View menu, one radio item per size (Ctrl+1…), which sets the editor's size alone.
- **Offline tests use the server's chains:** the gallery and demo goldens are drawn by `tests/golden_render.c` with Noto Sans, Noto Sans CJK and Unifont at all four sizes, replaying `FONT_SIZE` through the raster font hook, as the server does. The unit tests that rely on Unifont's fixed 8 px advances keep it.

**Tests:**
- **`fonts`:**
  - Chrome: the design values at 13 px and below; at 20 px every size is larger and follows the line height; a frame and its client area convert both ways; the title bar buttons, the taskbar and menu items hit where they are drawn. New golden `chrome_20`: a window with a menu bar, an open menu with CJK, and the taskbar, at 20 px.
  - Widget sizes: a size on a box reaches its children and not their siblings; 17 and 18 snap to 16, 255 to 20 and 1 to 11; widths and line height are the size's (two ideographs 32 px at 16); a child's own size wins over its parent's. A list at the default names no size and is older than format 4; with sizes it switches exactly at each change (16, 20, then 0 for the default), and the application's size reaches only widgets that set none.
- **`gallery`:** the size group offers the four sizes with 13 chosen; arrows set the application to 16 and 11 px, and the heading measures at it. A second gallery opened at 20 px is over 100 pixels larger each way. New golden `gallery_20`; `gallery` changed only for the size labels and the CJK heading.
- **`demo`:** View > 20 px sets the editor's size while the window stays at 13, ticks the item, and makes the list name a size the server must offer; the application's size reaches the rest but not the editor; View > 13 px goes back to a list naming no size. New golden `demo_notes_20` (the note rewrapped at 20 px).
- All 36 tests pass in the normal, ASan and clang builds; the server-backed tests, the gallery and the demo passed 5 repeats in each.

## Step 6: Unifont's upper planes and the documentation ✅

**As built:**
- **Source.** GNU publishes Unifont's upper planes only as `.hex` and OpenType, so `unifont_upper-18.0.02.hex` is vendored from the signed `unifont-18.0.02.tar.gz` (signature checked with the same key as the BMP font; hashes in `third_party/README.md`). The vendored combining list already covers every plane.
- **`ukfontc` reads `.hex`** as well as BDF: lines `XXXX:bitmap`, 16 rows of 8 or 16 pixels, as whole cells with Unifont's line metrics (ascent 14, descent 2, as its BDF has). Malformed lines are refused.
- **`unifont-upper.ukf`**: 65,115 glyphs in planes 1, 2, 3 and 14 (3.0 MB, installed). It is **last** in the server's default chain at every size, after Unifont's BMP font; the private-use planes are not included.
- **The layout's allow-list** reaches beyond the BMP for scripts and symbols that need no shaping: Linear B, Aegean numbers and ancient symbols (with the Phaistos Disc's mark), Old Italic, Gothic, Deseret, Mathematical Alphanumeric Symbols, U+1F000–U+1FBFF (game symbols, enclosed forms, pictographs, emoji, arrows, legacy computing) and planes 2 and 3 (the CJK extensions). Before, every character outside the BMP became U+FFFD whatever the fonts had.
- **Variation selectors are skipped** (U+FE00–FE0F, U+E0100–E01EF). As combining marks outside the allow-list, they used to turn their cluster into U+FFFD, so an emoji followed by U+FE0F was drawn as �. No font here has the variants they select.
- **Emoji** are Unifont's monochrome glyphs, one per code point: ZWJ sequences, skin tone modifiers and flags are not joined.
- **Documentation.** `fonts/README.md` now describes every face, the fallback chain, what the layout can draw and the licenses; `third_party/README.md` records the upper planes' provenance; the README describes the fonts and both regeneration targets.

**Tests:**
- **`text`:** a hand-made `.hex` font (8 and 16 pixel cells, a combining mark) compiles to the right metrics, bitmaps and mark. `unifont-upper.ukf` has 65,115 glyphs: Linear B is 8 wide; an emoji, a CJK Extension B ideograph and a variation selector are 16 wide; a plane 1 mark has no advance; private use is absent. Chained after the BMP font, an emoji with U+FE0F and an ideograph with U+E0100 measure as the base alone, Phoenician (right-to-left) is U+FFFD, and Extension B plus a mathematical bold A measure 24.
- **`ukfontc_bad_hex`** (new): `ukfontc` fails on a malformed `.hex`.
- **`sizes`:** the real server binary's chains end with the upper planes: Linear B and an emoji measure 8 + 16 at every size, and the emoji 16 in bold.
- **`fonts`:** the chains as the server builds them, the bold chain ending with both Unifont fonts. The `font_sizes` golden adds Linear B, a mathematical bold A, an emoji with U+FE0F and an Extension B ideograph at each size and weight. The gallery and demo goldens use the same four-font chain, unchanged.
- The BMP `unifont.ukf` compiles byte for byte as before. All 37 tests pass in the normal, ASan and clang builds, and the server-backed tests passed 5 repeats in each.

# Milestone 5: the toolchest and the file manager ✅

**Done when:**
- an IRIX-style toolchest at the top-left of the desktop opens menus read from a `chestrc` file and starts programs from them;
- a file manager built on the widget library browses folders in icon and list views, opens files by type, and copies, moves, renames and trashes them;
- both work at every font size, from the mouse and from the keyboard, with goldens and end-to-end tests.

**Decisions:**
- **The toolchest is part of the shell, in the server**, drawn on the root window like the taskbar and opening its menus with the server's menu engine. Applications cannot run commands through the server: only the user's own `chestrc` can.
- **Placement, IRIX-style:** a small panel at the top-left of the desktop, one title per entry of the top menu, stacked vertically; each title opens its menu to the right. It is on the root window, so windows can cover it. New windows are placed clear of it, but the work area does not exclude it, since maximized windows and moved windows may cover it.
- **`chestrc` is an IRIX-like subset**, so most old IRIX files work:
  ```
  Menu ToolChest
  {
      "Desktop"      f.menu Desktop
      "Applications" f.menu Apps
  }
  Menu Apps
  {
      "Files"        f.exec "ukiyoe-files"
      "Gallery"      f.checkexec "ukiyoe-gallery"
      ""             f.separator
      "Log Out"      f.quit
  }
  ```
  - Functions: `f.exec` runs a command through `/bin/sh -c`; `f.checkexec` does the same, but its item is disabled when the command's first word is not found on `PATH`; `f.menu` opens a submenu; `f.separator`; `f.title` is a disabled heading; `f.quit` ends the session after a question; `f.restart` reloads the file.
  - Other IRIX `f.` functions are accepted and shown disabled, with a warning in the log, so a 4Dwm file still loads.
  - `&` marks a mnemonic, as in application menus. `#` starts a comment.
  - It is read from `$XDG_CONFIG_HOME/ukiyoe/chestrc` (default `~/.config`), else the installed default (then a built-in copy of it), or from `--chestrc PATH`. A file with errors is reported with line numbers, and the previous menus, or the default ones, are kept.
  - The limits are the menu engine's: 64 menus, 1024 items, 4 levels.
- **Starting programs:** `fork` and `execve` of `/bin/sh -c COMMAND` (not `posix_spawn`: some target platforms do not conform to POSIX.1-2008, so nothing newer than POSIX.1-2001 is assumed) in a new session (`setsid`), in the home folder, with `UKIYOE_DISPLAY` set to the server's socket, a clean signal mask and default handlers, and no descriptors of the server's. Children are reaped through the event loop.
- **The file manager is a client**, `ukiyoe-files [FOLDER]`, on the widget library; it runs commands itself, as any client may.
  - **One window per folder**, browser-style: Back, Up and a path field move the window to another folder; Open in New Window keeps both.
  - **Two views,** switched from the View menu: an icon view (an icon grid, IRIX fm-like) and a list view (name, size, modified, type; sortable by column).
  - **Icons are original**, designed for Ukiyo-e as bitmaps in the source (folder, document, text, image, program, archive, link badge, trash, empty and full); nothing is copied from IRIX. 32 px in the icon view, 16 px in the list view.
  - **File types** come from a `filetypes` file (in the same places as `chestrc`): rules by folder, executable or name pattern give a label, an icon and an open command (`%f` is the path). `ukiyoe-open FILE...` opens files the same way, for `chestrc` and scripts.
  - **Delete moves to the freedesktop Trash** (`$XDG_DATA_HOME/Trash`: `files/` and `info/*.trashinfo`), so other desktops' trash cans see it. A Trash window restores or empties. Files on another file system than the home folder's cannot go to the home Trash; they are deleted permanently, after a question that says so.
  - **Copy, cut and paste** put the paths on the clipboard as `file://` URIs, one per line, so they paste as text elsewhere. Long copies run in steps from a timer, with a progress window that can cancel; name clashes ask Replace, Skip or Keep Both.
  - **Changes** made by other programs are picked up by checking the folder's modification time every two seconds while the window is open: portable to the BSDs and Belka, with no new event-loop hooks.
- **Not in this milestone:** drag and drop (there is no protocol for it yet), desktop icons (the design has none), thumbnails, and search.

**Proposed steps:**
1. **Starting programs from the server:** spawning, the environment, reaping, failures logged. Tests run commands that leave marks in a temporary folder.
2. **`chestrc`:** the parser (pure code with line-numbered errors, every function, limits, unknown functions disabled), the installed default, reloading. Unit and fuzz tests.
3. **The toolchest:** layout, drawing and hit testing on the root at the chrome size, menus from the engine, the keyboard (**Alt+F1** opens it, as a global shell binding), window placement clear of it, `f.quit` with a question. Goldens at 13 and 20 px; an end-to-end test that runs a command from a menu.
4. **Widgets for the file manager:** an icon view (grid flowing to the width, selection with click, Ctrl, Shift and a rubber band, keyboard movement, renaming in place) and a table (columns with a header, sorting, the list's selection rules). Goldens and keyboard tests.
5. **File types and icons:** the `filetypes` parser and its default, the icon set, `ukiyoe-open`. Tests.
6. **Browsing:** `ukiyoe-files` with both views, menus, navigation, opening by type, hidden files, refreshing. Goldens at 13 and 20 px, and an offline test over a temporary folder tree.
7. **File operations:** New Folder, Rename, Copy/Cut/Paste, Duplicate, Move to Trash, the Trash window (Restore, Empty), progress and clashes. Tests against temporary folders, including a fake Trash and a second file system where available.
8. **Putting it together:** the default `chestrc` (Files, Home, Trash, the demo programs, Log Out), the installed files, `docs/DESKTOP.md` (using the desktop; `chestrc` and `filetypes` references) and this plan.

## Step 1: starting programs from the server ✅

**As built:**
- **`uk_spawn(command, display)`** (`src/server/uk_spawn.c`, since step 5 `src/common/uk_spawn.c`) forks and execs `/bin/sh -c COMMAND`, using only POSIX.1-2001 (`_POSIX_C_SOURCE 200112L`). The child makes only async-signal-safe calls: `setsid()`; an empty signal mask and `SIG_DFL` for every signal up to 64 (but KILL and STOP); `/dev/null` as standard input; descriptors from 3 up to `sysconf(_SC_OPEN_MAX)`, at most 4096, closed; `chdir` to `$HOME`, read before the fork (with no `HOME`, or if the `chdir` fails, it stays in the server's folder); and an environment built before the fork, the server's own with `UKIYOE_DISPLAY` replaced by the socket path. Standard output and error stay the server's, so programs' messages reach its log.
- **Failure to exec** comes back through a close-on-exec pipe: the child writes `errno` and exits 127; the parent reaps it and returns -1 with that `errno`. A command the shell cannot find is not a failure to exec: it ends with status 127.
- **The server keeps its children** (`uk_server_spawn`, at most `UK_CHILDREN_MAX` = 256, with the start of each command for the log). There is no `SIGCHLD` handler: every loop iteration calls `waitpid(pid, WNOHANG)` for each child, and the wait is capped at one second while any are running. A child that exits 0 ends quietly; status 127 is logged as "command not found", another status as "exited with status N", a signal as "was killed by signal N". Children are not stopped when the server exits: they run in their own sessions.
- **`--exec COMMAND`** (repeatable, up to 32) starts commands once the server is listening, so they can connect at once. It is the way to start a session's programs until the toolchest exists, and it is how tests start clients.

**Tests:**
- **`spawn`** (new): `uk_spawn` refuses an empty command and a missing display; `UKIYOE_DISPLAY` is replaced (a path with a space) and appears once; the command runs in `$HOME` (and in the caller's folder with `HOME` unset or missing); standard input is at end of file; quoting survives `sh -c`. On Linux, through `/proc`: the child leads its own session, its standard input is `/dev/null`, it has only descriptors 0–2 although the test leaks one without close-on-exec, and a program it execs has no blocked or ignored signals although the test blocks `SIGUSR1` and ignores `SIGPIPE` and `SIGINT`. Exit statuses 3 and 127 come back. Then the real server is started headless with four `--exec` commands: one leaves a mark, the gallery's self-test connects through `UKIYOE_DISPLAY` and passes, `exit 3` and a missing command are logged as such, no zombies remain, and the server exits cleanly on `SIGTERM`.
- All 38 tests pass in the normal, ASan and clang builds; the server-backed tests and `spawn` passed 5 repeats in each.

## Step 2: the chestrc parser ✅

**As built:**
- **`uk_chestrc.c`** parses a chestrc into the menu engine's own structures: `uk_chest_top()` is a `uk_menu` ready to draw, each item's id (1..) names its action (`uk_chest_get_action`: the function, the command, the line). Pure code but for the file reading and `f.checkexec`.
- **Syntax, mwm/4Dwm-compatible:**
  - `Menu NAME` with `{` on the same or the next line, `}` alone.
  - An item is a label, then an optional `_X` mnemonic and an accelerator, then the function. A label is a quoted string, a bare word, or `no-label`. The accelerator is ignored with a warning, since the toolchest has none.
  - `&` marks the mnemonic letter (`&&` is a literal `&`). An mwm `_X` is used when there is no `&`.
  - Lines starting with `#` or `!` are comments, and `#` after a token ends the line. A trailing `\` joins the next line. CRLF is accepted. In quoted strings `\"` is a quote and `\\` a backslash.
  - `Keys` and `Buttons` sections, from a `.4Dwmrc`, are skipped with a warning.
- **Functions:**
  - `f.exec`, `f.checkexec` (and their `.sh` forms) take one quoted string or the rest of the line. `! command` is shorthand for `f.exec`.
  - `f.menu NAME`, `f.separator`, `f.title` (disabled), `f.quit` (and `f.quit_mwm`), `f.restart`, `f.nop` (disabled).
  - Any other `f.` function is a disabled item, with a warning.
- **Errors refuse the file; warnings do not.** Both carry line numbers. Joined lines take their first line's number; line 0 is the file as a whole.
  - Errors: no `ToolChest`; an undefined, duplicate, empty or unclosed menu; a menu containing itself (at any depth, used or not); nesting deeper than 4 under the top (the top is not a level, as a menu bar is not); an unclosed quote; an item with no function; a missing command or menu name; text after a quoted command; control characters or invalid UTF-8 in a label (control characters but tabs in a command); a NUL byte.
  - Limits: 64 menus, 1024 items, labels of 255 bytes once `&` is removed, commands of 4096 bytes, lines of 8192 bytes, names of 128 bytes, files of 1 MiB.
  - Parsing goes on after an error, so every error is reported, up to 20 and then "too many errors". Unused menus are a warning.
- **`f.checkexec`** (`uk_chest_check_exec`): the item is enabled when the command's first word is an executable regular file. Leading `NAME=value` words and `exec` are skipped, and quotes are removed. A word with a `/` is checked as a path; otherwise it is looked up on `PATH`, where an empty entry is the current folder. It is checked on loading; step 3 checks again whenever a menu opens.
- **Loading** (`uk_chest_load`):
  - The order: `--chestrc PATH`, else `$XDG_CONFIG_HOME/ukiyoe/chestrc` (`~/.config` when `XDG_CONFIG_HOME` is unset or relative); then the installed `share/ukiyoe/chestrc`; then the built-in default.
  - A missing user or system file is skipped silently; a missing `--chestrc` file is an error.
  - When a file fails and menus are loaded, they are kept ("keeping the menus as they were"). Otherwise the next file in the order is tried.
  - **The default** is `data/chestrc`, with Desktop (Home Folder, Reload Toolchest, Log Out...) and Applications (Demo, Widget Gallery, Hello). It is embedded at build time by `tools/embed.cmake` (a byte array, portable to any C compiler) and installed as `share/ukiyoe/chestrc`, so the two cannot differ.
- **The server** loads the menus at start-up (`chestrc_path`, `chestrc_system` in its configuration), logs problems as `path:line: error|warning: message` and where the menus came from. `uk_server_reload_chest()` is what `f.restart` will call.
- **`ukiyoe --chestrc PATH`** chooses the file. **`ukiyoe --check-chestrc PATH`** reports a file's problems in the same form and exits 0 if the server would load it.

**Tests:**
- **`chestrc`** (new):
  - The built-in default equals `data/chestrc` byte for byte and loads with no messages, with the expected menus, mnemonics and actions.
  - A 4Dwm-style file exercises every piece of syntax above, with exactly the expected six warnings at their lines.
  - 29 broken files each give their error at the right line. Errors after the first are still reported, and 40 bad lines give 20 errors and "too many errors".
  - Each limit is accepted at its value and refused one past it: nesting, menus, items, label, command and line length.
  - `f.checkexec` handles paths, `PATH` lookup, assignments, `exec`, quotes, non-executable files and folders, an empty `PATH` and the current folder.
  - The load order: the built-in, then the system file, then the user's; a broken file kept or skipped; an explicit path missing; a folder; a file too large; `$PATH` checked on loading.
  - A headless server loads `--chestrc`, reloads a changed file, and keeps its menus when the file breaks.
  - `--check-chestrc` gives exit status 0 on the default and 1 with exact messages for a broken file or a missing one.
  - 30,000 fuzzed files: mutations of the default and of a rich file, plus token soup (about 6,800 accepted). The parser must not fault under ASan, and every accepted file meets the menu engine's invariants (labels, mnemonics, depth, ids, commands).
- All 39 tests pass in the normal, ASan and clang builds; the server-backed tests, `spawn` and `chestrc` passed 5 repeats in each.

## Step 3: the toolchest ✅

**As built:** see *Toolchest implementation* under the Desktop Shell.
- The panel, its layout, hit testing and drawing are pure functions in the menu engine (`uk_toolchest_box`, `_title_box`, `_title_at`, `_draw`), sharing its label drawing (mnemonics underlined, disabled text etched).
- The server adds a menu source (`MENU_CHEST`) beside window, bar, pop-up and window-list menus. The toolchest's menus are the chest's own `uk_menu`s, so they nest, flip and take keys exactly as other menus do. Reloading closes any open toolchest menu first, since it points into the menus being replaced.
- **The dialog** became general: `uk_dialog_text` (heading, two lines, two buttons) and sizes from the chrome font. The "not responding" dialog is the same pixels at 13 px.
- A command started from the toolchest gets `UKIYOE_DISPLAY` and the rest of step 1's environment, so programs find the server.

**Tests:**
- **`toolchest`** (new) runs a real headless server driven from the test thread, with a chestrc of every kind of item and a client on a second thread.
  - **Placement:** a new window opens 16 px right of the panel, checked by clicking where its client area must be.
  - **Goldens:** `toolchest` (13 px: the panel, the window, the Desktop menu posted with a click and its submenu open, disabled items) and `toolchest_20` (the same menus opened from the keyboard at 20 px).
  - **Running commands:** from a submenu, from a panel button (acting on release, and not when dragged off), and by dragging from a button into its menu. Disabled buttons, disabled items, titles and the separator do nothing.
  - **The keyboard:** Alt+F1 then Return or a mnemonic; Right, Left and Down; into a submenu.
  - **Covering:** a window dragged over the panel takes the click there.
  - **End to end:** the gallery, started from the Applications menu, connects through `UKIYOE_DISPLAY` and passes its self-test.
  - **Reloading:** picks up a new button; a broken file keeps the menus.
  - **Log Out:** canceled with a click and with Escape, then confirmed with Return, which ends the server's loop. The `toolchest_quit_20` golden shows the dialog at 20 px.
  - **Turned off:** nothing is drawn and Alt+F1 does nothing.
- The existing goldens are unchanged. Servers built from `uk_server_config` have no toolchest unless they ask for one, so the window positions in earlier tests stay as they were.
- All 40 tests pass in the normal, ASan and clang builds; the server-backed tests, `spawn`, `chestrc` and `toolchest` passed 5 repeats in each.

## Step 4: icon view and table widgets ✅

**As built** (`src/widgets/lkw_views.c`; documented in docs/WIDGETS.md):
- **Images:** `lkw_image` holds copied pixels and a mask.
  - It is uploaded with `lk_bitmap_create` on first draw. A failed upload is remembered and not retried, so the widget draws without the image.
  - Offline, an image takes a fake handle at creation. `lkw_app_offline_bitmap` returns its pixels, so goldens rasterise it through the server's own bitmap path (`golden_render.c` now passes a bitmap hook).
  - The app frees its images before disconnecting.
- **Icon view:** cells are 5 x max(line height, 18) wide, with a 32 px icon slot and two label lines.
  - Wrapping is cached per font size and width.
  - Layout is height-for-width, as in the editor: a width that changes the column count asks for another layout pass.
  - Drawing covers only the visible cells.
  - The rename editor is an ordinary text field child. A new private hook (`lkw__text_field_filter`) lets the view see its Return, Escape and focus-out first. The field is a little wider than the cell and kept inside the view.
  - The slow-click rename waits 500 ms on a timer, so a double-click can still open the icon.
  - A key with no cursor yet moves to its own target, clamped: End goes to the last icon, the arrows to the first.
  - Scrolling into view includes the grid's margin, so Home shows the first row from the top.
- **Table:** row height is max(line height + 4, 18) and the header is line height + 6.
  - The header is drawn at the top of the viewport, over the rows scrolled under it.
  - The sort is a stable merge sort by key, then by text, ignoring case and comparing numbers by value. Rows without a key go after those with one.
  - The cursor and anchor are found again by each row's sequence number after a sort.
  - Scrolling a row into view leaves room for the header above it.
  - A header click sorts on release, and only if the pointer is still on the same title.
  - `lkw_table_columns` was added for the C++ binding.
- **C++:** `lkw::image` (a handle), `lkw::icon_view` and `lkw::table`, with `std::function` callbacks for context, rename and sort.

**Tests:**
- **`views`** (new, offline):
  - **Images:** size limits and missing pixels.
  - **The icon grid:** rows and columns, flowing to a wider window, the two-line label with an ellipsis, and hit testing.
  - **Selection:** click, Ctrl, Shift and empty space; double-click against two slow clicks; every key, including Ctrl+Space and Ctrl+A. End scrolls and Home scrolls back to 0.
  - **The rubber band:** growing and shrinking, Ctrl toggling, Shift adding.
  - **Renaming:** none without a callback. F2 with Return accepts; a refused name is kept back; Escape cancels; unchanged names are not asked about; clicking elsewhere commits. A slow second click on the label renames after the pause, but a double-click opens instead and a slow click on the icon does nothing. Clearing the view while renaming is safe.
  - **Context presses** on a selected icon, an unselected one and empty space.
  - **The table:** columns and the header, selection, and sorting by text (numbers by value), by key both ways (stable from the previous order) and back to the order added. A header click sorts and a second reverses; a press dragged off the title does nothing. Also cell changes, Ctrl+A, double-click, context, single selection, and Page keys keeping the cursor row clear of the header.
  - **Wrong classes** are refused.
  - **Goldens:** `views_icons`, `views_icons_20`, `views_rename`, `views_table`, `views_table_sorted`, `views_table_20` and `views_table_scrolled`. The last shows the header over scrolled rows.
- **`gallery`** checks the C++ binding: an image, icon view keys and renaming, a table sorted from its header, and its tags.
- All 41 tests pass in the normal, ASan and clang builds; the server-backed tests passed 5 repeats in each.

## Step 5: file types and icons ✅

**As built:**
- **`src/desktop/`** is a static library, `ukiyoe_desktop`, shared by `ukiyoe-open` and the coming file manager. It is not installed.
- **`ukd_filetypes`:** a `filetypes` file is a list of `Type NAME { ... }` blocks.
  - Each block has `Kind` (file, program, folder, special or any), `Name` patterns, `Label`, `Icon` and `Open` (`%f` is the path, quoted for the shell).
  - A file's type is the first block whose Kind and Name match it.
  - The parser is pure. Errors carry line numbers and refuse the whole file; warnings (an unknown icon) do not.
  - Several files can be read into one set, in order: the user's file (`$XDG_CONFIG_HOME/ukiyoe/filetypes`) comes before the default, so its types win.
  - The default is the installed `share/ukiyoe/filetypes`, else a copy built in from `data/filetypes`, which is embedded like the chestrc.
  - Name patterns use a small glob matcher of its own, with `*`, `?`, sets, ranges and escapes, matching letters in either case. `fnmatch` has no portable case folding.
  - When nothing matches, the fallbacks are Folder, Special file or Document, with no command.
  - `ukd_file_kind_of` follows links and also reports whether the path is a link, for the badge.
- **The default types:** Folder (opened with `ukiyoe-files`), Program (any executable), Text (opened with `ukiyoe-demo`), Image, Archive, Special file and Document. The demo now takes a file to open in Notes.
- **Icons (`ukd_icons`):** eight original pictures (folder, document, text, image, program, archive, empty and full trash) at 32 and 16 px, plus a link badge at 11 and 7 px.
  - They are character bitmaps in the source, one character per pixel and a palette of named colors, so they can be read and changed in place.
  - `ukd_icon_paint` fills the pixels and mask that `lkw_image_new` takes.
- **`ukiyoe-open`:**
  - `ukiyoe-open [--filetypes PATH] FILE...` makes each path absolute (the command runs in the home folder), finds its type and starts the command detached.
  - `--type` prints the type instead of opening the file; `--check PATH` checks a filetypes file.
  - It exits with 1 if any file could not be opened, and 2 for bad arguments.
- **Starting programs moved to `src/common/uk_spawn.c`,** so clients can use it too:
  - With a NULL display, the environment is passed through unchanged.
  - The new `uk_spawn_detached` forks twice, so a program with no event loop leaves no child to reap. A failed exec still comes back through the pipe.

**Tests:**
- **`filetypes`** (new):
  - **Parsing:** every keyword and default, escapes, joined lines, comments, an unknown icon (a warning), and types from a second file coming after.
  - **Errors:** each one with its line number, the cap on errors, a NUL byte, over-long lines and values, the type limit. A failed file adds nothing.
  - **Patterns:** a table of glob cases.
  - **Matching:** by kind (a program also matches "file", in order), the fallbacks, and the kinds of real files: plain, executable, folder, fifo, a link to a folder, a broken link, missing.
  - **The built-in default:** parses with no messages, and common names get the expected types.
  - **Loading:** the built-in alone; user then system; a broken system file falls back to the built-in; a broken user file is skipped; a missing `--filetypes` is reported.
  - **Open commands:** quoting of `'`, spaces and `$(...)`, `%%`, the path added when there is no `%f`, and no Open.
  - **Icons:** every row of the art is the right length and uses only palette characters; names round-trip; the badge only changes its corner. The `icons` golden shows every icon at both sizes, with and without the badge.
  - **`ukiyoe-open` end to end:** an awkward name that would run a command if it were not quoted; a relative path; `--type`; failures that still open the remaining files; usage; `--check` on clean, broken and missing files; a broken `--filetypes`.
  - **A fuzzer:** random pieces of syntax and mutations of the default.
- **`spawn`** adds checks for a NULL display and for detached commands (run, not our child, nothing to reap).
- All 42 tests pass in the normal, ASan and clang builds; the server-backed tests and `filetypes` passed 5 repeats in each.

## Step 6: browsing ✅

**As built** (`src/desktop/ukiyoe_files.c`, the `ukiyoe-files` program):
- **Windows:** one process, one window per folder; it ends when the last window closes. `ukiyoe-files [--display NAME] [--filetypes PATH] [FOLDER...]` opens a window per folder, the home folder by default; a FOLDER that is a file opens its folder with the file selected. Options may come after the folders.
- **The window:** Back and Up buttons and a path field above, the view, and a status line ("11 items (1 hidden)", "2 of 11 selected").
  - **The icon view** shows 32 px icons, **the list view** a table of Name (with a 16 px icon), Size, Modified and Type, sorted from its header. Both views are kept filled, and the one shown is switched with View > As Icons / As List. The selection carries over between views, and the list's sort carries over across refreshes and hidden files.
  - **Order:** folders first, then names ignoring case, with runs of digits compared by value ("file2" before "file10").
  - **Labels:** names that are not valid UTF-8, or that hold control characters (C0, DEL, C1), are shown with U+FFFD in their place. The real name is still used to open the file.
  - **Hidden files** (names starting with '.') show only with View > Show Hidden Files; otherwise the status line counts them.
  - **Types and icons** come from step 5: each entry's type is matched by name and kind (folder, program, file, special; links followed, and a broken link is special), with the link badge on links. Each icon image is made once per app.
- **Menus:**
  - File: New Window, Open, Open in New Window, Close, Quit.
  - Edit: Select All.
  - View: As Icons, As List, Show Hidden Files, Refresh.
  - Go: Back (Alt+Left), Up (Alt+Up), Home Folder (Alt+Home), Location (Ctrl+L focuses the path field).
  - Pop-up menus: on an item, Open and Open in New Window; on empty space, the view choices and Refresh.
  - Items are disabled when they cannot act (Open with nothing selected, Back with no history, Up at `/`). Select All selects the field's text when the field has the focus.
- **Moving between folders:**
  - Paths are kept absolute and resolved lexically, so Up from a link to a folder goes to the link's own folder. `~` in the field and in arguments is the home folder, and the field and title show it as `~`.
  - Back keeps 64 folders. Up and Back select the folder they came out of.
  - A folder that cannot be read leaves the window where it was, with an error box naming it and the reason; a bad path typed in the field is put back.
- **Opening:**
  - Return or a double-click opens the selection. A single folder moves the window; several folders, or Open in New Window, give each its own window, with the view settings of the window it came from.
  - Files run their type's Open command (step 5's quoting) with `uk_spawn_detached`, passing `--display` on as `UKIYOE_DISPLAY`.
  - Files whose type has no command are named together in one warning box. A command that cannot start gives an error box.
- **Changes:** every 2 s each window checks its folder with `stat`. It reads the folder again when the modification or change time, the inode, the link count or the size differ. It also reads it again while the modification time is within 2 s of the last read, since a change in the same second leaves the time as it was.
  - A new listing is shown only if it differs (names, kinds, sizes, times, types), keeping the selection by name and the scroll position.
  - If the folder is removed, the window moves to the nearest folder above it that exists, and says so in the status line.
  - A file whose own size or time changes without the folder changing shows the change on the next folder change or Refresh.
- **`--selftest FOLDER`** opens the folder against a real server, compares the listing with `readdir`, switches views, shows hidden files and closes.

**Tests:**
- **`files`** (new, offline). It builds a temporary tree with HOME pointing at it, includes the program with `FILES_NO_MAIN`, and replaces the command runner with a hook.
  - **Helpers:** path resolution (`.`, `..`, `~`, `~user` kept as a name, doubled slashes), the `~` shown path (a folder that only shares a prefix with the home folder is not shortened), name order, sizes and the U+FFFD replacement.
  - **The listing:** order, counts, hidden files, kinds, types and links (a fifo, a link to a file, a broken link, an executable), the list's cells, and the title, field, status and menu states.
  - **Goldens:** `files_icons` and `files_list` at 13 px, and `files_icons_20` and `files_list_20`.
  - **Opening:** the exact quoted commands from Return and from the menu with two selected; a warning naming the files no command opens; an error for a command that cannot start; nothing with no selection.
  - **Moving:** double-click into a folder, Back and Up selecting where they came from, the Up button, `/` with Up disabled, Home. The path field with `~`, `..` and relative paths; a missing folder, a file and an unreadable folder give errors and leave the window where it was.
  - **Windows:** Open in New Window inheriting the list view, New Window, Close, several folders opened at once, Quit closing all.
  - **The selection and sort kept** across views and hidden files. Context presses on an item and on empty space.
  - **Changes:** nothing read again when nothing changed; a new file appears within one check; a removal in the same second is still seen; Refresh; a removed folder moves the window up.
  - **Odd names** (invalid UTF-8 and a control character) show valid UTF-8 labels. Arguments: a file, relative paths, `~` and a missing name.
- **`files_e2e`** (new) runs `--selftest` on `data/` against a headless server.
- All 44 tests pass in the normal, ASan and clang builds; the server-backed tests, `filetypes` and both `files` tests passed 5 repeats in each.

## Step 7: file operations ✅

**As built:**
- **`ukd_fileops`** (`src/desktop/ukd_fileops.c`) is the engine, pure POSIX.1-2001 and free of the toolkit. A job copies, moves, deletes, moves to the Trash or restores a list of paths, in steps of about `budget` bytes, so a program with an event loop can show progress and cancel.
  - **Measuring first:** a job walks what it will do (bytes and items) in steps, so its progress is a fraction of the whole. Moving to the Trash and restoring are renames and count items only.
  - **The work** is a stack of tasks: a folder's children are pushed after its own task. Folders are made `0700` and get their mode and times once their contents are done, so read-only folders copy. Files keep their mode (without set-id bits) and times. Links are copied as links and fifos made again; other special files are reported, not copied.
  - **A move** is a `rename`. Across file systems (`EXDEV`) it is a copy, then the original is deleted only if all of it was copied; otherwise it is kept and an error says so.
  - **Deleting** gives a read-only folder its owner's rights back so it can be emptied.
  - **Clashes** concern only the items named, not what is inside folders. When a destination exists the job stops in `UKD_JOB_CLASH` until the caller answers:
    - Replace deletes what is there first; it is refused when that would delete the item's own folder.
    - Skip leaves it.
    - Keep Both names the new item like "notes copy.txt", then "notes copy 2.txt" (a folder: "Sub copy").
    - An answer can hold for the rest. Copying an item onto itself keeps both without asking; moving it onto itself does nothing.
  - Copying or moving a folder into itself is refused.
  - **Errors** never stop a job: each is kept as "path: reason" (100 kept, all counted) and marks its item as not done.
  - **Canceling** removes the file being copied; what was finished stays.
  - **Results:** each path's final place, so the caller can select what was pasted.
- **The Trash** is the freedesktop.org one in the home folder: `$XDG_DATA_HOME/Trash` (`~/.local/share/Trash`), `files/` and `info/NAME.trashinfo`, made `0700` when needed.
  - Each item first reserves its `.trashinfo` with `O_EXCL`, under a free name ("notes.txt", "notes.txt.2"...). The file holds the path, escaped as a URL, and the local deletion time. Then the item is renamed into `files/`.
  - Only items on the Trash's file system can go there (`ukd_trash_check`, by device); neither the Trash nor a folder holding it can.
  - Restoring renames the item back, making missing folders on the way, and removes its `.trashinfo`. A taken name is a clash, as when pasting. An item without information cannot be restored.
  - Listing reads each item's `.trashinfo` and ignores malformed lines.
- **URIs:** `file://` with everything but letters, digits and `-._~/` escaped. Parsing takes `text/uri-list` text (comments, CRLF) and absolute paths typed as text; other lines are ignored.
- **`lkw_clipboard_set` and `lkw_clipboard_get`** are now public in the widget library (and `window::set_clipboard`, `clipboard` in C++). They were the text widgets' private calls.
- **In `ukiyoe-files`:**
  - **Edit menu:** Cut, Copy, Paste, Duplicate (Ctrl+D), Rename (F2), Move to Trash (Delete), Delete Permanently (Shift+Delete) and Select All. **File** has New Folder (Ctrl+Shift+N); **Go** has Trash. Each pop-up menu has the commands that fit.
  - **The clipboard** holds the selection as `file://` lines, so it pastes as text elsewhere.
    - Paste moves the files if the clipboard still holds exactly what this program last cut, and copies them otherwise. A cut is used once.
    - Paste goes into the window's folder, and the pasted items are selected.
    - While the path field has the focus, Cut, Copy, Paste, Select All and Delete go to the field.
  - **Renaming:** in the icon view it is done in place. In the list view a small dialog opens, with the name selected up to its extension.
    - A name that is empty, holds a '/', is "." or "..", is longer than 255 bytes, or is taken is refused, with the reason in the status line. The in-place edit then ends with the old name; the dialog stays open and shows the reason.
    - The window reloads on the next turn of the loop, since the view is still renaming when it asks.
  - **New Folder** makes "New Folder" (or "New Folder 2"...) and starts renaming it.
  - **Operations** run one at a time.
    - The first sixteen steps of 256 KB run at once, so small operations finish before the command returns. The rest run sixteen steps every 10 ms.
    - After 500 ms a progress window shows what is happening, the current file and a bar; its Cancel button, Escape or its close button cancel.
    - A clash asks in a "Name Taken" dialog: Replace, Skip, Keep Both (the default) or Cancel, with "Do the same for the rest" when there are more items.
    - When an operation ends, every window reads its folder again and the results are selected. Errors are listed, three at most, in one box.
    - Dialogs that can outlive their operation hold a link the operation clears when it ends.
  - **Move to Trash** splits the selection by file system. Items on another file system than the Trash's are named in a question: Yes deletes them permanently once the rest has gone to the Trash; No leaves them.
  - **Delete Permanently** asks first.
  - **The Trash window** (Go > Trash, `ukiyoe-files --trash`; one per program) is a list window on `files/`.
    - Its heading shows a full or empty trash can, with Restore and Empty Trash buttons.
    - The list's columns are Name, Original Location (as `~/...`), Deleted and Type. Hidden names show.
    - Opening an item only says to restore it. Delete Permanently removes an item and its information. Empty Trash asks, then deletes everything in `files/` and `info/`, stray information files included.
    - A Trash removed behind the window's back is made again.

**Tests:**
- **`fileops`** (new) runs against temporary folders, with `XDG_DATA_HOME` and `HOME` inside them.
  - **URIs:** escaping, round trips, localhost, bad escapes and an escaped NUL, other schemes, and lists with comments, CRLF and plain paths.
  - **Copy names.**
  - **A tree copied faithfully in 16 KB steps,** with progress that never goes back: contents, modes, a read-only folder, a link, a fifo and times.
  - **Each clash answer,** for one item and for all; copying onto itself; Duplicate of a folder; replacing a folder with a file and the reverse; refusing to copy into itself or to replace the folder holding the item; a missing source; bad arguments.
  - **Canceling and errors:** canceling or freeing mid-file removes the partial file; canceling while a clash is asked; an unreadable file among readable ones.
  - **Moving and deleting:** moving several items, onto itself, into itself, and replacing a non-empty folder; deleting with a read-only folder, and deleting a missing item.
  - **The Trash:** its path from `XDG_DATA_HOME` or `HOME`; free names; the `.trashinfo` contents; listing; restoring to the same place, to a taken name (Keep Both) and into a removed folder; an item without information; malformed information; refusing the Trash itself.
  - **A second file system** where one is found (`/dev/shm` here): the Trash refuses it; a tree moved there by copy and delete matches the original; a move back with an unreadable file keeps the original.
- **`files_ops`** (new) drives `ukiyoe-files` offline.
  - **Copy, Cut and Paste:**
    - the exact clipboard text, and that pasting selects the new items in the other window;
    - the clash dialog, answered with Return, the Skip button, and Replace for the rest; Escape cancels;
    - a cut used once; a copy of something no longer there gives an error box;
    - text naming no files, and a typed path;
    - the path field keeps Copy, Delete and Paste.
  - **Duplicate** of a file and a folder, twice.
  - **New Folder** renamed in place, and again with Escape; every refused name in place; Rename off with two selected; the list's rename dialog with its selection, two refusals and success.
  - **The Trash:**
    - Move to Trash; the Trash window's list, buttons, menus and status;
    - Restore, Delete Permanently (No, then Yes) and Empty Trash, with a stray information file;
    - the Trash made again after being removed.
  - **Delete Permanently** from a folder.
  - **On the second file system:** the question with No and with Yes, and a mixed selection.
  - **Progress:** a copy finished on the first tick; another operation refused meanwhile; the progress window at 500 ms, canceled with Escape; quitting during an operation (leaks checked under ASan).
  - **Goldens:** `files_clash`, `files_rename`, `files_trash` and `files_progress`.
- **`gallery`** checks the C++ clipboard binding.
- All 46 tests pass in the normal, ASan and clang builds; the server-backed tests and the files, filetypes and fileops tests passed 5 repeats in each.

## Step 8: putting it together ✅

**As built:**
- **The default `chestrc`:**
  - Desktop has Home Folder, Trash (`ukiyoe-files --trash`), Root Folder, Reload Toolchest and Log Out.
  - Applications has Files, Notes and Sketch (`ukiyoe-demo`), Widget Gallery and Hello.
  - Every program item is `f.checkexec`, so a program that is not installed shows disabled. The comment at the top lists the functions and points to `docs/DESKTOP.md`.
- **The server's folder goes first on `PATH`.** When `argv[0]` holds a '/', `main` makes its folder absolute (from `getcwd` when relative) and puts it at the front of `PATH` before anything else runs. `./build/ukiyoe` then finds the programs built beside it, for `f.checkexec`, `--exec` and every child, just as an installed server finds them in `bin`. A server started by name from `PATH` is left as it is.
- **`docs/DESKTOP.md`** (new) is the user's guide:
  - starting a session, the toolchest, and the window keys;
  - the file manager: moving around, its keys, Cut and Paste, clashes, progress, the Trash and `ukiyoe-open`;
  - the full `chestrc` and `filetypes` references, with examples;
  - the environment and the installed files.
- **The installed files** are unchanged: the six programs, `share/ukiyoe/chestrc` and `filetypes`, the fonts and their licenses, the libraries and the headers. They are now checked by a test.
- The README points to the guide and mentions the new menus and `PATH`.

**Tests:**
- **`chestrc`:** the default file's new menus, items, commands and mnemonics, and that it has exactly 12 actions.
- **`spawn`:** the real server, started by its build path, runs `command -v ukiyoe-gallery`, and it names the gallery in the build folder.
- **`install`** (new, a CMake script) installs into a fresh prefix. It checks that the programs, defaults, fonts, licenses and headers are there, that the installed defaults equal `data/`, and that the installed server accepts the installed `chestrc`.
- All 47 tests pass in the normal, ASan and clang builds; the server-backed tests and the files, filetypes and fileops tests passed 5 repeats in each.

# Release 0.1.0

**As built:**
- **The version** is 0.1.0, in `project()`; the shared libraries' `SOVERSION` stays 0. `CHANGES` describes the release.
- **`tools/release.sh [--test] [OUTDIR]`** makes `ukiyoe-0.1.0.tar.xz` from HEAD (`git archive`), with the HTML documentation built into `docs/html`, and a `sha256sum` file.
  - The tree must be committed.
  - The tar is written with sorted names, the commit's time and no owner, so a commit always gives the same tarball. It needs GNU tar.
  - `site/` is the web site: the pages, with the tarball and its checksum beside them.
  - `--test` unpacks the tarball, builds it in a temporary folder and runs its tests.
- **The HTML documentation** (`tools/site/mkdocs.py`), in the style of a small project's home page: one narrow column on warm white, the title in a bar of the desktop's indigo, dotted rules under sections, notes in lavender boxes, 16 px icons before entries, and a "See also" line at the foot.
  - `index.html` comes from `docs/site/index.html.in`: what Ukiyo-e is, the download with its date, size and checksum, the build requirements, the documentation, screenshots and the licenses.
  - `desktop.html`, `widgets.html` and `building.html` are converted from `docs/DESKTOP.md`, `docs/WIDGETS.md` and the README. A small converter of its own (only Python's standard library) covers what the guides use: headings with GitHub's ids, paragraphs, nested lists, tables, fenced code, inline code, emphasis and links. Each page lists its sections at the top.
  - Links between the guides become links between the pages; links to other source files become plain text, since the pages are also installed without the sources. Every link between pages, anchor included, is checked, and a broken one fails the build of the pages.
  - `changes.txt` and `license.txt` are copies of `CHANGES` and `LICENSE`.
- **The pictures** are in git (`docs/site/img`, 116 KB) and are made again by `tools/site/screenshots.sh`.
  - The three screenshots are a headless server's `--dump`, with `--exec` programs on a sample home folder: the desktop with Notes and the file manager; the gallery; and the file manager and the Trash at 20 px. Each has a 240 px thumbnail.
  - The icons are the desktop's own, written by `tools/site/icons.c` through `ukd_icon_paint` with their masks as alpha.
  - `tools/site/topng.py` writes the PNGs, shrinking by averaging boxes.
- **Installing** now also puts `README.md`, `CHANGES` and `LICENSE` in `share/doc/ukiyoe`, and `docs/html` in `share/doc/ukiyoe/html` when it is there (from a tarball).

**Tests:**
- **`docs`** (new, when Python 3 is found) builds the pages into the build folder and checks their links.
- **`install`** also checks the files in `share/doc/ukiyoe`, and the HTML pages when building from a tarball.
- `tools/release.sh --test` built the tarball from scratch, and all its tests passed there.
- All 48 tests pass in the normal, ASan and clang builds.

# Milestone 6: the terminal and manual pages

**Done when:**
- `ukiyoe-term`, a terminal in the spirit of IRIX's `winterm`, runs shells and full-screen programs well enough for daily use;
- its colors, size and shell are set in a configuration file;
- its pty layer builds on the Unixes Ukiyo-e aims at, old System V and BSD included;
- every program and file format has a manual page.

**Decisions:**
- **The pty is an interface, `src/term/ukt_pty.h`**, holding everything the terminal needs from the system: spawn a program on a pty, the master descriptor, resize, reap, close.
  - `ukt_pty_unix.c` is the Unix implementation. A system unlike Unix (Belka OS) can supply its own file through the CMake cache variable `UKIYOE_PTY_SOURCE`; nothing else in the terminal touches the system.
  - It knows four ways of opening a pty and builds in those the system has, tried in order: XSI `posix_openpt`, the SVR4 clone device `/dev/ptmx`, BSD `openpty`, and the old `/dev/ptyXY` pairs. CMake finds `posix_openpt`, `grantpt`/`ptsname`, `openpty` (in `pty.h`, `util.h` or `libutil.h`, linking `-lutil` when needed) and `stropts.h`.
  - On a STREAMS system the slave gets `ptem`, `ldterm` and `ttcompat` pushed when it has no line discipline yet.
  - The controlling terminal is taken with `TIOCSCTTY` where it exists, otherwise by the System V rule of opening the tty after `setsid`.
  - Programs start with `fork` and `execve` (no `posix_spawn`, which older systems lack). The program is found on `PATH` before the fork, and the child makes only async-signal-safe calls. An exec failure comes back to the parent over a close-on-exec pipe, so `ukt_pty_spawn` returns `ENOENT` or `EACCES` itself.
- **The screen is separate from the window.** `ukt_screen` is a VT parser and cell grid with no drawing and no system calls: bytes in, cells and replies out. It is tested without a server or a pty.
- **What is emulated** is what programs expect of `xterm-256color`, without the mouse protocols: the mouse always selects, as in `winterm`.
- **Text uses a monospace face in the server** (`LK_FACE_MONO`, GNU Unifont by default), so the terminal sends text runs, not pixels. Bold is drawn twice a pixel apart, which keeps the cell width.
- **`termrc` is a flat "name value" file**, read over the built-in defaults: the installed one first, then the user's. Each file names only what it changes.
- **The manual pages use the classic `-man` macros** (not `mdoc`), so they format with IRIX, Solaris and BSD `man` as well as groff and mandoc.

## Step 1: the terminal, termrc and manual pages ✅

**As built:**
- **Monospace faces:**
  - `LK_FACE_MONO` and `LK_FACE_MONO_BOLD`, in display list format 5; a format-4 list with them is invalid.
  - The server's `--mono-font PATH` (repeatable) gives the chain, by default `unifont.ukf` and `unifont-upper.ukf`. The welcome message (protocol 0.15) carries its line height and paths, so `lk_text_width` measures it like the server.
  - `lk_mono_cell` gives the cell size. A server without mono fonts uses its default size's regular chain.
- **`lkw_watch_add`, `lkw_watch_set_events`, `lkw_watch_remove`:** descriptors polled together with the server connection by `lkw_app_step`. **`lkw_window_has_focus`.**
- **`lk_window_set_menu_keys_to_client`** (protocol 0.16, `UK_REQ_SET_KEYS`) and its `lkw_` form: F10 and Alt+mnemonic go to the window as keys instead of opening its menu bar; accelerators still work. The terminal uses it, so `mc` gets F10 and the shell gets Alt+E. With an older server the call does nothing.
- **`src/term/ukt_pty_unix.c`:** as decided above. The child sets `IUTF8` where it exists and the erase character `termrc` asks for. Sizes go through `TIOCSWINSZ` on the master, or on a transient open of the slave where the master refuses it. A program that is still running when its window closes is reaped later, never waited on.
- **`src/term/ukt_screen.c`:**
  - C0 controls, ESC and CSI sequences: cursor movement, erase, insert and delete, scrolling regions, tab stops, save and restore, the DEC modes (origin, autowrap, cursor keys, keypad, bracketed paste, the alternate screens 47, 1047 and 1049, cursor visibility, reverse video), `DECSTR` and `RIS`.
  - SGR with 16, 256 and RGB colors; the DEC line drawing set; OSC 0/1/2 titles; OSC 10/11 color queries; the DA, DA2 and DSR replies.
  - Wide characters by a table of East Asian ranges, and combining marks stacked on the previous cell.
  - The scrollback is a ring of the lines scrolled off the top of the main screen. A resize keeps the bottom lines, or on the alternate screen keeps the main screen's cursor.
  - `ukt_screen_key` encodes keys as xterm does: cursor and keypad modes, modifiers, Alt as Escape, Ctrl+letters. `ukt_screen_paste` turns newlines into CR and, in bracketed mode, wraps the paste and drops any Escape in it, so a paste cannot end the brackets early.
- **`src/term/ukt_config.c`** reads `termrc`: the colors (`#RGB`, `#RRGGBB`, `rgb:`, and names including `indigo` and `cream`), the 16-color palette, size, scrollback, shell, login shell, `TERM`, Backspace and bell. Errors and warnings carry line numbers and skip only their line. `data/termrc` is the installed default and spells out every default.
- **`ukiyoe-term`:**
  - It reads the settings, then the user's file or `--config`, then `-fg`, `-bg` and `-cr`; `--geometry`, `--title`, `--login` and `-e` set the rest.
  - One process holds every window. A window draws runs of like cells in the mono faces, with a block cursor that becomes an outline without the focus, a scrollbar, and a 120 ms flash for the bell.
  - Shift+Page Up/Down/Home/End and the wheel scroll back. Drag, double- and triple-click select, and the selection is copied on release; the middle button pastes and the right button opens Edit.
  - Menus: Shell (New Window, Close), Edit (Copy, Paste, Select All, Clear Scrollback) and Options (Reload Settings, which recolors every window, and Reset Terminal), with Ctrl+Shift accelerators.
  - A program that cannot start is reported on the screen, and the window closes when its program ends.
- **The default `chestrc`** has "Open Unix Shell" in Desktop and "Terminal" in Applications.
- **Manual pages** in `man/`: `ukiyoe(1)`, `ukiyoe-files(1)`, `ukiyoe-open(1)`, `ukiyoe-term(1)`, `ukiyoe-demo(1)` (with `ukiyoe-gallery` and `ukiyoe-hello` as `.so` links), `libukiyoe(3)`, `libukiyoe-widgets(3)`, `ukiyoe-chestrc(5)`, `ukiyoe-filetypes(5)` and `ukiyoe-termrc(5)`. They are installed into `share/man`.
  - `tools/site/man2html.py` converts the macros the pages use into HTML pages. Their references become links, and the project page lists them by section.
- **Docs:** the desktop guide has a terminal section and a `termrc` reference; the widget guide covers watches, focus, the mono faces and the menu keys; the README, `CHANGES` and the installed-files table list the terminal and the pages.

**Tests:**
- **`term`** (new): the screen (printing, wrapping, scrolling regions, erase, insert and delete, SGR, the 256-color and RGB forms, the alternate screen, scrollback and resize, wide characters, combining marks, line drawing, replies, titles), the key encodings, `termrc` parsing (and that `data/termrc` equals the built-in defaults), and real ptys by every method this build has. On those ptys it runs `cat` with the erase character, `SIGWINCH` on resize, hang-up and reaping, `ENOENT` and `EACCES` from spawn, and a login shell's `-sh`.
- **`term_e2e`** (new): `ukiyoe-term --selftest` against a headless server. It covers the title; `stty size`, `TERM` and the display list (mono font, background, a red run); typing with Backspace; resizing; double-click selection; Reload Settings with a temporary `termrc`; the bell; and closing.
- **`manpages`** (new, with mandoc or groff): every page formats without a warning and its `.TH` names its file.
- **`appmenu`:** with the menu keys given to the client, F10, Alt+E and the following letter arrive as keys while accelerators still fire, and giving them back restores the menu bar. Bad `SET_KEYS` flags are `BAD_VALUE`, and the protocol fuzzer sends `SET_KEYS` too.
- **`raster`, `sizes`, `text`:** the mono faces in format 5 and not in format 4, the 8 by 16 cell and wide characters at two cells, the fallback without mono fonts, and emboldening.
- **`lkw_server`:** a pipe watch delivers data, pauses, sees the end of file and removes itself.
- **`chestrc`:** the default file's new items (14 actions).
- **`install`:** also `ukiyoe-term`, `termrc` (equal to `data/termrc` and accepted by the installed `ukiyoe-term --check`) and every manual page.
- **`docs`:** the site now includes the manual pages, and their links are checked.
- **The selftest's resize** goes through the server, with fixed size hints, and waits for the new size to arrive. A client-side `lkw_window_resize` was undone by the server's own CONFIGURE, which failed under ASan.
- All 51 tests pass in the normal, ASan and clang builds; the 26 server-backed tests (`term`, `term_e2e` and `appmenu` among them) passed 5 repeats in each.

## Open items

- **Non-Linux builds.** The transport and server use POSIX plus `flock`, `SCM_RIGHTS` and peer credentials. They should build on the BSDs and macOS, but have only been built and tested on Linux.
- **Font sizes and a CJK face:** done in Milestone 4.
- **Desktop shell: toolchest and file manager:** done in Milestone 5.
- **The terminal's next steps:** mouse reporting for programs that ask, a font size choice (a second mono size), Find in the scrollback, and testing the pty methods on a System V and a BSD machine.
- **Drag and drop** between windows needs a protocol of its own; the file manager would be its first user.
- **Cross-compiling.** `ukfontc` and `ukunigen` must then be built for the build host.

# ukdm: the display manager

ukdm was written for Belka first; the Linux platform followed (below). Since then the greeter, input, settings and session code are shared, and each platform supplies the `plat_` functions of `src/dm/ukdm.h` (`ukdm_belka.c`, `ukdm_linux.c`), with the login check in `ukdm_auth_shadow.c` or `ukdm_auth_pam.c`.

## On Belka

**As built** (`src/dm/`, `-DUKIYOE_UKDM=AUTO|ON|OFF`, built when Belka's libdisplay, `<sys/input.h>` and `crypt` are found):
- **The driver.** `ukdm` starts `skld -S -p SOCKET` (the `driver` and `socket` settings), on a socket only root may use, and connects with libdisplay. If the driver ends, the session is ended and the driver started again, no sooner than five seconds after its last start. A driver that does not answer for ten seconds is stopped and started again.
- **The greeter** (`ukdm_greet.c`) draws through libdisplay alone, with no Ukiyo-e server: a bevelled panel with the host's name, a login and a password field (shown as stars) and a message line, on a slate-blue background. Text is misc-fixed 8x13 (`third_party/misc-fixed`), doubled on a screen 1400 lines or taller. It keeps the output's current mode, draws into the buffer not shown (whole the first time each buffer is used, then the panel alone as damage), and draws again only once the last present is shown. The hardware cursor is an arrow.
- **Input** (`ukdm_input.c`): every `/dev/input/eventN`, grabbed (`EVIOCGRAB`) so keys do not reach the console, scanned again every two seconds for new devices. Keys are a US keyboard's with Shift and Caps Lock; Tab, Enter or a click moves between fields, Escape or Control-U clears one, Enter on the password logs in. Relative motion moves the cursor. `-i DEVICE` reads FIFOs of evdev records instead, for tests.
- **Logins** are checked with `getpwnam`, `getspnam` and `crypt`; an unknown user is checked against a dummy hash, so the time taken does not tell whether the user exists. Expired accounts and passwords that must be changed are refused with a message. Logins and failures go to syslog (`LOG_AUTH`), and to standard error with `-f`.
- **The session** is the user's `~/.session` if executable (run through `/bin/sh` if `execve` says `ENOEXEC`, as Belka's kernel runs ELF only), else the `session` setting through `/bin/sh -c` (`exec ukiyoe` by default). It runs in a session of its own (`setsid`), with the user's groups, gid and uid (and a check that root cannot be regained), in the home folder, with `HOME`, `USER`, `LOGNAME`, `SHELL` and `PATH` set, output in `~/.session-errors`. The greeter's buffers are freed and the input let go first; ukdm's driver connection is handed over as descriptor 3, named by `DSP_FD` (libdisplay's `dsp_open(NULL)` takes it), and no other descriptor stays open. As the driver takes one client, no other process can take the display while the session runs.
- **After the session:** when its first process ends, the rest of its process group gets `SIGTERM`, then `SIGKILL`, ukdm connects again and the greeter shows. A session with nothing to run (exit 126) brings the greeter back with "No session to start".
- **Configuration:** `${sysconfdir}/ukdm.conf`, `key = value` lines: `driver`, `socket`, `session`, `path`, `log` (the driver's output). Without `-f`, ukdm goes into the background and writes `${localstatedir}/run/ukdm.pid`. `SIGTERM`, `SIGINT` or `SIGHUP` end the session, the driver and ukdm.

**Tests:** Belka's `dmtest` runs `ukdm -f -i FIFO` with the fake driver (`skld -S -F`): a wrong password is refused and logged; the right one starts a `~/.session` script that checks it runs as the user, in their home, with descriptor 3 named by `DSP_FD` and nothing else open, in a session of its own, and presents a buffer on the display it was handed; a second connection to the driver is refused meanwhile; after the session the greeter refuses an unknown user; `SIGTERM` ends ukdm and the driver, whose socket goes. It passes on Belka in QEMU, and logins work on real hardware (an Intel Skylake NUC).

## The Linux platform ✅

**Decisions:**
- **The greeter is unchanged on Linux.** `src/dm/linux/display.h` declares the part of Belka's libdisplay that `ukdm_greet.c` uses, with the same names and structures, and `ukdm_kms.c` implements it over KMS. The greeter, its pacing on "presented" events and its damage all work as they do on Belka.
- **The display is handed over by letting it go**, not by passing a descriptor. There is no driver process to hold the connection: ukdm is the card's DRM master while the greeter shows, and closes the card before the session starts, so the session's `ukiyoe --backend kms` becomes master. With logind it does so through `TakeDevice`; directly, as the first opener.
- **PAM where it is found.** `pam_systemd` is the only supported way to register a logind session, and logind is how a non-root `ukiyoe` gets the GPU and input, switches VTs, and has its processes ended at logout. The session is opened in the session's own process, still root, which then forks the user's program and stays to close the session. That way logind's session leader is that process, not ukdm. Without PAM, the shadow check is used and `ukiyoe` falls back to direct device access (the `video` and `input` groups).
- **One VT, 7 by default.** ukdm activates it, sets `KD_GRAPHICS`, and gives the session the same VT and seat (`PAM_TTY`, `XDG_VTNR`, `XDG_SEAT`). It sets `KD_GRAPHICS` again each time the greeter returns, since logind restores text mode when a session releases the VT, and sets `KD_TEXT` when ukdm stops.

**As built:**
- **`ukdm_kms.c`:**
  - It picks the card in `card`, or else the first `/dev/dri/cardN` with a connected output. It needs dumb buffers and takes DRM master, failing with `EBUSY` if someone else holds it.
  - One output: the first connected connector, on its encoder's CRTC or a free one it allows. Its modes are listed, and the CRTC's mode is marked current (or the preferred mode when nothing is shown).
  - Buffers are mapped XRGB8888 dumb buffers with framebuffers. The first present sets the mode; later ones flip with an event. Where a flip is refused, the mode is set again and the damage passed with `drmModeDirtyFB`.
  - `dsp_fd` is an epoll descriptor holding the card and an eventfd. The eventfd stands in for the flip event when there was no flip, so the greeter always hears that its present is shown.
  - The cursor is a 64 by 64 ARGB dumb buffer on the CRTC (`SetCursor2`, else `SetCursor`), applied once the mode is set.
- **`ukdm_linux.c`:** the `card`, `vt` and `seat` settings; the VT taken; a connection retried every two seconds, logged once (with "another program has it" for `EBUSY`). In the session's child, the card's descriptors and the VT are closed without touching the card (`dsp_detach`), and `XDG_SEAT` and `XDG_VTNR` are set.
- **`ukdm_auth_pam.c`:**
  - The `ukdm` service. Its conversation answers a visible prompt with the login and a hidden one with the password, and shows PAM's messages in the greeter.
  - `PAM_TTY` and the `XDG_SEAT`, `XDG_VTNR`, `XDG_SESSION_CLASS=user`, `XDG_SESSION_TYPE=unspecified` and `XDG_SESSION_DESKTOP=ukiyoe` variables go to `pam_systemd`.
  - `pam_acct_mgmt` refuses expired accounts and passwords that must be changed, with the same messages as the shadow check.
  - `pam_setcred` and `pam_open_session` run in the session's process; their environment (`XDG_SESSION_ID`, `XDG_RUNTIME_DIR`, ...) is added to the session's. ukdm drops its copy of the handle with `PAM_DATA_SILENT`.
  - `data/ukdm.pam`, installed as `/etc/pam.d/ukdm`, includes `login`'s stacks.
- **Build:** `UKDM_PLATFORM` is `belka` when Belka's libdisplay is found, else `linux` with libdrm, `<linux/vt.h>`, `<linux/input.h>` and crypt. `-DUKIYOE_UKDM_PAM=AUTO|ON|OFF` controls PAM. The shared greeter and input are a static library, `ukdm_core`, which the test links too. `ukdm_input.c` takes `<linux/input.h>` on Linux.
- **The man page** moved to `man/ukdm.8` and is written in the `-man` macros like the others, so the lint test and the site cover it; it describes both platforms.

**Review fixes, for both platforms:**
- **`XDG_RUNTIME_DIR`:** the session had none, and Ukiyo-e's socket lives there, so `exec ukiyoe` could not have listened. It is now PAM's, or else `runtime/UID` (the `runtime` setting: `/var/run/user` on Belka, `/run/user` on Linux), made 0700 and owned by the user. A folder that is a link or someone else's is refused.
- **The dummy hash** for unknown users was a fixed `$sha1$` hash. That method is Belka's; libxcrypt on Linux refuses it at once, which would tell whether a user exists. The dummy is now root's own hash, so it takes the method and cost real accounts take.
- **Input:** `input_read` dropped keys beyond its limit while taking their records off the device. It now reads no more records than there is room for keys and leaves the rest.
- **The session's descriptors:** they were closed only up to 63; now up to `_SC_OPEN_MAX`, and syslog's socket is closed too.
- **Settings:** a `#` anywhere ended the line, so a value could not hold one. Now a comment starts at a `#` after a blank. Over-long lines are an error, where they used to be split into two. A bad value is reported as such rather than as "too long".
- **The daemon** sets `umask(022)` and moves to `/`.
- **`-n`** checks the settings and **`-p`** shows the display ukdm would use. Neither needs root.

**Tests:**
- **`ukdm`** (new, Linux builds): `ukdm_core` on a display made in memory behind `linux/display.h`, with evdev records written to a FIFO as `-i` reads them. It covers:
  - the first present whole, no other until "presented", the other buffer whole, then the panel alone as damage;
  - the desk, the panel, the host's name and the message drawn;
  - keys typed with Shift, Caps Lock, Backspace, Ctrl+U, Escape, Tab, Shift+Tab and Enter;
  - stars for the password, and the password limit;
  - a click focusing a field, and the pointer kept on the screen;
  - a burst of keys read in parts without loss, and the device's end;
  - scale 2 at 1440 lines;
  - closing (buffers freed, cursor hidden, password wiped).
  It also runs `ukdm`: `-n` on `data/ukdm.conf` and on a file with errors (line numbers, a comment after a value), refusing to run without root, and usage.
- **`manpages`** now covers section 8.
- The PAM version was compiled and linked with `-Werror` against PAM's headers. Neither it nor the KMS path has been run: this machine has no root and no connected display, and `ukdm -p` reports that no card has a connected output.
- All 52 tests pass in the normal, ASan and clang builds.

## The Belka backend ✅

**As built** (`src/server/uk_backend_belka.c`, `-DUKIYOE_BELKA=AUTO|ON|OFF`, built when Belka's libdisplay and `<sys/input.h>` are found; `uk_backend_belka_none.c` otherwise):
- **Output:**
  - libdisplay on the connection ukdm hands the session (`DSP_FD`), or else the driver's socket (`DSP_SOCKET`, else libdisplay's default).
  - The first output in its preferred mode, or else its current one. `DSP_FD` is unset once taken; uk_spawn closes descriptor 3 in programs anyway.
  - Two scanout buffers. A present copies only the rows that differ from that buffer's last frame and names that band as the damage, since the driver writes back only the damage's cache lines.
  - One frame in flight until "presented". If the driver refuses a present (`EINVAL`/`EBUSY`), the rows copied stay in that buffer's damage for the next try (a review fix: before, they were lost, and the next present named a token row).
  - The driver's hardware cursor.
- **Input:**
  - Every `/dev/input/eventN`, grabbed, looked for again every two seconds; or `UKIYOE_EVDEV`'s files, not grabbed.
  - Keys repeat in the backend (500 ms, then 30 a second), ignoring the device's own repeats. The wheels give 120 per notch, down positive, as KMS's do. Ctrl+Alt+Backspace quits.
  - The driver going away asks the server to quit.
- **`uk_keymap_builtin.c`:** `uk_keymap.h` without xkbcommon: a US layout, Shift, Caps Lock, Num Lock and the keypad, with no text while Ctrl, Alt or Super is held, and no dead keys. Built with the Belka backend when xkbcommon is not found.
- **The socket without `XDG_RUNTIME_DIR`:** `/tmp/ukiyoe-UID`. The server makes it with mode 0700, and server and clients refuse it unless it is a folder of the user's own, closed to others.
- **Portability:**
  - `__belka__` takes `_GNU_SOURCE` and `SO_PEERCRED` as `__linux__` does, and evdev codes come from `<sys/input-event-codes.h>`.
  - lk_display builds without sealed memfds.
  - `--backend belka` is the default where it is built.

**Tests:**
- **`keymap_builtin`** (new, Linux builds): the built-in keymap against Linux's evdev codes, which are Belka's. It covers text, HID usages, Shift on both sides, Caps Lock with and without Shift, no text for Enter, Tab, Backspace and Escape or with Ctrl, Alt or Super held, the keypad with and without Num Lock, reset, and another layout refused.
- The Belka sources (`uk_backend_belka.c`, the keymap, `main.c`, the transport, lk_display, the server, lkw_app, the demo) compile with `-Werror` as `__belka__` against stand-in headers made from `src/dm/linux/display.h`. They have not been built or run on Belka.
- The socket fallback was tried by hand: a headless server made `/tmp/ukiyoe-UID` with mode 0700 and `ukiyoe-term --selftest` connected through it; with the folder at 0755, the server refused to start.
- All tests pass in the normal, ASan and clang builds.

## ukdm hands over the input devices (Belka) ✅

**Decisions:**
- **Ownership, not descriptors.** The backend opens `/dev/input/event*` itself, as it does for devices plugged in later. So ukdm makes the devices the user's (mode 0600) for the session, rather than passing open descriptors.
- **Stateless.** Taken back means root's, mode 0600, whatever they were. Nothing is remembered, so ukdm does the same when it starts, and mends devices that a ukdm that died mid-session left with a user.
- **Revoke before reading.** Taking ownership back does not close what the session opened, and Ukiyo-e's programs leave the session's process group. Before the greeter opens the devices, every open of them is revoked with `revoke(2)`. Otherwise a program left behind could read the next login or keep a device grabbed, so that the greeter cannot grab it. Where there is no `revoke`, ukdm says so once.
- **The platform decides.** `plat_devices()` gives the folder on Belka, and NULL on Linux, where logind (with PAM) or the `input` group does this. With `-i` (a test's devices) nothing is handed over.

**As built:**
- `src/dm/ukdm_devices.c`:
  - `devs_give` and `devs_take` change each `eventN` character device by name, with `lchown` (never through a link) and `chmod`. `devs_revoke` revokes each.
  - It is POSIX.1-2001 apart from `revoke`, which CMake looks for on Belka only (glibc's is a stub that always fails).
- `ukdm.c`:
  - The devices are given before the session's fork.
  - While it runs, `SIGALRM` (every two seconds, without `SA_RESTART`) wakes the wait to give devices that came. The session's child resets `SIGALRM`.
  - After the session, and at start, `take_devices()` takes them back and revokes, while ukdm itself holds none.

**Tests:**
- **`ukdm`** now also covers the device module on a folder of regular files (`any`, for tests):
  - only `eventN` changes, and regular files only when allowed;
  - links are not followed, and folders and other names are left alone;
  - a device plugged in during the session is given on the next call;
  - taking back makes them 0600 whatever the session did;
  - `devs_revoke` reports `ENOSYS` where it is not built;
  - a folder that cannot be read gives -1.
- On Linux, ownership can only be tested as this user, and revoke not at all. `ukdm.c`, `ukdm_belka.c` and `ukdm_devices.c` compile with `-Werror` as `__belka__` with `UKDM_HAVE_REVOKE`. Not run on Belka.

**Open items:**
- Check on Belka that `revoke(2)` exists and ends a grab, and that the backend opens the devices as the user.
- Linux: run on real hardware, with and without PAM; switching VTs away from the greeter; a free VT found with `VT_OPENQRY` rather than a fixed one.
- Programs that leave the session's process group (Ukiyo-e starts each in a session of its own) are not ended at logout on Belka, or on Linux without logind.
- Only a US keyboard's layout; no `utmpx`/`wtmpx` records; the login shows on one output.

# Release 0.1.2

**As built:**
- **The version** is 0.1.2, in `project()`; the shared libraries' `SOVERSION` stays 0. There was no 0.1.1.
- **`CHANGES`:** the "Unreleased" entries are now "0.1.2 (Dec 17 2026)". They cover the terminal, ukdm, the Belka backend, the built-in keymap and the manual pages.
- **The download note** on the home page describes 0.1.2 and names 0.1.0 as the first release. The "Coming in the next release" note is gone.
- **`tools/release.sh`** made `dist/ukiyoe-0.1.2.tar.xz`, its checksum and `dist/site`. The 0.1.0 files were removed from `dist/`.

**Tests:**
- All tests pass in the build tree.
- `tools/release.sh --test` unpacked the tarball, built it in a temporary folder and passed its tests.
