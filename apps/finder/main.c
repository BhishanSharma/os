// finder - Files: browse folders the way the macOS Finder does.
//
//   * a sidebar of places (Home, Temporary, System Disk) that runs the full
//     height of the window,
//   * a toolbar with Back / Forward (a history) and a search field that
//     filters the folder as you type (Ctrl+F focuses it, Esc clears it),
//   * a list with Name, Size and Kind columns, striped rows and a rounded
//     selection (the table's .inset style), sorted by name,
//   * a path bar at the bottom: click a folder in it to go there.
//
// Double-click (or Enter) opens a folder, or a file in the program that shows
// it (pictures in view, videos in video, songs in music, programs in terminal,
// text in textedit; others say no app can open them). Backspace goes up a folder; typing a letter selects the next
// name that starts with it. Colours are semantic tokens (ui_color), so the
// window follows Dark and Increase Contrast.
//
// A right click, or the Actions button, has the rest: New Folder, Rename, Copy,
// Cut, Paste, Move to Trash; in the Trash: Put Back, Delete, Empty Trash. Copy
// and Cut (Ctrl+C, Ctrl+X, Ctrl+V) work from one Files window to another.
// Delete moves to the Trash, Ctrl+E renames, Ctrl+N makes a folder, Ctrl+R reads
// the folder again. Long copies show their progress; Esc stops them.
//
// Built from views (view.h): the sidebar and the list are tables (icons,
// headings), the toolbar has buttons and a search field, the path bar is a
// row of buttons made again for each folder. Changing folder or typing in the
// search only changes their data; the views redraw what differs.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <os.h>
#include <view.h>
#include <files.h>

#define PATH_LEN 256
#define HIST 32
enum { KEY_COPY = 3, KEY_RENAME = 5, KEY_CTRL_F = 6, KEY_NEW = 14, KEY_RELOAD = 18, KEY_PASTE = 22, KEY_CUT = 24 };

static ui_window win;
static struct os_dirent *entries;         /* folders first, then by name (files_list) */
static int count;                         /* entries in the folder */
static int *vis, nvis;                    /* the ones the search shows */
static char trash[FILES_PATH];            /* the Trash's folder ("": none) */
static int in_trash;
static int selected = -1;                 /* a row of vis */
static char cwd[PATH_LEN];
static char query[48];
static int qlen;                          /* the search text */
static char hist[HIST][PATH_LEN];
static int hist_n, hist_pos;
static int S;
static view_t *sidebar, *list, *search, *back_btn, *fwd_btn, *path_bar, *count_lbl;

/* ---- Places (the sidebar) ------------------------------------------------- */

typedef struct {
    const char *label, *icon;
    char path[64];
    int header;
} place_t;
static place_t places[8];
static int nplaces;

static void add_place(const char *label, const char *icon, const char *path, int header) {
    place_t *p = &places[nplaces++];
    p->label = label;
    p->icon = icon;
    p->header = header;
    snprintf(p->path, sizeof(p->path), "%s", path ? path : "");
}

static void init_places(const char *home) {
    add_place("Favorites", 0, 0, 1);
    add_place("Home", "user", home, 0);
    add_place("Temporary", "folder", "/TMP", 0);
    if (trash_folder(trash, sizeof(trash)) < 0) trash[0] = 0;
    else add_place("Trash", "folder", trash, 0);
    add_place("Locations", 0, 0, 1);
    add_place("System Disk", "computer", "/", 0);
}

/* ---- Names, kinds, sizes --------------------------------------------------- */

static int upper(int c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }

static int contains_ci(const char *hay, const char *needle) {
    for (; *hay; hay++) {
        const char *h = hay, *n = needle;
        while (*n && upper((unsigned char)*h) == upper((unsigned char)*n)) {
            h++;
            n++;
        }
        if (!*n) return 1;
    }
    return 0;
}

