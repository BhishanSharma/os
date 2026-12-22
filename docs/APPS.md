# Writing a desktop app

An app is a folder in `apps/`. The build turns every folder with an
`app.cfg` into a program on the system disk and puts it in the Dock: you
don't need to edit the Makefile, the window server or a list anywhere.

```
apps/
  paint/
    app.cfg        what the Dock shows: name, icon, place
    main.c         the program (any number of .c and .h files)
    icon.png       its own icon (optional)
```

## Quick start

```powershell
python scripts/new-app.py clock "Clock"     # makes apps/clock/ from a template
.\build.ps1                                 # build, then boot in QEMU
```

Log in, and Clock is at the end of the Dock. Click it to open the window.
`.\build.ps1 -Usb` writes the same build to a USB stick for a real PC (see
`scripts/write-usb.ps1`).

The name (`clock`) is the program's file name: 1-8 lower-case letters or
digits, starting with a letter. Typing `clock` in Terminal also starts it.

## app.cfg

```ini
# Clock: the time, big
name = Clock          # in the Dock and the menu bar
icon = clock          # an icon in ICONS.BIN (see "Icons")
dock = 7              # its place in the Dock, lower is further left; leave out: not in the Dock
color = 5E5CE6        # the drawn icon's colour (RRGGBB) when there is no picture
```

`scripts/mkdock.sh` reads these at build time and writes `DOCK.CFG`, which the
window server reads when it starts.

## Views: the easy way (`view.h`)

Describe the window once as a tree of components, then change their state;
the toolkit redraws only what changed (a table only the rows whose text
changed) and lays everything out for you, at any size and in Dark mode. Like
React: state in, minimal redraw out. Problem Report (`user/programs/crashrep.c`)
and Activity Monitor (`apps/activity/main.c`) are built this way.

```c
#include <stdio.h>
#include <view.h>

static view_t *count;

static void more(view_t *button) {
    static int n;
    char text[16];
    snprintf(text, sizeof(text), "Clicked %d times", ++n);
    v_set_text(count, text);                    // redraws this label, nothing else
}

int main(void) {
    int S = ui_scale();
    ui_window win;
    if (ui_open(&win, "Counter", 320 * S, 140 * S) < 0) return 1;
    view_t *root = v_box(0, V_COLUMN);          // the window: a column, 16 pt margins
    count = v_label(root, "Not clicked yet");
    view_t *row = v_box(root, V_ROW);
    v_spacer(row);                              // pushes the button to the right
    v_button(row, "More", more)->flags = UI_BTN_DEFAULT;   // Return clicks it
    return v_run(&win, root, 0, 0);             // until the window is closed
}
```

| Component | |
| --------- | - |
| `v_box(parent, V_COLUMN / V_ROW)` | holds others; `pad`, `gap` (points), `align` (`V_START`, `V_CENTER`, `V_END`, `V_STRETCH`) |
| `v_label`, `v_text` | a line of text, a wrapped paragraph; `style = UI_BOLD`, `color = UI_C_SECONDARY` |
| `v_button(parent, "OK", fn)` | calls `fn` when clicked; `flags`: `UI_BTN_DEFAULT`, `UI_BTN_DISABLED` |
| `v_icon(parent, "folder", 48)` | an icon |
| `v_table(parent, cols, heads, widths, cell)` | rows from your data: `cell(t, row, col, out, max)` fills in a cell; `v_table_rows(t, n)` after the data changes, `on_select` for clicks |
| `v_field(parent, "text", on_enter)` | a text field; `on_change` on each key, `hint` a placeholder, `flags = V_SECRET` for passwords |
| `v_slider(parent, 50, on_change)` | 0-100 in `value` |
| `v_custom(parent, draw, event)` | anything else: `draw(v, canvas)` paints `[v->x, v->y, v->w, v->h]`, `event(v, e)` gets the mouse (x, y inside it) and, with `focusable = 1`, the keys; call `v_dirty(v)` to have it drawn again |
| `v_spacer(parent)` | takes the space left |

More: `scale = 2` for a big title; tables take `row_icon`, `row_header`
(section headings), `on_open` (double-click or Return) and `flags = V_INSET`
(a sidebar); `v_show(v, 0)` hides a view (its space goes to the others);
`v_clear(box)` empties a box to fill it again; `on_key` on any view gets the
keys nothing inside it used (shortcuts); `v_update()` draws now, before
something slow; `v_alert(icon, title, message)` shows a small message window.

