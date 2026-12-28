# Using the Ukiyo-e desktop

This guide covers the desktop: starting a session, the toolchest, windows,
the file manager, the terminal, and the files that shape them: `chestrc`
(the toolchest's menus), `filetypes` (how files are shown and opened) and
`termrc` (the terminal's colors and shell). Each program and file also
has a manual page, installed for `man`: ukiyoe(1), ukiyoe-files(1),
ukiyoe-open(1), ukiyoe-term(1), ukiyoe-chestrc(5), ukiyoe-filetypes(5)
and ukiyoe-termrc(5).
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

### Logging in with ukdm

`ukdm` is the display manager, on Belka and on Linux. Run by root (at
boot, or `ukdm -f` to watch it), it shows a login panel and starts your
session once your password is checked. The session is your `~/.session`
if it is executable (a program, or a script for `/bin/sh`), else the
`session` command in `ukdm.conf`, `exec ukiyoe` by default. It runs as
you, in your home folder, with its output in `~/.session-errors` and a
runtime folder in `XDG_RUNTIME_DIR`. When it ends, the login panel shows
again.

- **On Belka** `ukdm` starts the display driver and hands your session
  its connection as descriptor 3, named by `DSP_FD`. The input devices
  are yours while the session runs, for `ukiyoe` to open; when it ends
  they are root's again, and whatever still has them open loses them
  before the login shows.
- **On Linux** it shows the login on its own VT (7 by default), drawing
  through KMS, and lets the GPU go when your session starts, for
  `ukiyoe` to take. Built with PAM, it checks the password and opens the
  session through the `ukdm` PAM service; with `pam_systemd` there (the
  installed `/etc/pam.d/ukdm` uses the same modules as `login`), the
  session is a logind session, so `ukiyoe` takes the GPU and input
  through logind and can switch VTs. Without PAM you need to be in the
  `video` and `input` groups.

`ukdm -n` checks `ukdm.conf` and `ukdm -p` shows the display it would
use. The ukdm(8) manual page has the details and the settings.

## The toolchest

The panel at the top-left of the desktop is the toolchest. Each of its
buttons opens a menu; the default one has two:

- **Desktop:** Home Folder, Trash, Root Folder, Open Unix Shell (a
  terminal), Reload Toolchest and Log Out.
- **Applications:** Files, Terminal, Notes and Sketch (`ukiyoe-demo`),
  Widget Gallery and Hello.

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

## The terminal

`ukiyoe-term` opens a terminal window running your shell; **Open Unix
Shell** in the toolchest does the same. The window closes when the shell
ends. One process holds all its windows.

```sh
ukiyoe-term                                   # your shell
ukiyoe-term --geometry 100x40 -bg indigo -fg cream
ukiyoe-term --title Top -e top -d 2           # a program instead
```

| Option | |
|---|---|
| `-fg`, `-bg`, `-cr COLOR` | the text, background and cursor colors, over the termrc |
| `--geometry COLSxROWS` | the size in characters |
| `--title TITLE` | the title, until the program sets one |
| `--login` | start the shell as a login shell |
| `-e PROGRAM ARGS...` | run a program instead of the shell; must come last |
| `--config PATH` | read this in place of your own termrc |
| `--check PATH` | report a termrc file's errors and exit |

It emulates what programs expect of `TERM=xterm-256color`: cursor
movement, scrolling regions, the alternate screen of full-screen
programs, 16, 256 and 24-bit colors, bold, underline, reverse and
strike-through, line drawing, wide characters and combining marks,
titles and bracketed paste. Text is drawn in the server's monospace face,
GNU Unifont, 8 by 16 pixels a character. Mouse reporting is not supported:
the mouse always selects.

| Keys | |
|---|---|
| Shift+Page Up, Shift+Page Down | scroll back a page, and forward |
| Shift+Home, Shift+End | the oldest line kept, and the bottom |
| Ctrl+Shift+C, Ctrl+Shift+V | copy, paste |
| Ctrl+Shift+A | select everything, the scrollback included |
| Ctrl+Shift+N, Ctrl+Shift+W | a new window, close this one |

Every other key goes to the program, Tab, F10 and Alt with any letter
included (so the menu bar opens only with the mouse), apart from the
desktop's own Alt+Space, Alt+F4 and Alt+F1. Alt with a key sends Escape
first; Backspace sends DEL (or Ctrl+H, as the termrc says)
and Ctrl+Backspace the other.

Drag to select, double-click for a word and triple-click for a line. A
selection is copied to the clipboard at once, as in X terminals; the
middle button pastes, the wheel scrolls back and the right button opens
the Edit menu. **Options > Reload Settings** reads the termrc again and
recolors every window; **Reset Terminal** clears a confused screen.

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
(`ukiyoe-demo`), and images, archives and special files are recognized
but have no command yet.

## termrc reference

The terminal starts from built-in settings, then reads the installed
`share/ukiyoe/termrc`, then `$XDG_CONFIG_HOME/ukiyoe/termrc` (by default
`~/.config/ukiyoe/termrc`) or the file `--config` names. Each file changes
only the settings it names, so yours needs only what differs; `-fg`,
`-bg` and `-cr` win over all of them. The installed file,
[`data/termrc`](../data/termrc), lists every setting with its default
and has other color schemes to copy.

```
# Light text on the desktop's indigo.
background      #1D2B5C
foreground      cream
cursor          #F0C000       # a yellow block
cursor-text     indigo
selection       #4A5A8C
selection-text  white
scrollback      5000
```

Each line is a setting and its value. `#` at the start of a line, or after
a blank following the value, begins a comment. A line with an unknown
setting is a warning and one with a bad value an error; both are reported
with the line number and skipped. `ukiyoe-term --check PATH` checks a file.

| Setting | Default | |
|---|---|---|
| `background`, `foreground` | `#E8E4D8`, `#000000` | the screen and its text |
| `cursor`, `cursor-text` | `#1D2B5C`, `#E8E4D8` | the cursor's block and the character in it |
| `selection`, `selection-text` | `#98A6C6`, `#000000` | selected text |
| `bold` | `none` | a color for bold text in the default color, or `none` |
| `bold-bright` | `no` | draw bold text in colors 0-7 with the bright 8-15 |
| `color0` ... `color15` | darkened a little for a light background | the 16 colors programs choose from |
| `columns`, `rows` | 80, 24 | a new window's size, 2 to 500 |
| `scrollback` | 1000 | lines kept, 0 to 100000 |
| `shell` | `default` | an absolute path, or `default`: `$SHELL`, else the password file's |
| `login-shell` | `no` | start the shell as a login shell |
| `term` | `xterm-256color` | the `TERM` programs see |
| `backspace` | `del` | what Backspace sends: `del` or `bs` (Ctrl+H) |
| `bell` | `visible` | flash the window, or `none` |

A color is `#RGB`, `#RRGGBB`, `rgb:R/G/B` (one to four hex digits a
channel), or a name: `black`, `red`, `green`, `yellow`, `blue`, `magenta`,
`cyan`, `white`, `gray`, each also with `bright` in front, and the
desktop's own `indigo` and `cream`. Reload Settings applies colors and
the scrollback to open windows; the other settings apply to new ones.

## Environment

| Variable | Used for |
|---|---|
| `UKIYOE_DISPLAY` | the socket programs connect to; set by the server for everything it starts. `--display NAME` overrides it |
| `XDG_RUNTIME_DIR` | where the server's socket lives (`$XDG_RUNTIME_DIR/ukiyoe-0`) |
| `XDG_CONFIG_HOME` | your `ukiyoe/chestrc`, `ukiyoe/filetypes` and `ukiyoe/termrc` (default `~/.config`) |
| `SHELL` | the terminal's shell, unless the termrc names one |
| `XDG_DATA_HOME` | the Trash (default `~/.local/share`) |
| `HOME` | where programs start, and `~` |
| `PATH` | where commands are found; the server puts its own folder first |
| `XKB_DEFAULT_LAYOUT` | the keyboard layout on the console (or `--kb-layout`) |
| `DSP_FD` | on Belka, the display connection `ukdm` hands the session |
| `XDG_SEAT`, `XDG_VTNR` | on Linux, the seat and VT `ukdm` gives the session |

## Installed files

`cmake --install build` (with `--prefix` to choose where) installs:

| Path | |
|---|---|
| `bin/ukiyoe` | the server and desktop |
| `bin/ukiyoe-files`, `bin/ukiyoe-open` | the file manager and the opener |
| `bin/ukiyoe-term` | the terminal |
| `bin/ukiyoe-demo`, `bin/ukiyoe-gallery`, `bin/ukiyoe-hello` | the demonstration programs |
| `share/ukiyoe/chestrc`, `share/ukiyoe/filetypes`, `share/ukiyoe/termrc` | the defaults |
| `share/man/man1`, `man3`, `man5` | the manual pages |
| `share/ukiyoe/fonts` | the compiled fonts and their licenses |
| `lib`, `include/ukiyoe` | the libraries and headers, for writing programs |
| `share/doc/ukiyoe/html` | these guides as HTML, when built from a release tarball |
| `sbin/ukdm`, `etc/ukdm.conf`, `share/man/man8/ukdm.8` | the display manager, on Belka and Linux (and `etc/pam.d/ukdm` with PAM) |