static int has_ending(const char *name, const char *end) {
    size_t n = strlen(name), e = strlen(end);
    if (n < e) return 0;
    for (size_t i = 0; i < e; i++)
        if (upper((unsigned char)name[n - e + i]) != end[i]) return 0;
    return 1;
}

static int ends_in(const char *n, const char *const *list) {
    for (; *list; list++)
        if (has_ending(n, *list)) return 1;
    return 0;
}

/* Which app opens what (by the name's ending; unknown files by their bytes). */
static const char *const pictures[] = { ".PNG", ".JPG", ".JPEG", ".GIF", ".BMP", ".TGA", ".PSD", ".PPM", ".PGM", 0 };
static const char *const movies[] = { ".MPG", ".MPEG", ".MP4", ".MOV", ".MKV", ".AVI", ".WEBM", ".M4V", 0 };
static const char *const songs[] = { ".MP3", ".MP2", ".WAV", ".M4A", ".AAC", ".OGG", ".FLAC", ".WMA", 0 };
static const char *const texts[] = { ".TXT", ".MD", ".C", ".H", ".CFG", ".INI", ".LOG", ".CSV", ".JSON",
                                     ".XML", ".HTML", ".CSS", ".JS", ".PY", ".SH", ".ASM", ".S", ".CPP", 0 };
static int is_picture(const char *n) { return ends_in(n, pictures); }
static int is_movie(const char *n) { return ends_in(n, movies); }
static int is_song(const char *n) { return ends_in(n, songs); }
static int is_text(const char *n) { return ends_in(n, texts); }
static int is_program(const char *n) { return has_ending(n, ".ELF"); }
static int is_package(const char *n) { return has_ending(n, ".TAPP"); }   /* an app to install (tapp) */

/* No known ending: text if its first 4 KB look like text (no NUL, few control bytes). */
static int looks_like_text(const char *path) {
    int fd = open(path, OPEN_READ);
    if (fd < 0) return 0;
    unsigned char buf[4096];
    long n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n < 0) return 0;
    int odd = 0;
    for (long i = 0; i < n; i++) {
        if (!buf[i]) return 0;
        if (buf[i] < 32 && buf[i] != 10 && buf[i] != 13 && buf[i] != 9) odd++;
    }
    return odd * 50 <= n;
}

static const char *icon_of(const struct os_dirent *e) {
    if (e->is_dir) return "folder";
    if (is_picture(e->name)) return "picture";
    if (is_movie(e->name)) return "video";
    if (is_song(e->name)) return "music";
    if (is_program(e->name)) return "terminal";
    return "file";
}

static const char *kind_of(const struct os_dirent *e) {
    if (e->is_dir) return "Folder";
    if (is_program(e->name)) return "Program";
    if (is_package(e->name)) return "App Package";
    if (is_picture(e->name)) return "Image";
    if (is_movie(e->name)) return "Movie";
    if (is_song(e->name)) return "Audio";
    if (is_text(e->name)) return "Plain Text";
    return "Document";
}

/* Sizes the way the Finder shows them: decimal units, one decimal place. */
static void fmt_size(char *out, size_t n, const struct os_dirent *e) {
    unsigned v = e->size;
    if (e->is_dir) snprintf(out, n, "--");
    else if (v < 1000) snprintf(out, n, "%u bytes", v);
    else if (v < 1000000) snprintf(out, n, "%u.%u KB", v / 1000, (v % 1000) / 100);
    else snprintf(out, n, "%u.%u MB", v / 1000000, (v % 1000000) / 100000);
}

/* ---- The folder -------------------------------------------------------------- */

static void show_count(void) {
    char st[48];
    if (qlen) snprintf(st, sizeof(st), "%d of %d items", nvis, count);
    else snprintf(st, sizeof(st), nvis == 1 ? "%d item" : "%d items", nvis);
    v_set_text(count_lbl, st);
}