`on_menu` on any view is its right click: call `v_menu(items, n, x, y)` in it, which
returns the `id` chosen. `v_ask`, `v_prompt`, `v_file_open` and `v_file_save` ask in
place of the window's contents and return when answered (`v_sheet` does so with any
tree of yours). `files.h` copies, moves and deletes whole folders and has the Trash.
Every app in `apps/` is built this way: Paint, Terminal and
Console show how a custom view does the drawing that no component can.

Set `flex = 1` on a view to give it the space left in its box (several
share it by their `flex`). Change state only through `v_set_text`,
`v_set_flags`, `v_set_color`, `v_table_rows`, `v_table_select`: they redraw
only if the value really changed. `v_run(&win, root, 1000, tick)` also calls
`tick` every second (refresh your data there); `v_quit(code)` ends it.

## The program, drawn by hand

Every app has the same shape: open a window, draw, wait for an event, draw
again. Views (above) do this for you; drawing by hand gives full control
(Paint, Terminal). This is the template that `new-app.py` writes, shortened:

```c
#include <stdio.h>
#include <os.h>      // files, time, processes, network: the system calls
#include <ui.h>      // windows, drawing, text, widgets

static ui_window win;
static int S;        // 1, or 2 on a large screen: multiply every size by it

static void draw(void) {
    ui_canvas *c = &win.c;                      // c->w, c->h: the window's size now
    ui_fill(c, 0, 0, c->w, c->h, UI_WHITE);
    ui_text_bold(c, 20 * S, 20 * S, "Hello", UI_TEXT, S);
    ui_button(c, 20 * S, 50 * S, 120 * S, 32 * S, "Click me", S, 0);
    ui_present(&win);                           // show it
}

int main(void) {
    S = ui_scale();
    if (ui_open(&win, "Clock", 420 * S, 280 * S) < 0) return 1;   // no desktop
    ui_set_resizable(&win);                     // the green button and the edges may resize it
    draw();
    for (;;) {
        struct ws_event e;
        ui_wait(&win, &e, 0);                   // sleep until something happens
        if (e.type == WS_EV_CLOSE) return 0;
        if (e.type == WS_EV_DOWN && ui_inside(e.x, e.y, 20 * S, 50 * S, 120 * S, 32 * S))
            ;                                   // the button was clicked
        draw();
    }
}
```

### Events (`struct ws_event`, from `ui_wait` or `ui_poll`)

| type           | meaning                                   | fields                         |
| -------------- | ----------------------------------------- | ------------------------------ |
| `WS_EV_DOWN`   | mouse button pressed                      | `x`, `y` in the window, `key`: which (`MOUSE_BUTTON_LEFT`, `_RIGHT`, `_MIDDLE`) |
| `WS_EV_UP`     | released                                  | `x`, `y`, `key`: which         |
| `WS_EV_MOVE`   | the pointer moved (over the window, or anywhere while a button pressed in it is held; -1, -1: it left) | `x`, `y`, `buttons` |
| `WS_EV_WHEEL`  | scrolled                                  | `key`: steps, + down / - up    |
| `WS_EV_KEY`    | a key                                     | `key`: `'a'`, `'\n'`, `'\b'`, `27` (Esc), `KEYCODE_UP`/`DOWN`/`LEFT`/`RIGHT`, Ctrl+letter = 1-26; `ui_key_text` gives the character of any key as UTF-8 |
| `WS_EV_RESIZE` | the window has a new size                 | `x`, `y` = width, height (already in `win.c`) |
| `WS_EV_CLOSE`  | the red button or Windows+W                  | -                              |
| `WS_EV_PREFS`  | Dark / Increase Contrast changed          | - (redraw: `ui_color` is already current) |

`ui_wait(&win, &e, ms)` waits up to `ms` (0: no limit) and returns 0 on a
timeout: a clock redraws on the timeout. `ui_poll` never waits (games, video).

### Drawing (`ui.h`)

All coordinates are pixels in the window, colours `0xRRGGBB`.

| Call | |
| ---- | - |
| `ui_fill`, `ui_fill_a` | rectangle, solid or with alpha 0-255 |
| `ui_round`, `ui_round_ex` | rounded rectangle (anti-aliased) |
| `ui_circle`, `ui_frame`, `ui_shadow` | circle, outline, soft shadow |
| `ui_text`, `ui_text_bold`, `ui_text_style(..., UI_MONO)` | text; a line is `16 * S` high, `y` is its top; returns the width |
| `ui_text_width`, `ui_text_block` | measure; wrap a paragraph into a width |
| `ui_icon(c, x, y, size, "folder", 255)` | an icon from ICONS.BIN |
| `ui_copy` | your own pixels (an image) |
| `ui_button`, `ui_textfield`, `ui_list`, `ui_list_icons` | widgets: drawn by you, hit-tested with `ui_inside` |
| `ui_clip`, `ui_noclip` | keep drawing inside a rectangle |
| `ui_set_title` | change the title bar |

