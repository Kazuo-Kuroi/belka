# Using the Ukiyo-e desktop

This guide covers the desktop: starting a session, the toolchest, windows,
the file manager, and the two files that shape it, `chestrc` (the
toolchest's menus) and `filetypes` (how files are shown and opened).
Building and the server's options are in the [README](../README.md); writing
programs is in [the widget library guide](WIDGETS.md).

## Starting a session

`ukiyoe` is the whole desktop: the display server, the window manager, the
taskbar and the toolchest, all in one process.

```sh
ukiyoe                                  # on a text console (KMS) or nested in X11/Wayland
ukiyoe --exec ukiyoe-files              # and open the home folder at once
```

`--exec COMMAND` can be given up to 32 times; each command starts once the
server is listening. Programs started by the server run through
`/bin/sh -c` in the home folder, in a session of their own, with
`UKIYOE_DISPLAY` set to the server's socket. Their output goes to the
server's standard error, which is the session's log.

The server puts the folder it was started from first on `PATH`, so a
build that was never installed still finds `ukiyoe-files` and the other
programs by name: `./build/ukiyoe` behaves like an installed `ukiyoe`.

The session ends with **Log Out** in the toolchest (it asks first), with
SIGTERM, or with **Ctrl+Alt+Backspace** on the console. Programs are not
stopped when the server ends; they lose their connection and exit.

### Logging in on Belka

On Belka, `ukdm` is the display manager: run by root (at boot, or
`ukdm -f` to watch it), it starts the display driver, shows a login
panel, and starts your session once your password is checked. The
session is your `~/.session` if it is executable (a program, or a
script for `/bin/sh`), else the `session` command in `ukdm.conf`,
`exec ukiyoe` by default. It runs as you, in your home folder, with its
output in `~/.session-errors`, and is handed the display as descriptor
3, named by `DSP_FD`. When it ends, the login panel shows again. The
`ukdm(8)` manual page has the details and the settings.

## The toolchest

The panel at the top-left of the desktop is the toolchest. Each of its
buttons opens a menu; the default one has two:

- **Desktop:** Home Folder, Trash, Root Folder, Reload Toolchest and
  Log Out.
- **Applications:** Files, Notes and Sketch (`ukiyoe-demo`), Widget Gallery
  and Hello.

Click a button to post its menu, or press on it and release on an item.
**Alt+F1** opens the first menu from the keyboard, whatever has the focus;
Left and Right move between the buttons, Up and Down between items, a
letter chooses the item it underlines, and Escape closes.

An item whose program is not installed (not found on `PATH`) is shown
disabled. This is checked again every time a menu opens, so installing a
program enables its item without a reload.

The menus come from a `chestrc` file; see [the chestrc
reference](#chestrc-reference) below.

## Windows

| Action | Pointer | Keyboard |
|---|---|---|
| Move | drag the title bar | Alt+Space, Move, then the arrows |
| Resize | drag an edge or corner | Alt+Space, Size, then the arrows |
| Window menu | the button at the title bar's left | Alt+Space |
| Close | double-click the menu button | Alt+F4 |
| Minimize, maximize | the title bar's buttons | the window menu |
| Switch windows | the taskbar | |
| Menu bar | | F10, or Alt and the underlined letter |

With the keyboard, Move and Size go 10 px a press (1 px with Shift);
Return keeps the change and Escape puts the window back.

The taskbar along the bottom has a button for each window: click it to
raise a window, to minimize the focused one, or to restore a minimized one.
When there are more windows than fit, the arrow at its end lists them all.

On the console, Ctrl+Alt+F1 to F12 switch to other virtual terminals.

## The file manager

`ukiyoe-files [FOLDER...]` opens a window for each folder, the home folder
when none is given. A file given instead of a folder opens its folder with
the file selected. One process holds all its windows and ends when the last
one closes. `ukiyoe-files --trash` opens the Trash.

### Moving around

The window has Back and Up buttons, a path field, the folder's contents and
a status line. View > As Icons (Ctrl+1) and As List (Ctrl+2) switch
between large icons and a table of name, size, modification time and type;
click a column heading to sort by it. Folders always come first, and
names with numbers sort by value ("file2" before "file10"). Hidden files,
whose names start with a dot, show with View > Show Hidden Files (Ctrl+H).

| Keys | |
|---|---|
| Return, double-click | open the selection |
| Ctrl+Shift+O | open in a new window |
| Alt+Left | back to the folder shown before |
| Alt+Up | up to the folder holding this one |
| Alt+Home | the home folder |
| Ctrl+L | type a path (`~` is the home folder; relative paths start here) |
| Ctrl+N | a new window on the same folder |
| Ctrl+R | read the folder again |
| Ctrl+W, Ctrl+Q | close the window, close them all |

Opening a folder shows it in the same window; opening several folders, or
using Open in New Window, gives each a window of its own. Opening a file
runs the command its type gives (see [filetypes](#filetypes-reference));
files whose type has no command are named in a message instead.

Windows notice changes to their folder within about two seconds and keep
the selection and scroll position. If the folder is removed, the window
moves up to the nearest folder that still exists.

The right mouse button opens a menu of what fits: on an item, opening and
editing it; on empty space, the view, Paste, New Folder and Refresh.

### Working with files

| Command | Keys | |
|---|---|---|
| New Folder | Ctrl+Shift+N | makes "New Folder" and starts renaming it |
| Cut, Copy | Ctrl+X, Ctrl+C | put the selection on the clipboard |
| Paste | Ctrl+V | into this window's folder |
| Duplicate | Ctrl+D | "notes copy.txt" beside "notes.txt" |
| Rename | F2 | in place, or in a small dialog in the list view |
| Move to Trash | Delete | |
| Delete Permanently | Shift+Delete | asks first |
| Select All | Ctrl+A | |

**Cut and Paste.** The clipboard holds the selection as `file://` lines, so
copied files paste as text into any text field, and text naming files (or
plain absolute paths) pastes as those files. Paste *moves* the files when
the clipboard still holds exactly what this program last cut, and *copies*
them otherwise. A cut is used once: pasting again copies. Within the path
field, the same keys cut, copy and paste text.

**Names already taken.** When a pasted item's name is taken, a dialog asks:
**Replace** what is there, **Skip** this item, **Keep Both** (the new one
becomes "notes copy.txt", the default), or **Cancel** the rest. "Do the
same for the rest" answers once for every remaining clash. Copying a folder
into itself is refused, as is replacing the folder that holds the item.

**Long operations** show a progress window after half a second; Cancel or
Escape stops it. What was finished stays; a file being copied is removed.
Errors do not stop an operation: they are listed when it ends. Only one
operation runs at a time.

Moves across file systems are a copy followed by deleting the originals,
and an original is kept if any of it could not be copied.

### The Trash

Move to Trash uses the freedesktop.org Trash in `~/.local/share/Trash`
(`$XDG_DATA_HOME/Trash`), the one other desktops use, so items can be
restored from either. Only files on the same file system as the Trash can
go there; for the others the file manager asks whether to delete them
permanently instead.

The Trash window (Go > Trash, or Trash in the toolchest) lists each item
with its original location and the time it was deleted.

- **Restore** puts the selected items back where they were, making missing
  folders on the way; a name taken there is asked about as when pasting.
- **Delete Permanently** removes the selected items.
- **Empty Trash** removes everything, after asking.

### Opening files from a shell

`ukiyoe-open FILE...` opens files by their type, exactly as the file
manager does. `ukiyoe-open --type FILE...` prints each file's type instead,
and `ukiyoe-open --check PATH` reports a filetypes file's errors.
`--filetypes PATH` reads that file in place of your own filetypes file.
It exits with 1 if any file could not be opened.

## chestrc reference

The toolchest's menus are read from the first of:

1. `ukiyoe --chestrc PATH`, if given (a missing file is an error);
2. `$XDG_CONFIG_HOME/ukiyoe/chestrc`, by default
   `~/.config/ukiyoe/chestrc`;
3. the installed default, `share/ukiyoe/chestrc`;
4. a copy of the default built into the server.

To make your own, copy the default ([`data/chestrc`](../data/chestrc)) to
`~/.config/ukiyoe/chestrc` and edit it. **Reload Toolchest** (`f.restart`)
reads it again. A file with errors is reported in the log with line
numbers, and the menus stay as they were. Check a file without a running
server with:

```sh
ukiyoe --check-chestrc ~/.config/ukiyoe/chestrc
```

It prints `path:line: error|warning: message` for each problem and exits
with 0 if the server would load the file.

The format is the one IRIX 4Dwm and mwm use for menus, so most old
`.4Dwmrc` menu sections load unchanged.

### Menus

```
# The panel: one button per item.
Menu ToolChest
{
    "&Desktop"          f.menu Desktop
    "&Applications"     f.menu Applications
}

Menu Applications
{
    "Programs"          f.title
    "&Files"            f.checkexec "ukiyoe-files"
    "&Editor"           f.exec "ukiyoe-demo ~/notes.txt"
    no-label            f.separator
    "&More"             f.menu More
}
```

- A file must have a menu named `ToolChest`: its items are the panel's
  buttons. A button with `f.menu` opens that menu; one with `f.exec` runs
  its command when clicked.
- `Menu NAME` is followed by `{`, on the same line or the next, and the
  menu ends with `}` alone on a line.
- Each line in a menu is one item: a label, then a function and its
  argument.
- Menus can open other menus up to 4 levels below the panel. A menu may not
  contain itself, however indirectly.

### Labels

- A label is a quoted string (`"Log Out"`), a single bare word (`Files`),
  or `no-label` for a separator.
- `&` marks the letter that chooses the item from the keyboard and is
  shown underlined; `&&` is a plain `&`. An mwm-style mnemonic, `_X` after
  the label, is used when there is no `&`.
- In quoted strings, `\"` is a quote and `\\` a backslash.
- An mwm accelerator after the label is accepted but ignored, with a
  warning: the toolchest has no accelerators.

### Functions

| Function | Argument | |
|---|---|---|
| `f.exec` | command | run it with `/bin/sh -c` |
| `f.checkexec` | command | the same, but the item is disabled when the program is not installed |
| `f.menu` | menu name | open that menu |
| `f.separator` | | a line between items |
| `f.title` | | a heading that cannot be chosen |
| `f.quit` | | log out, after asking |
| `f.restart` | | read the chestrc again |
| `f.nop` | | a disabled item |

- A command is one quoted string or the rest of the line. `! command` is
  short for `f.exec command`, and `f.exec.sh`, `f.checkexec.sh` and
  `f.quit_mwm` are accepted as the same functions.
- Commands run in the home folder with `UKIYOE_DISPLAY` set, so `~`,
  pipes, `&&` and variables work as in a shell.
- `f.checkexec` looks at the command's first word, after skipping
  `NAME=value` assignments and `exec`. A word with a `/` must be an
  executable file; any other is looked up on `PATH`.
- Other 4Dwm functions (`f.raise`, `f.beep` and so on) are shown as
  disabled items, with a warning, so an old file still loads.

### Comments and lines

- `#` or `!` at the start of a line begins a comment, and `#` after a word
  ends the line.
- A `\` at the end of a line joins the next line to it.
- `Keys` and `Buttons` sections, from a `.4Dwmrc`, are skipped with a
  warning.

### Limits

64 menus, 1024 items in all, 4 levels of menus below the panel, labels of
255 bytes, commands of 4096 bytes, lines of 8192 bytes and files of 1 MiB.
Labels must be valid UTF-8 without control characters.

## filetypes reference

A file's type gives the name the file manager shows for it, its icon and
the command that opens it. Types are read from:

1. your own file: `$XDG_CONFIG_HOME/ukiyoe/filetypes`, by default
   `~/.config/ukiyoe/filetypes`, or instead the file named by
   `--filetypes PATH` (for `ukiyoe-files` and `ukiyoe-open`);
2. the installed default, `share/ukiyoe/filetypes`, else a copy built in.

All of them are read, in that order, and a file's type is the **first**
type that matches it, so your own types come before the default ones. You
only need to write the types you want to add or change. A file with errors
is skipped as a whole and reported; check one with
`ukiyoe-open --check PATH`.

```
# Open my notes with Notes, and PDFs with a viewer.
Type Notes
{
    Label   "Notes"
    Icon    text
    Name    "*.notes" "TODO"
    Open    "ukiyoe-demo %f"
}

Type PDF
{
    Label   "PDF document"
    Icon    document
    Name    "*.pdf"
    Open    "my-pdf-viewer --page 1 %f"
}
```

| Keyword | Value | Default |
|---|---|---|
| `Label` | the name the file manager shows, quoted | the type's name |
| `Icon` | `folder`, `document`, `text`, `image`, `program`, `archive`, `trash-empty` or `trash-full` | `document` |
| `Kind` | `file`, `program` (an executable file), `folder`, `special` (a device, socket, fifo or broken link) or `any` | `file` |
| `Name` | one or more quoted patterns; may be repeated | any name |
| `Open` | the command that opens a file, quoted | none |

- **Patterns** match the file's name, in either case: `*` matches any run
  of characters, `?` one character, `[a-z]` one from a set or range,
  `[!a]` one not in it, and `\` makes the next character plain.
- **Kinds:** links are followed, and a link shows a small arrow on its
  icon. A program is also a file, so `Kind file` types match executables
  that no `Kind program` type took first.
- **Open** runs through `/bin/sh -c` in the home folder. `%f` is the file's
  absolute path, already quoted for the shell (never put quotes around
  it); `%%` is a `%`. A command without `%f` gets the path at its end.
- A type without `Open` shows its label and icon, and opening the file says
  that nothing opens it.
- When nothing matches, a file is a "Document", a folder a "Folder" and
  anything else a "Special file", with no command.
- `#` starts a comment, a `\` at the end of a line joins the next, and
  in quoted strings `\"` is a quote and `\\` a backslash.

The default types are in [`data/filetypes`](../data/filetypes): folders
open in `ukiyoe-files`, programs run, text and source files open in Notes
(`ukiyoe-demo`), and images, archives and special files are recognised
but have no command yet.

## Environment

| Variable | Used for |
|---|---|
| `UKIYOE_DISPLAY` | the socket programs connect to; set by the server for everything it starts. `--display NAME` overrides it |
| `XDG_RUNTIME_DIR` | where the server's socket lives (`$XDG_RUNTIME_DIR/ukiyoe-0`; without it, `/tmp/ukiyoe-UID/ukiyoe-0`) |
| `XDG_CONFIG_HOME` | your `ukiyoe/chestrc` and `ukiyoe/filetypes` (default `~/.config`) |
| `XDG_DATA_HOME` | the Trash (default `~/.local/share`) |
| `HOME` | where programs start, and `~` |
| `PATH` | where commands are found; the server puts its own folder first |
| `XKB_DEFAULT_LAYOUT` | the keyboard layout on the console (or `--kb-layout`) |
| `DSP_FD` | on Belka, the display connection `ukdm` hands the session |
| `DSP_SOCKET` | on Belka without `DSP_FD`, the display driver's socket (default `/var/run/display`) |
| `UKIYOE_EVDEV` | on Belka, the evdev devices to read (colon-separated) instead of all of `/dev/input`, not grabbed; for tests |

## Installed files

`cmake --install build` (with `--prefix` to choose where) installs:

| Path | |
|---|---|
| `bin/ukiyoe` | the server and desktop |
| `bin/ukiyoe-files`, `bin/ukiyoe-open` | the file manager and the opener |
| `bin/ukiyoe-demo`, `bin/ukiyoe-gallery`, `bin/ukiyoe-hello` | the demonstration programs |
| `share/ukiyoe/chestrc`, `share/ukiyoe/filetypes` | the defaults |
| `share/ukiyoe/fonts` | the compiled fonts and their licences |
| `lib`, `include/ukiyoe` | the libraries and headers, for writing programs |
| `share/doc/ukiyoe/html` | these guides as HTML, when built from a release tarball |
| `sbin/ukdm`, `etc/ukdm.conf`, `share/man/man8/ukdm.8` | the display manager, on Belka only |