static void refilter(void) {
    nvis = 0;
    for (int i = 0; i < count; i++)
        if (!qlen || contains_ci(entries[i].name, query)) vis[nvis++] = i;
    selected = -1;
    list->first_row = 0;
    v_dirty(list);
    v_table_rows(list, nvis);
    v_table_select(list, -1);
    show_count();
}

static void show_path(void);
static void show_history(void);

static void load(void) {
    getcwd(cwd, sizeof(cwd));
    in_trash = trash[0] && path_ci_same(cwd, trash);
    free(entries);
    count = files_list(cwd, &entries);
    if (count < 0) count = 0;
    for (int i = 0; in_trash && i < count; i++)            /* (its own list of where things were) */
        if (!strcmp(entries[i].name, TRASH_LIST)) {
            memmove(entries + i, entries + i + 1, (size_t)(count - i - 1) * sizeof(entries[0]));
            count--;
        }
    int *more = realloc(vis, (size_t)(count + 1) * sizeof(int));
    if (more) vis = more;
    else count = 0;
    refilter();
    const char *base = strrchr(cwd, '/');
    ui_set_title(&win, base && base[1] ? base + 1 : "System Disk");   /* the folder's name */
    show_path();
}

static void push_history(void) {
    if (hist_n && !strcmp(hist[hist_pos], cwd)) return;
    hist_n = hist_n ? hist_pos + 1 : 0;                    /* a new place drops the "forward" ones */
    if (hist_n == HIST) {
        memmove(hist[0], hist[1], sizeof(hist[0]) * (HIST - 1));
        hist_n--;
    }
    snprintf(hist[hist_n++], PATH_LEN, "%s", cwd);
    hist_pos = hist_n - 1;
    show_history();
}

static void clear_search(void) {
    qlen = 0;
    query[0] = 0;
    v_set_text(search, "");
}

static void go(const char *path) {
    if (chdir(path) < 0) return;
    clear_search();
    load();
    push_history();
}

static void go_history(int d) {
    int np = hist_pos + d;
    if (np < 0 || np >= hist_n || chdir(hist[np]) < 0) return;
    hist_pos = np;
    clear_search();
    load();
    show_history();
}

static void open_row(int k) {
    const struct os_dirent *e = &entries[vis[k]];
    if (e->is_dir) {
        go(e->name);
        return;
    }
    char path[PATH_LEN + 64];
    snprintf(path, sizeof(path), "%s%s%s", cwd, cwd[strlen(cwd) - 1] == '/' ? "" : "/", e->name);
    char *app = is_package(path) ? "tapp" : is_picture(path) ? "view" : is_movie(path) ? "video" : is_song(path) ? "music"
              : is_program(path) ? "terminal" : is_text(path) || looks_like_text(path) ? "textedit" : 0;
    if (!app) {                                     /* not text, and no app knows it */
        char line[96];
        snprintf(line, sizeof(line), "No app can open \"%s\"", e->name);
        v_set_text(count_lbl, line);
        return;
    }
    char *argv[] = { app, path, 0 };
    spawn(argv[0], argv, 0);
}

#define MAX_CRUMBS 10
static int n_crumbs;
static char crumb_path[MAX_CRUMBS][PATH_LEN], crumb_label[MAX_CRUMBS][40];