Colours are semantic, as in macOS: ask `ui_color(token)` for what a colour is
*for* (`UI_C_LABEL`, `UI_C_SECONDARY`, `UI_C_CONTENT`, `UI_C_SIDEBAR`,
`UI_C_SEPARATOR`, `UI_C_ACCENT`, ... see `ui.h`) and it gives the right value for
the light or dark appearance and for Increase Contrast. Ask every time you
draw (never keep the value) and redraw on `WS_EV_PREFS`. The older names
`UI_WINDOW`, `UI_TEXT`, `UI_DIM`, `UI_ACCENT`, `UI_BORDER` are tokens too;
`UI_WHITE` is a literal white (text on the accent, a paper canvas).
`ui_pref(UI_PREF_DARK)` tells you if the user chose the dark appearance.

### The system (`os.h`)

Files: `open`, `read`, `write`, `close` (saved at close), `stat`, `listdir`,
`mkdir`, `unlink`. Time: `uptime_ms`, `gettime`, `sleep_ms`. Programs:
`spawn("textedit", argv, 0)` opens another app. Threads: `thread_create`,
`mutex_lock`. Network: `resolve`, `net_connect`, `net_send`, `net_recv`.
Sound: `sound_open`, `sound_write` (`apps/music` shows how). The comments in
`user/include/os.h` explain each one; `docs/USERSPACE.md` covers more.

`printf` writes to the text console (and the serial port): use it for
debug output, which shows up in the test logs.

## Rules of thumb

- **No floating point** in your own app code. Apps are built with
  `-mgeneral-regs-only`, so use integers (fixed point, `* 1000`).
  - Code ported from elsewhere may use floating point. The Makefile then
    builds that file with SSE allowed: see `apps/music` and `apps/video`.
  - The C library covers what ports usually need: `string.h`, `stdio.h`
    (`printf` with `%f`, `sscanf`), `stdlib.h` (`strtod`, `qsort`,
    `posix_memalign`), `math.h`, `time.h`, `errno.h`, `inttypes.h`.
  - Look in `user/include` for what exists.
- **Multiply sizes by `S`** (`ui_scale()`), so the app looks right on a
  1080p laptop and on a 4K screen.
- **Lay out from `win.c.w` and `win.c.h`**, not from the size you asked for:
  a small screen gives a smaller window, and the green button resizes it.
- **Wait, don't spin.** Use `ui_wait`; a loop with `ui_poll` needs a
  `sleep_ms` in it, or it takes a whole CPU core.
- Programs run as the user who logged in: they may write only in their home
  folder (`/HOME/NAME`) and `/TMP`.

## Icons

The icons live in `targets/x86_64/ramdisk/ICONS.BIN`, made by
`python scripts/gen-icons.py` (needs Pillow: `pip install pillow`). It takes
the icons in `third_party/icons/` and every `apps/NAME/icon.png` (a square
PNG with transparency, 512 x 512 or bigger), which becomes the icon `NAME`.
Run it after adding or changing an icon and commit `ICONS.BIN` with it.

Only use pictures you are allowed to share (your own, or under a licence
such as MIT or CC-BY), and say where they come from in the commit.

## Testing

```text
python tests/qemu/run_tests.py apps     every app in apps/ starts and quits cleanly
python tests/qemu/run_tests.py          everything (about 5 minutes)
```

The `apps` test opens every app at once on the desktop and fails if one
crashes; its screenshot is `build/test/qemu/apps.png`. Run it before sending
your change.

## Where the parts are

| | |
| - | - |
| `apps/*/` | the desktop apps (Files is `finder`) |
| `apps/finder/main.c` | which app opens which file (`pictures`, `movies`, `songs`, `texts`) |
| `apps/video/` | Videos: MPEG-1 by pl_mpeg, everything else by FFmpeg (`ff.c`; LGPL, built by `scripts/build-ffmpeg.sh` from the source in the build image) |
| `user/programs/` | command-line programs and the system's own: `windowserver`, `loginwindow`, `shell`, `launchd` |
| `user/lib/ui.c`, `user/include/ui.h` | drawing and windows |
| `user/include/ws.h` | how a window talks to the window server |
| `src/` | the kernel |