static void build_crumbs(void) {
    char all_path[MAX_CRUMBS * 2][PATH_LEN], all_label[MAX_CRUMBS * 2][40];
    char built[PATH_LEN] = "", part[PATH_LEN];
    int n = 0;
    snprintf(all_path[n], PATH_LEN, "/");
    snprintf(all_label[n++], 40, "System Disk");
    const char *p = cwd;
    while (*p && n < MAX_CRUMBS * 2) {
        while (*p == '/') p++;
        if (!*p) break;
        size_t len = 0;
        while (p[len] && p[len] != '/' && len < PATH_LEN - 1) {
            part[len] = p[len];
            len++;
        }
        part[len] = 0;
        size_t used = strlen(built);
        snprintf(built + used, sizeof(built) - used, "/%s", part);      /* the folder's full path */
        snprintf(all_path[n], PATH_LEN, "%s", built);
        snprintf(all_label[n], 40, "%s", part);                         /* its name, cut to fit */
        n++;
        p += len;
    }
    int start = n > MAX_CRUMBS ? n - MAX_CRUMBS : 0;
    n_crumbs = 0;
    for (int i = start; i < n; i++) {
        snprintf(crumb_path[n_crumbs], PATH_LEN, "%s", all_path[i]);
        snprintf(crumb_label[n_crumbs], 40, "%s", all_label[i]);
        n_crumbs++;
    }
}


/* ---- What the views show -------------------------------------------------------- */

static void crumb_clicked(view_t *b) { go(crumb_path[(int)(long)b->data]); }

static void show_path(void) {                              /* the path bar: a button a folder */
    build_crumbs();
    v_clear(path_bar);
    for (int i = 0; i < n_crumbs; i++) {
        view_t *b = v_button(path_bar, crumb_label[i], crumb_clicked);
        b->data = (void *)(long)i;
        b->want_w = ui_text_width(crumb_label[i], S) / S + 20;
        b->want_h = 24;
    }
    v_spacer(path_bar);
    count_lbl = v_label(path_bar, "");
    count_lbl->color = UI_C_SECONDARY;
    show_count();
}

static void show_history(void) {
    v_set_flags(back_btn, hist_pos > 0 ? 0 : UI_BTN_DISABLED);
    v_set_flags(fwd_btn, hist_pos + 1 < hist_n ? 0 : UI_BTN_DISABLED);
}

static void place_cell(view_t *t, int row, int col, char *out, int max) {
    (void)t;
    (void)col;
    snprintf(out, max, "%s", places[row].label);
}

static const char *place_icon(view_t *t, int row) {
    (void)t;
    return places[row].icon;
}

static int place_header(view_t *t, int row) {
    (void)t;
    return places[row].header;
}

static void place_picked(view_t *t, int row) {
    (void)t;
    go(places[row].path);
}

static void entry_cell(view_t *t, int row, int col, char *out, int max) {
    (void)t;
    const struct os_dirent *e = &entries[vis[row]];
    if (col == 0) snprintf(out, max, "%s", e->name);
    else if (col == 1) fmt_size(out, (size_t)max, e);
    else snprintf(out, max, "%s", kind_of(e));
}

static const char *entry_icon(view_t *t, int row) {
    (void)t;
    return icon_of(&entries[vis[row]]);
}

static void entry_picked(view_t *t, int row) {
    (void)t;
    selected = row;
}

static void entry_opened(view_t *t, int row) {
    (void)t;
    open_row(row);
}

static void back_clicked(view_t *b) { (void)b; go_history(-1); }
static void fwd_clicked(view_t *b) { (void)b; go_history(1); }

static void search_changed(view_t *f) {                   /* filters as you type */
    snprintf(query, sizeof(query), "%s", f->text);
    qlen = (int)strlen(query);
    refilter();
}

static void search_entered(view_t *f) {
    (void)f;
    if (nvis) {
        v_table_select(list, 0);
        selected = 0;
    }
    v_focus(list);
}

static void type_to_select(int ch) {                       /* the next name that starts with it */
    for (int i = 1; i <= nvis; i++) {
        int k = (selected + i + nvis) % nvis;
        if (upper((unsigned char)entries[vis[k]].name[0]) == upper(ch)) {
            selected = k;
            v_table_select(list, k);
            return;
        }
    }
}

/* ---- Copy, move, delete ---------------------------------------------------------- */

/* What was copied or cut, shared by every Files window of the user. */
typedef struct { volatile int cut; char path[FILES_PATH]; } fileclip_t;
static fileclip_t *clip;

static void say(const char *text) { v_set_text(count_lbl, text); }

/* A file's name in the middle of a line (long ones cut). */
static void say_name(const char *before, const char *name, const char *after) {
    char t[128];
    snprintf(t, sizeof(t), "%s\"%.40s%s\"%s", before, name, strlen(name) > 40 ? "..." : "", after);
    say(t);
}

static const char *doing = "Copying ";
static unsigned long said;

/* Long work: say how far it is, four times a second; Esc stops it. */
static int progress(const char *name, unsigned long done) {
    unsigned long now = uptime_ms();
    if (now - said < 250) return 0;
    said = now;
    char t[48];
    if (done) snprintf(t, sizeof(t), ": %lu MB (Esc stops)", done / 1000000);
    else snprintf(t, sizeof(t), "... (Esc stops)");
    say_name(doing, name, t);
    v_update();
    struct ws_event e;
    while (ui_poll(&win, &e))
        if ((e.type == WS_EV_KEY && e.key == 27) || e.type == WS_EV_CLOSE) return 1;
    return 0;
}

static void begin(const char *what) {
    doing = what;
    said = uptime_ms();                                    /* (short work says nothing) */
}

/* The folder again, `name` selected (0: the row that was). */
static void reload(const char *name) {
    int row = selected;
    load();
    for (int i = 0; name && i < nvis; i++)
        if (!strcmp(entries[vis[i]].name, name)) row = i;
    if (row >= nvis) row = nvis - 1;
    selected = row;
    v_table_select(list, row);
    v_focus(list);
}

static void result(const char *what, int r) {              /* after reload: it sets the line under the list */
    if (r >= 0) return;
    char t[128];
    snprintf(t, sizeof(t), "%s: %s", what, files_error(r));
    say(t);
}

static int row_path(char *out) {                           /* the selected thing's path */
    return selected < 0 ? SYSERR_NOENT : path_join(out, FILES_PATH, cwd, entries[vis[selected]].name);
}

static void do_new_folder(void) {
    char path[FILES_PATH], name[128];
    if (files_free_name(path, sizeof(path), cwd, "New Folder") < 0) return;
    snprintf(name, sizeof(name), "%s", path_name(path));
    if (!v_prompt("New Folder", name, sizeof(name), "Create")) return;
    int r = strchr(name, '/') ? SYSERR_BADNAME : path_join(path, sizeof(path), cwd, name);
    if (r == 0) r = path_exists(path) ? SYSERR_EXIST : mkdir(path);
    reload(name);
    result("Cannot make the folder", r);
}

static void do_rename(void) {
    char from[FILES_PATH], to[FILES_PATH], name[128];
    if (row_path(from) < 0) return;
    if (strlen(path_name(from)) >= sizeof(name)) {
        say("This name is too long to change here (use mv in Terminal)");
        return;
    }
    snprintf(name, sizeof(name), "%s", path_name(from));
    if (!v_prompt("Rename", name, sizeof(name), "Rename") || !strcmp(name, path_name(from))) return;
    int r = strchr(name, '/') ? SYSERR_BADNAME : path_join(to, sizeof(to), cwd, name);
    if (r == 0) r = files_move(from, to, 0);
    reload(r == 0 ? name : path_name(from));
    result("Cannot rename it", r);
}

static void do_copy(int cut) {
    char path[FILES_PATH];
    if (!clip || row_path(path) < 0) return;
    snprintf(clip->path, sizeof(clip->path), "%s", path);
    clip->cut = cut;
    say_name(cut ? "Cut " : "Copied ", path_name(path), cut ? ": paste moves it" : "");
}

static void do_paste(void) {
    char from[FILES_PATH], to[FILES_PATH], parent[FILES_PATH];
    if (!clip || !clip->path[0]) return;
    int cut = clip->cut;
    snprintf(from, sizeof(from), "%s", clip->path);
    if (cut && path_parent(parent, sizeof(parent), from) == 0 && path_ci_same(parent, cwd)) return;   /* it is here */
    int r = path_exists(from) ? files_free_name(to, sizeof(to), cwd, path_name(from)) : SYSERR_NOENT;
    begin(cut ? "Moving " : "Copying ");
    if (r == 0) r = cut ? files_move(from, to, progress) : files_copy(from, to, progress);
    if (r == 0 && cut) clip->path[0] = 0;
    reload(r == 0 ? path_name(to) : 0);
    result(cut ? "Cannot move it here" : "Cannot copy it here", r);
}

static void do_trash(void) {
    char path[FILES_PATH];
    if (row_path(path) < 0) return;
    begin("Moving ");
    int r = trash_put(path, progress);
    reload(0);
    if (r == 0) say_name("", path_name(path), " is in the Trash");
    result("Cannot move it to the Trash", r);
}

static void do_delete(void) {                              /* for good: in the Trash only */
    char path[FILES_PATH], q[128];
    if (row_path(path) < 0) return;
    snprintf(q, sizeof(q), "Delete \"%.60s\"?", path_name(path));
    if (!v_ask(q, "It cannot be brought back.", "Delete", "Cancel")) return;
    begin("Deleting ");
    int r = files_delete(path, progress);
    reload(0);
    result("Cannot delete it", r);
}

static void do_restore(void) {
    char to[FILES_PATH];
    if (selected < 0) return;
    begin("Moving ");
    int r = trash_restore(entries[vis[selected]].name, to, sizeof(to), progress);
    reload(0);
    if (r == 0) {
        char t[128];
        snprintf(t, sizeof(t), "Put back: %.100s", to);
        say(t);
    }
    if (r == SYSERR_NOENT) say("Its folder is gone: use Cut, then Paste where it should be");
    else result("Cannot put it back", r);
}

static void do_empty(void) {
    if (!count || !v_ask("Empty the Trash?", "What is in it cannot be brought back.", "Empty Trash", "Cancel")) return;
    begin("Deleting ");
    int r = trash_empty(progress);
    reload(0);
    result("Not all of it could be deleted", r);
}

enum { A_OPEN = 1, A_NEW, A_RENAME, A_COPY, A_CUT, A_PASTE, A_TRASH, A_RESTORE, A_DELETE, A_EMPTY };

static void actions(int x, int y) {
    int none = selected < 0 ? V_ITEM_OFF : 0;
    const v_item normal[] = {
        { "Open", "Enter", A_OPEN, none }, { "Rename...", "Ctrl+E", A_RENAME, none }, { 0 },
        { "Copy", "Ctrl+C", A_COPY, none }, { "Cut", "Ctrl+X", A_CUT, none },
        { "Paste", "Ctrl+V", A_PASTE, clip && clip->path[0] ? 0 : V_ITEM_OFF }, { 0 },
        { "New Folder...", "Ctrl+N", A_NEW, 0 }, { 0 },
        { "Move to Trash", "Delete", A_TRASH, trash[0] ? none : V_ITEM_OFF },
    };
    const v_item trashed[] = {
        { "Put Back", 0, A_RESTORE, none }, { "Cut", "Ctrl+X", A_CUT, none }, { 0 },
        { "Delete...", "Delete", A_DELETE, none }, { "Empty Trash...", 0, A_EMPTY, count ? 0 : V_ITEM_OFF },
    };
    switch (in_trash ? v_menu(trashed, 5, x, y) : v_menu(normal, 10, x, y)) {
    case A_OPEN: open_row(selected); break;
    case A_NEW: do_new_folder(); break;
    case A_RENAME: do_rename(); break;
    case A_COPY: do_copy(0); break;
    case A_CUT: do_copy(1); break;
    case A_PASTE: do_paste(); break;
    case A_TRASH: do_trash(); break;
    case A_RESTORE: do_restore(); break;
    case A_DELETE: do_delete(); break;
    case A_EMPTY: do_empty(); break;
    }
}

static void list_menu(view_t *t, int row, int x, int y) { (void)t; (void)row; actions(x, y); }
static void actions_clicked(view_t *b) { actions(b->x, b->y + b->h + 2 * S); }

/* Keys nothing else took: the folder's shortcuts. */
static int window_key(view_t *v, int k) {
    (void)v;
    if (k == KEY_CTRL_F) v_focus(search);
    else if (k == KEY_COPY && !in_trash) do_copy(0);
    else if (k == KEY_CUT) do_copy(1);
    else if (k == KEY_PASTE && !in_trash) do_paste();
    else if (k == KEY_NEW && !in_trash) do_new_folder();
    else if (k == KEY_RENAME && !in_trash) do_rename();
    else if (k == KEY_RELOAD) reload(0);
    else if (KEYCODE_BASE(k) == KEYCODE_DELETE) in_trash ? do_delete() : do_trash();
    else if (k == 27) {
        clear_search();
        refilter();
    } else if (k == '\b') go("..");
    else if (k > 32 && k < 127 && nvis) type_to_select(k);
    else return 0;
    return 1;
}

int main(int argc, char **argv) {
    S = ui_scale();
    if (ui_open(&win, "Files", 640 * S, 420 * S) < 0) {
        printf("finder: the desktop is not running (type windowserver)\n");
        return 1;
    }
    ui_set_resizable(&win);
    struct os_user u;
    char home[64] = "/";
    char name[32] = "ws.files";
    if (getuser(&u) == 0) {
        if (u.home[0]) snprintf(home, sizeof(home), "%s", u.home);
        snprintf(name, sizeof(name), "ws.files.%u", u.uid);
    }
    clip = shm_map(name, sizeof(*clip));
    init_places(home);

    view_t *root = v_box(0, V_ROW);
    root->pad = root->gap = 0;
    root->on_key = window_key;
    sidebar = v_table(root, 1, 0, 0, place_cell);
    sidebar->flags = V_INSET;
    sidebar->flex = 0;
    sidebar->want_w = 168;
    sidebar->row_h = 30;
    sidebar->bg = UI_C_SIDEBAR;
    sidebar->row_icon = place_icon;
    sidebar->row_header = place_header;
    sidebar->on_select = place_picked;
    v_table_rows(sidebar, nplaces);
    view_t *main_col = v_box(root, V_COLUMN);
    main_col->flex = 1;
    main_col->pad = main_col->gap = 0;
    view_t *bar = v_box(main_col, V_ROW);
    bar->pad = 8;
    bar->gap = 4;
    bar->bg = UI_C_TOOLBAR;
    bar->align = V_CENTER;
    back_btn = v_button(bar, "<", back_clicked);
    fwd_btn = v_button(bar, ">", fwd_clicked);
    v_button(bar, "Actions", actions_clicked);
    search = v_field(bar, "", search_entered);
    search->flex = 1;                                       /* (narrow with the window) */
    search->on_change = search_changed;
    snprintf(search->hint, sizeof(search->hint), "Search");
    static const char *heads[] = { "Name", "Size", "Kind" };
    static const int widths[] = { 230, 90, 100 };
    list = v_table(main_col, 3, heads, widths, entry_cell);
    list->row_icon = entry_icon;
    list->on_select = entry_picked;
    list->on_open = entry_opened;
    list->on_menu = list_menu;
    path_bar = v_box(main_col, V_ROW);
    path_bar->pad = 4;
    path_bar->gap = 2;
    path_bar->align = V_CENTER;

    if (argc > 1) chdir(argv[1]);                           /* "finder /SOME/FOLDER" */
    else chdir(home);                                       /* like the Finder: start at Home */
    load();
    push_history();
    v_focus(list);
    return v_run(&win, root, 0, 0);
}
