// view.c - views: a window as a tree of components (see view.h)
//
// A pass: lay out (if the tree or the window changed), then draw the views
// marked dirty and nothing else. A box that is drawn paints its background,
// so everything inside it is drawn again with it; a view that is not dirty is
// left alone. A table compares each visible row's text with what it showed
// and draws only the rows that differ. ui_present then sends the server just
// the rectangles drawn (ui.c records them).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <os.h>
#include <view.h>
#include <files.h>

static ui_window *win;
static view_t *the_root;                          /* v_run's */
static int S = 1, quit_code = -1, relayout = 1;
static view_t *hot, *pressed, *focus, *grab;      /* under the pointer, button held, keys, dragged */
static unsigned long last_click_ms;
static int (*close_hook)(void);                    /* v_on_close: 0 keeps the window open */

void v_on_close(int (*may_close)(void)) { close_hook = may_close; }
static int last_click_row = -1;

/* ---- Building ------------------------------------------------------------ */

static view_t *make(view_t *parent, int kind) {
    view_t *v = calloc(1, sizeof(view_t));
    if (!v) return 0;
    v->kind = kind;
    v->bg = -1;
    v->color = UI_C_LABEL;
    v->scale = 1;
    v->caret = -1;                                     /* (a field's cursor: at the end) */
    v->selected = -1;
    v->dirty = 1;
    if (parent) {
        v->parent = parent;
        if (parent->last) parent->last->next = v;
        else parent->first = v;
        parent->last = v;
    }
    relayout = 1;
    return v;
}

view_t *v_box(view_t *parent, int dir) {
    view_t *v = make(parent, V_BOX);
    if (!v) return 0;
    v->dir = dir;
    v->gap = 8;
    v->align = V_STRETCH;
    if (!parent) {                                     /* the window: its margins and background */
        v->pad = 16;
        v->bg = UI_C_WINDOW;
    }
    return v;
}

static view_t *with_text(view_t *v, const char *text) {
    if (v && text) snprintf(v->text, sizeof(v->text), "%s", text);
    return v;
}

view_t *v_label(view_t *parent, const char *text) { return with_text(make(parent, V_LABEL), text); }
view_t *v_text(view_t *parent, const char *text) { return with_text(make(parent, V_TEXT), text); }

view_t *v_button(view_t *parent, const char *label, void (*on_click)(view_t *v)) {
    view_t *v = with_text(make(parent, V_BUTTON), label);
    if (v) v->on_click = on_click;
    return v;
}

view_t *v_icon(view_t *parent, const char *name, int size) {
    view_t *v = with_text(make(parent, V_ICON), name);
    if (v) v->want_w = v->want_h = size;
    return v;
}

view_t *v_spacer(view_t *parent) {
    view_t *v = make(parent, V_BOX);
    if (v) v->flex = 1;
    return v;
}

view_t *v_table(view_t *parent, int cols, const char *const *heads, const int *widths, v_cell_fn cell) {
    view_t *v = make(parent, V_TABLE);
    if (!v) return 0;
    v->cols = cols > V_MAX_COLS ? V_MAX_COLS : cols;
    for (int i = 0; i < v->cols; i++) {
        v->heads[i] = heads ? heads[i] : 0;
        v->col_w[i] = widths ? widths[i] : 100;
    }
    v->cell = cell;
    v->row_h = 24;
    v->flex = 1;
    v->bg = UI_C_CONTENT;
    return v;
}

view_t *v_field(view_t *parent, const char *text, void (*on_enter)(view_t *v)) {
    view_t *v = with_text(make(parent, V_FIELD), text);
    if (v) v->on_enter = on_enter;
    return v;
}

view_t *v_slider(view_t *parent, int value, void (*on_change)(view_t *v)) {
    view_t *v = make(parent, V_SLIDER);
    if (!v) return 0;
    v->value = value;
    v->on_change = on_change;
    return v;
}

view_t *v_custom(view_t *parent, void (*draw)(view_t *v, ui_canvas *c),
                 int (*event)(view_t *v, const struct ws_event *e)) {
    view_t *v = make(parent, V_CUSTOM);
    if (!v) return 0;
    v->draw = draw;
    v->event = event;
    v->flex = 1;
    return v;
}

static void forget(view_t *v) {                        /* the toolkit's pointers to a view going away */
    if (hot == v) hot = 0;
    if (pressed == v) pressed = 0;
    if (focus == v) focus = 0;
    if (grab == v) grab = 0;
}

static void free_tree(view_t *v) {
    for (view_t *c = v->first, *n; c; c = n) {
        n = c->next;
        free_tree(c);
    }
    forget(v);
    free(v);
}

void v_clear(view_t *v) {
    if (!v) return;
    for (view_t *c = v->first, *n; c; c = n) {
        n = c->next;
        free_tree(c);
    }
    v->first = v->last = 0;
    v->dirty = 1;
    relayout = 1;
}

/* ---- State --------------------------------------------------------------- */

void v_dirty(view_t *v) {
    if (v) v->dirty = 1;
}

void v_set_text(view_t *v, const char *text) {
    if (!v || !text || !strcmp(v->text, text)) return;   /* the same: nothing to draw */
    snprintf(v->text, sizeof(v->text), "%s", text);
    v->caret = -1;                                     /* (the cursor to the end) */
    v->dirty = 1;
    if (v->kind == V_LABEL || v->kind == V_TEXT || v->kind == V_BUTTON) relayout = 1;   /* (its size) */
}

void v_set_flags(view_t *v, int flags) {
    if (!v || v->flags == flags) return;
    v->flags = flags;
    v->dirty = 1;
}

void v_set_color(view_t *v, int role) {
    if (!v || v->color == role) return;
    v->color = role;
    v->dirty = 1;
}

void v_set_value(view_t *v, int value) {
    if (!v || v->value == value) return;
    v->value = value;
    v->dirty = 1;
}

void v_show(view_t *v, int shown) {
    if (!v || v->hidden == !shown) return;
    v->hidden = !shown;
    if (v->hidden) forget(v);
    if (v->parent) v->parent->dirty = 1;               /* what was under it, or room for it */
    v->dirty = 1;
    relayout = 1;
}

void v_focus(view_t *v) {
    if (v == focus) return;
    if (focus) focus->dirty = 1;
    focus = v;
    if (focus) focus->dirty = 1;
}

void v_table_rows(view_t *t, int rows) {
    if (!t) return;
    t->rows = rows;
    if (t->selected >= rows) t->selected = -1;
    t->recheck = 1;
}

static int head_h(const view_t *t) { return t->heads[0] ? 28 * S : 0; }
static int visible_rows(const view_t *t) {
    int n = (t->h - head_h(t)) / (t->row_h * S);
    return n < 0 ? 0 : n > V_MAX_ROWS ? V_MAX_ROWS : n;
}

void v_table_select(view_t *t, int row) {
    if (!t || t->selected == row) return;
    t->selected = row;
    int vis = visible_rows(t);
    if (row >= 0 && vis > 0) {                         /* into view */
        if (row < t->first_row) t->first_row = row, t->dirty = 1;
        if (row >= t->first_row + vis) t->first_row = row - vis + 1, t->dirty = 1;
    }
    t->recheck = 1;
}

void v_quit(int code) { quit_code = code; }

/* ---- Layout -------------------------------------------------------------- */

static void natural(view_t *v, int avail, int *w, int *h) {
    int ts = S * v->scale;
    *w = *h = 0;
    switch (v->kind) {
    case V_LABEL:
        *w = ui_text_style_width(v->text, ts, v->style);
        *h = ui_leading(ts);
        break;
    case V_TEXT:
        *w = avail;
        *h = ui_text_block(0, 0, 0, avail, v->text, 0, ts, v->style);
        break;
    case V_BUTTON:
        *w = ui_text_width(v->text, S) + 32 * S;
        if (*w < 96 * S && v->text[1]) *w = 96 * S;   /* (one letter: a small square) */
        if (*w < 30 * S) *w = 30 * S;
        *h = 30 * S;
        break;
    case V_FIELD:
        *w = 160 * S;
        *h = 28 * S;
        break;
    case V_SLIDER:
        *w = 160 * S;
        *h = 28 * S;
        break;
    case V_TABLE:
        *w = avail;
        *h = 120 * S;
        break;
    case V_BOX: {
        int n = 0, col = v->dir == V_COLUMN, inner = avail - 2 * v->pad * S;
        for (view_t *c = v->first; c; c = c->next) {
            if (c->hidden) continue;
            int cw, ch;
            natural(c, inner, &cw, &ch);
            n++;
            if (col) {
                *h += ch;
                if (cw > *w) *w = cw;
            } else {
                *w += cw;
                if (ch > *h) *h = ch;
            }
        }
        if (n > 1) *(col ? h : w) += (n - 1) * v->gap * S;
        *w += 2 * v->pad * S;
        *h += 2 * v->pad * S;
        break;
    }
    }
    if (v->want_w) *w = v->want_w * S;
    if (v->want_h) *h = v->want_h * S;
}

static void layout(view_t *v, int x, int y, int w, int h) {
    if (v->x != x || v->y != y || v->w != w || v->h != h) {   /* moved: it and where it was */
        v->x = x;
        v->y = y;
        v->w = w;
        v->h = h;
        v->dirty = 1;
        if (v->parent) v->parent->dirty = 1;
    }
    if (v->kind != V_BOX) return;
    int pad = v->pad * S, gap = v->gap * S, col = v->dir == V_COLUMN;
    int inner_w = w - 2 * pad, inner_h = h - 2 * pad, n = 0, fixed = 0, flexes = 0;
    for (view_t *c = v->first; c; c = c->next) {
        if (c->hidden) continue;
        n++;
        int cw, ch;
        if (c->flex) {
            flexes += c->flex;
            continue;
        }
        natural(c, inner_w, &cw, &ch);
        fixed += col ? ch : cw;
    }
    int left = (col ? inner_h : inner_w) - fixed - (n > 1 ? (n - 1) * gap : 0);
    if (left < 0) left = 0;
    int pos = col ? y + pad : x + pad, across = col ? inner_w : inner_h;
    for (view_t *c = v->first; c; c = c->next) {
        if (c->hidden) continue;
        int cw, ch;
        natural(c, inner_w, &cw, &ch);
        int along = c->flex ? left * c->flex / flexes : (col ? ch : cw);
        int cross = col ? cw : ch;
        int keeps = c->kind == V_BUTTON || c->kind == V_ICON;      /* not stretched */
        if (v->align == V_STRETCH && !keeps) cross = across;
        if (cross > across) cross = across;
        int off = v->align == V_CENTER ? (across - cross) / 2 : v->align == V_END ? across - cross : 0;
        if (keeps && v->align == V_STRETCH && !col) off = (across - cross) / 2;   /* buttons in a row: centred */
        if (col) layout(c, x + pad + off, pos, cross, along);
        else layout(c, pos, y + pad + off, along, cross);
        pos += along + gap;
    }
}

void v_layout(ui_window *w, view_t *root) {
    win = w;
    S = ui_scale();
    relayout = 0;
    layout(root, 0, 0, w->c.w, w->c.h);
}

/* ---- Drawing ------------------------------------------------------------- */

static unsigned background(view_t *v) {
    while (v && v->bg < 0) v = v->parent;
    return ui_color(v ? v->bg : UI_C_WINDOW);
}

static unsigned row_hash(view_t *t, int r, int i, char cells[][64]) {
    unsigned h = 2166136261u ^ (unsigned)(r == t->selected) * 977u ^ (unsigned)(i & 1) * 31u;
    if (r >= t->rows) return h ^ 0x5A5A5A5Au;
    for (int c = 0; c < t->cols; c++) {
        cells[c][0] = 0;
        if (t->cell) t->cell(t, r, c, cells[c], 64);
        for (const char *s = cells[c]; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
        h = (h ^ 0x1F) * 16777619u;
    }
    if (t->row_icon) {
        const char *ic = t->row_icon(t, r);
        for (const char *s = ic ? ic : ""; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    }
    return h | 1;                                      /* (0 is "not drawn yet") */
}

/* All of it, or (all = 0) only the rows whose text, stripe or selection changed. */
static void draw_table(view_t *t, int all) {
    ui_canvas *c = &win->c;
    int rh = t->row_h * S, top = t->y + head_h(t), vis = visible_rows(t), inset = t->flags & V_INSET;
    if (t->first_row > t->rows - vis) t->first_row = t->rows - vis;
    if (t->first_row < 0) t->first_row = 0;
    unsigned base = background(t);
    if (all) {
        ui_clip(c, t->x, t->y, t->w, t->h);
        ui_fill(c, t->x, t->y, t->w, t->h, base);
        if (t->heads[0]) {
            ui_fill(c, t->x, t->y, t->w, head_h(t), ui_color(UI_C_WINDOW));
            ui_fill(c, t->x, top - 1, t->w, 1, ui_color(UI_C_SEPARATOR));
            for (int k = 0, x = t->x + 12 * S; k < t->cols; x += t->col_w[k++] * S)
                ui_text_bold(c, x, t->y + (head_h(t) - 16 * S) / 2, t->heads[k] ? t->heads[k] : "",
                             ui_color(UI_C_SECONDARY), S);
        }
        memset(t->row_hash, 0, sizeof(t->row_hash));
    }
    char cells[V_MAX_COLS][64];
    for (int i = 0; i < vis; i++) {
        int r = t->first_row + i, y = top + i * rh;
        unsigned h = row_hash(t, r, i, cells);
        if (t->row_hash[i] == h) continue;             /* as it is on the screen */
        t->row_hash[i] = h;
        int header = r < t->rows && t->row_header && t->row_header(t, r);
        int sel = r == t->selected && r < t->rows && !header;
        ui_clip(c, t->x, y, t->w, rh);
        unsigned row_bg = inset || (i & 1) == 0 ? base : ui_color(UI_C_ROW_ALT);
        ui_fill(c, t->x, y, t->w, rh, row_bg);
        if (sel && inset) ui_round(c, t->x + 8 * S, y + 2 * S, t->w - 16 * S, rh - 4 * S, 7 * S, ui_color(UI_C_ACCENT));
        else if (sel) ui_fill(c, t->x, y, t->w, rh, ui_color(UI_C_ACCENT));
        if (r >= t->rows) continue;
        unsigned fg = sel ? UI_WHITE : ui_color(header ? UI_C_SECONDARY : UI_C_LABEL);
        int x = t->x + (inset ? 16 : 12) * S, ty = y + (rh - 16 * S) / 2;
        if (header) {
            ui_text_bold(c, x, ty, cells[0], fg, S);
            continue;
        }
        if (t->row_icon) {
            const char *ic = t->row_icon(t, r);
            int is = rh - 8 * S > 22 * S ? 22 * S : rh - 8 * S;
            if (ic) ui_icon(c, x, y + (rh - is) / 2, is, ic, 255);
            x += is + 8 * S;
        }
        int col_x = t->x + (inset ? 16 : 12) * S;      /* (the first column's width includes the icon) */
        for (int k = 0; k < t->cols; col_x += t->col_w[k++] * S)
            ui_text(c, k == 0 ? x : col_x, ty, cells[k], k == 0 ? fg : (sel ? UI_WHITE : ui_color(UI_C_SECONDARY)), S);
    }
    ui_noclip(c);
    t->recheck = 0;
}

static void draw_slider(view_t *v, ui_canvas *c) {
    int x = v->x + 11 * S, w = v->w - 22 * S, y = v->y + (v->h - 6 * S) / 2, value = v->value;
    if (w < 1) w = 1;
    ui_round(c, x, y, w, 6 * S, 3 * S, ui_color(UI_C_CONTROL_OFF));
    ui_round(c, x, y, w * value / 100, 6 * S, 3 * S, ui_color(UI_C_ACCENT));
    int kx = x + w * value / 100, ky = v->y + v->h / 2;
    ui_shadow(c, kx - 11 * S, ky - 11 * S, 22 * S, 22 * S, 11 * S, 3 * S, 60);
    ui_circle(c, kx, ky, 11 * S, UI_WHITE);
}

static void draw_view(view_t *v) {
    ui_canvas *c = &win->c;
    if (v->kind == V_TABLE) {
        draw_table(v, 1);
        return;
    }
    ui_clip(c, v->x, v->y, v->w, v->h);
    if (v->kind != V_CUSTOM || !v->draw) ui_fill(c, v->x, v->y, v->w, v->h, background(v));
    int ts = S * v->scale;
    switch (v->kind) {
    case V_LABEL:
        ui_text_style(c, v->x, v->y + (v->h - 16 * ts) / 2, v->text, ui_color(v->color), ts, v->style);
        break;
    case V_TEXT:
        ui_text_block(c, v->x, v->y, v->w, v->text, ui_color(v->color), ts, v->style);
        break;
    case V_BUTTON:
        ui_button_ex(c, v->x, v->y, v->w, v->h, v->text, S,
                     (v->flags & ~(V_SECRET | V_INSET | V_TOGGLED)) | (v->pressed || (v->flags & V_TOGGLED) ? UI_BTN_PRESSED : 0) |
                     (v->hot ? UI_BTN_HOVER : 0) | (v == focus ? UI_BTN_FOCUSED : 0));
        break;
    case V_ICON:
        ui_icon(c, v->x, v->y, v->w, v->text, 255);
        break;
    case V_FIELD: {
        char shown[128];
        int n = (int)strlen(v->text);
        if (v->flags & V_SECRET) {
            for (int i = 0; i < n && i < 127; i++) shown[i] = '*';
            shown[n < 127 ? n : 127] = 0;
        } else {
            snprintf(shown, sizeof(shown), "%s", v->text);
        }
        int at = v->caret < 0 || v->caret > n ? n : v->caret;
        ui_textfield_at(c, v->x, v->y, v->w, v->h, shown, S, v == focus, at);
        if (!n && v->hint[0] && v != focus)
            ui_text(c, v->x + 8 * S, v->y + (v->h - 16 * S) / 2, v->hint, ui_color(UI_C_TERTIARY), S);
        break;
    }
    case V_SLIDER:
        draw_slider(v, c);
        break;
    case V_CUSTOM:
        if (v->draw) v->draw(v, c);
        break;
    }
    ui_noclip(c);
}

/* A view drawn draws everything inside it again (its background covered it). */
static void render(view_t *v, int force) {
    if (v->hidden) return;
    if (force || v->dirty) {
        draw_view(v);
        v->dirty = 0;
        force = 1;
    } else if (v->kind == V_TABLE && v->recheck) {
        draw_table(v, 0);
    }
    for (view_t *c = v->first; c; c = c->next) render(c, force);
}

static void all_dirty(view_t *v) {
    v->dirty = 1;
    for (view_t *c = v->first; c; c = c->next) all_dirty(c);
}

/* ---- Events -------------------------------------------------------------- */

static view_t *hit(view_t *v, int x, int y) {
    if (v->hidden || !ui_inside(x, y, v->x, v->y, v->w, v->h)) return 0;
    for (view_t *c = v->first; c; c = c->next) {
        view_t *h = hit(c, x, y);
        if (h) return h;
    }
    return v;
}

static view_t *default_button(view_t *v) {
    if (v->hidden) return 0;
    if (v->kind == V_BUTTON && (v->flags & UI_BTN_DEFAULT) && !(v->flags & UI_BTN_DISABLED)) return v;
    for (view_t *c = v->first; c; c = c->next) {
        view_t *d = default_button(c);
        if (d) return d;
    }
    return 0;
}

static int clickable(view_t *v) { return v && v->kind == V_BUTTON && !(v->flags & UI_BTN_DISABLED); }
static int takes_keys(view_t *v) {
    return v && (v->kind == V_FIELD || v->kind == V_TABLE || (v->kind == V_CUSTOM && v->focusable));
}

static void set_hot(view_t *v) {
    if (v == hot) return;
    if (hot) {
        hot->hot = 0;
        hot->dirty = 1;
    }
    hot = v;
    if (hot) {
        hot->hot = 1;
        hot->dirty = 1;
    }
}

/* The event for a custom view: x, y inside it. */
static int to_custom(view_t *v, const struct ws_event *e) {
    if (!v->event) return 0;
    struct ws_event local = *e;
    local.x -= v->x;
    local.y -= v->y;
    return v->event(v, &local);
}

static void slide(view_t *v, int x) {
    int w = v->w - 22 * S, value = w > 0 ? (x - v->x - 11 * S) * 100 / w : 0;
    value = value < 0 ? 0 : value > 100 ? 100 : value;
    if (value == v->value) return;
    v_set_value(v, value);
    if (v->on_change) v->on_change(v);
}

static int row_selectable(view_t *t, int r) { return r >= 0 && r < t->rows && !(t->row_header && t->row_header(t, r)); }

static void pick_row(view_t *t, int r) {
    v_table_select(t, r);
    if (t->on_select) t->on_select(t, r);
}

static int table_key(view_t *t, int key) {
    int step = key == KEYCODE_UP ? -1 : key == KEYCODE_DOWN ? 1 : 0;
    if (step) {
        for (int r = t->selected + step; r >= 0 && r < t->rows; r += step)
            if (row_selectable(t, r)) {
                pick_row(t, r);
                break;
            }
        return 1;
    }
    if ((key == '\n' || key == '\r') && t->on_open && row_selectable(t, t->selected)) {
        t->on_open(t, t->selected);
        return 1;
    }
    return 0;
}

/* Text that ends in the middle of a UTF-8 character: cut it there. */
static void whole_chars(char *s, int n) {
    int i = n;
    while (i > 0 && ((unsigned char)s[i - 1] & 0xC0) == 0x80) i--;   /* to the last lead byte */
    if (i > 0) {
        unsigned char lead = (unsigned char)s[i - 1];
        int need = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : 4;
        if (n - (i - 1) < need) n = i - 1;
    }
    s[n] = 0;
}

static int prev_at(const char *s, int i) {
    if (i > 0) i--;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
    return i;
}
static int next_at(const char *s, int n, int i) {
    if (i < n) i++;
    while (i < n && ((unsigned char)s[i] & 0xC0) == 0x80) i++;
    return i;
}

static int field_key(view_t *f, int key) {
    int n = (int)strlen(f->text);
    int at = f->caret < 0 || f->caret > n ? n : f->caret;
    int base = KEYCODE_BASE(key), ctrl = key & KEYMOD_CTRL, typed;
    char bytes[4];
    if (base == KEYCODE_LEFT || base == KEYCODE_RIGHT || base == KEYCODE_HOME || base == KEYCODE_END) {
        if (base == KEYCODE_HOME) at = 0;
        else if (base == KEYCODE_END) at = n;
        else if (base == KEYCODE_LEFT) {
            at = prev_at(f->text, at);
            while (ctrl && at > 0 && f->text[at - 1] != ' ') at = prev_at(f->text, at);
        } else {
            at = next_at(f->text, n, at);
            while (ctrl && at < n && f->text[at] != ' ') at = next_at(f->text, n, at);
        }
        f->caret = at;
        f->dirty = 1;
        return 1;
    }
    if (base == KEYCODE_DELETE) {                      /* forward */
        if (at >= n) return 1;
        int to = next_at(f->text, n, at);
        memmove(f->text + at, f->text + to, (size_t)(n - to + 1));
        f->caret = at;
        f->dirty = 1;
        if (f->on_change) f->on_change(f);
        return 1;
    }
    if (key == '\n' || key == '\r') {
        if (!f->on_enter) return 0;
        f->on_enter(f);
        return 1;
    }
    if (key == 3 || key == 24) {                       /* Ctrl+C, Ctrl+X: the field's text */
        if (f->flags & V_SECRET) return 1;             /* (never a password) */
        ui_clip_set(f->text, n);
        if (key == 3) return 1;
        f->text[0] = 0;
        at = 0;
    } else if (key == 22) {                            /* Ctrl+V: the clipboard's first line, at the cursor */
        char clip[sizeof(f->text)], ins[sizeof(f->text)];
        int m = ui_clip_get(clip, sizeof(clip)), k = 0;
        for (int i = 0; i < m && n + k < (int)sizeof(f->text) - 1; i++) {
            unsigned char ch = (unsigned char)clip[i];
            if (ch == '\n' || ch == '\r') break;
            if (ch < ' ' && ch != '\t') continue;
            ins[k++] = ch == '\t' ? ' ' : (char)ch;
        }
        while (k > 0 && ((unsigned char)ins[k - 1] & 0xC0) == 0x80) k--;   /* (no half character) */
        if (k > 0 && ((unsigned char)ins[k - 1] & 0xC0) == 0xC0) k--;
        memmove(f->text + at + k, f->text + at, (size_t)(n - at + 1));
        memcpy(f->text + at, ins, (size_t)k);
        at += k;
        whole_chars(f->text, (int)strlen(f->text));
    } else if (key == 21) {                            /* Ctrl+U: empty it */
        f->text[0] = 0;
        at = 0;
    } else if (key == '\b') {
        if (!at) return 1;
        int from = prev_at(f->text, at);               /* a whole character */
        memmove(f->text + from, f->text + at, (size_t)(n - at + 1));
        at = from;
    } else if ((typed = ui_key_text(key, bytes)) != 0) {
        if (f->flags & V_SECRET && typed > 1) return 1;   /* (passwords are ASCII, as at the sign-in) */
        if (n + typed > (int)sizeof(f->text) - 1) return 1;
        memmove(f->text + at + typed, f->text + at, (size_t)(n - at + 1));
        memcpy(f->text + at, bytes, (size_t)typed);
        at += typed;
    } else {
        return 0;                                      /* not for a field: let others have it */
    }
    f->caret = at >= (int)strlen(f->text) ? -1 : at;
    f->dirty = 1;
    if (f->on_change) f->on_change(f);
    return 1;
}

/* Full keyboard access: Tab moves the focus to the next field, table, button
 * or focusable view (in the tree's order, round to the first). */
static int tab_stop(view_t *v) { return takes_keys(v) || clickable(v); }

static void tab_collect(view_t *v, view_t **out, int *n, int max) {
    if (v->hidden) return;
    if (tab_stop(v) && *n < max) out[(*n)++] = v;
    for (view_t *c = v->first; c; c = c->next) tab_collect(c, out, n, max);
}

static void focus_next(view_t *root) {
    view_t *stops[128];
    int n = 0, at = -1;
    tab_collect(root, stops, &n, 128);
    if (!n) return;
    for (int i = 0; i < n; i++)
        if (stops[i] == focus) at = i;
    v_focus(stops[(at + 1) % n]);
}

static void key(view_t *root, int k) {
    int used = 0;
    if (focus && !focus->hidden && focus->kind == V_BUTTON && (k == ' ' || k == '\n' || k == '\r')) {
        if (clickable(focus) && focus->on_click) focus->on_click(focus);   /* the focused button */
        return;
    }
    if (focus && !focus->hidden) {
        if (focus->kind == V_FIELD) used = field_key(focus, k);
        else if (focus->kind == V_TABLE) used = table_key(focus, k);
        else if (focus->kind == V_CUSTOM) {
            struct ws_event e = { WS_EV_KEY, 0, 0, k, 0 };
            used = to_custom(focus, &e);
        }
    }
    for (view_t *v = focus ? focus : root; v && !used; v = v->parent)   /* then whoever wants it */
        if (v->on_key) used = v->on_key(v, k);
    if (!used && (k == '\n' || k == '\r')) {          /* Return: the default button */
        view_t *d = default_button(root);
        if (d && d->on_click) d->on_click(d);
    }
    if (!used && k == '\t') focus_next(root);
}

static int row_at(view_t *t, int y) {
    return y < t->y + head_h(t) ? -1 : t->first_row + (y - t->y - head_h(t)) / (t->row_h * S);
}

/* A right click: the menu of the view it is on, or of the nearest box round
 * it. Custom views that asked for it (V_BUTTONS) get the event. */
static void other_button(view_t *v, const struct ws_event *e) {
    if (v && v->kind == V_CUSTOM && v->flags & V_BUTTONS) {
        if (takes_keys(v)) v_focus(v);
        to_custom(v, e);
        return;
    }
    if (e->key != MOUSE_BUTTON_RIGHT) return;
    for (; v; v = v->parent) {
        if (!v->on_menu) continue;
        int row = -1;
        if (takes_keys(v)) v_focus(v);
        if (v->kind == V_TABLE) {
            row = row_at(v, e->y);
            if (!row_selectable(v, row)) row = -1;
            pick_row(v, row);
        }
        v->on_menu(v, row, e->x, e->y);
        return;
    }
}

static void handle(view_t *root, const struct ws_event *e) {
    view_t *v = hit(root, e->x, e->y);
    switch (e->type) {
    case WS_EV_CLOSE:
        if (!close_hook || close_hook()) quit_code = 0;   /* (the program may say: not yet) */
        break;
    case WS_EV_RESIZE:                                 /* a new canvas: everything again */
        relayout = 1;
        all_dirty(root);
        break;
    case WS_EV_PREFS:                                  /* Dark mode etc.: new colours */
        all_dirty(root);
        break;
    case WS_EV_MOVE:
        if (grab) {                                    /* dragging: it keeps the pointer */
            if (grab->kind == V_SLIDER) slide(grab, e->x);
            else to_custom(grab, e);
            break;
        }
        set_hot(clickable(v) ? v : 0);
        if (v && v->kind == V_CUSTOM) to_custom(v, e);
        break;
    case WS_EV_DOWN:
        if (e->key > MOUSE_BUTTON_LEFT) {              /* the right or middle button */
            other_button(v, e);
            break;
        }
        if (takes_keys(v)) v_focus(v);
        if (clickable(v)) {
            pressed = v;
            v->pressed = 1;
            v->dirty = 1;
        } else if (v && v->kind == V_SLIDER) {
            grab = v;
            slide(v, e->x);
        } else if (v && v->kind == V_CUSTOM) {
            grab = v;
            to_custom(v, e);
        } else if (v && v->kind == V_TABLE && e->y >= v->y + head_h(v)) {
            int row = row_at(v, e->y);
            if (row_selectable(v, row)) {
                unsigned long now = uptime_ms();
                int twice = row == last_click_row && now - last_click_ms < 450;
                last_click_ms = now;
                last_click_row = twice ? -1 : row;
                pick_row(v, row);
                if (twice && v->on_open) v->on_open(v, row);
            }
        }
        break;
    case WS_EV_UP:
        if (e->key > MOUSE_BUTTON_LEFT) {
            if (v && v->kind == V_CUSTOM && v->flags & V_BUTTONS) to_custom(v, e);
            break;
        }
        if (grab) {
            view_t *g = grab;
            grab = 0;
            if (g->kind == V_CUSTOM) to_custom(g, e);
        }
        if (pressed) {
            view_t *b = pressed;
            pressed = 0;
            b->pressed = 0;
            b->dirty = 1;
            if (b == v && b->on_click) b->on_click(b);
        }
        break;
    case WS_EV_WHEEL:
        if (v && v->kind == V_CUSTOM && to_custom(v, e)) break;
        for (; v && v->kind != V_TABLE; v = v->parent) { }
        if (v) {
            v->first_row += e->key * 3;
            v->dirty = 1;                              /* every row moved */
        }
        break;
    case WS_EV_KEY:
        key(root, e->key);
        break;
    }
}

/* ---- The loop ------------------------------------------------------------- */

void v_update(void) {
    if (!win || !the_root) return;
    if (relayout) {
        relayout = 0;
        layout(the_root, 0, 0, win->c.w, win->c.h);
    }
    render(the_root, 0);
    if (win->c.dx1 > win->c.dx0) ui_present(win);
}

int v_run(ui_window *w, view_t *root, int tick_ms, void (*tick)(void)) {
    win = w;
    the_root = root;
    S = ui_scale();
    quit_code = -1;
    relayout = 1;
    if (!focus) {                                      /* the first that takes keys */
        view_t *stack[64];
        int n = 0;
        stack[n++] = root;
        while (n && !focus) {
            view_t *v = stack[--n];
            if (takes_keys(v) && !v->hidden) focus = v;
            view_t *kids[64];
            int k = 0;
            for (view_t *c = v->first; c && k < 64; c = c->next) kids[k++] = c;
            while (k && n < 64) stack[n++] = kids[--k];
        }
    }
    unsigned long next = uptime_ms() + (unsigned long)tick_ms;
    for (;;) {
        if (relayout) {
            relayout = 0;
            layout(root, 0, 0, w->c.w, w->c.h);
        }
        render(root, 0);
        if (w->c.dx1 > w->c.dx0) ui_present(w);         /* only when something was drawn */
        if (quit_code >= 0) return quit_code;
        int wait = 0;
        if (tick_ms) {
            unsigned long now = uptime_ms();
            wait = next > now ? (int)(next - now) : 1;
        }
        struct ws_event e;
        if (!ui_wait(w, &e, wait)) {
            if (tick) tick();
            next = uptime_ms() + (unsigned long)tick_ms;
            continue;
        }
        do handle(root, &e);                           /* every event waiting, then one pass */
        while (quit_code < 0 && ui_poll(w, &e));
    }
}

/* ---- Menus ----------------------------------------------------------------- */

static int item_h(const v_item *it) { return (it->label ? 28 : 9) * S; }
static int item_ok(const v_item *it) { return it->label && !(it->flags & V_ITEM_OFF); }

static void draw_items(const v_item *items, int n, int x, int y, int w, int h, int at) {
    ui_canvas *c = &win->c;
    ui_round(c, x, y, w, h, 8 * S, ui_color(UI_C_BORDER_STRONG));
    ui_round(c, x + 1, y + 1, w - 2, h - 2, 8 * S - 1, ui_color(UI_C_CONTENT));
    for (int i = 0, iy = y + 5 * S; i < n; iy += item_h(&items[i++])) {
        const v_item *it = &items[i];
        if (!it->label) {
            ui_fill(c, x + 10 * S, iy + 4 * S, w - 20 * S, 1, ui_color(UI_C_SEPARATOR));
            continue;
        }
        int ok = item_ok(it), sel = i == at && ok, ty = iy + (28 - 16) / 2 * S;
        if (sel) ui_round(c, x + 5 * S, iy + S, w - 10 * S, 26 * S, 5 * S, ui_color(UI_C_ACCENT));
        unsigned fg = ui_color(sel ? UI_C_ON_ACCENT : ok ? UI_C_LABEL : UI_C_TERTIARY);
        ui_text(c, x + 14 * S, ty, it->label, fg, S);
        if (it->key) ui_text(c, x + w - 14 * S - ui_text_width(it->key, S), ty, it->key,
                             sel ? fg : ui_color(UI_C_TERTIARY), S);
    }
}

int v_menu(const v_item *items, int n, int x, int y) {
    if (!win || !the_root || n < 1) return 0;
    v_update();                                        /* (the row just selected) */
    int w = 0, h = 10 * S, at = -1, done = 0, id = 0, moved = 0, x0 = x, y0 = y;
    for (int i = 0; i < n; i++) {
        h += item_h(&items[i]);
        if (!items[i].label) continue;
        int iw = ui_text_width(items[i].label, S) + (items[i].key ? ui_text_width(items[i].key, S) + 28 * S : 0);
        if (iw > w) w = iw;
    }
    w += 28 * S;
    if (w < 160 * S) w = 160 * S;
    if (x + w > win->c.w - 4 * S) x = win->c.w - 4 * S - w;
    if (y + h > win->c.h - 4 * S) y = win->c.h - 4 * S - h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    ui_noclip(&win->c);
    ui_shadow(&win->c, x, y, w, h, 8 * S, 10 * S, 70);
    draw_items(items, n, x, y, w, h, at);
    struct ws_event e;
    int pass = 0;
    while (!done) {
        if (win->c.dx1 > win->c.dx0) ui_present(win);
        ui_wait(win, &e, 0);
        int was = at, over = -1;
        if (e.type == WS_EV_MOVE || e.type == WS_EV_DOWN || e.type == WS_EV_UP)
            for (int i = 0, iy = y + 5 * S; i < n; iy += item_h(&items[i++]))
                if (ui_inside(e.x, e.y, x, iy, w, item_h(&items[i])) && item_ok(&items[i])) over = i;
        switch (e.type) {
        case WS_EV_MOVE:
            if (e.x - x0 > 4 * S || x0 - e.x > 4 * S || e.y - y0 > 4 * S || y0 - e.y > 4 * S) moved = 1;
            at = over;
            break;
        case WS_EV_DOWN:                               /* outside: put it away */
            if (over >= 0) id = items[over].id;
            done = over >= 0 || !ui_inside(e.x, e.y, x, y, w, h);
            break;
        case WS_EV_UP:                                 /* pressed, moved to an item, let go */
            if (moved && over >= 0 && e.key == MOUSE_BUTTON_RIGHT) id = items[over].id, done = 1;
            break;
        case WS_EV_KEY:
            if (e.key == 27) done = 1;
            else if (e.key == KEYCODE_DOWN || e.key == KEYCODE_UP) {
                int step = e.key == KEYCODE_DOWN ? 1 : n - 1;
                at = at < 0 ? (step == 1 ? n - 1 : 0) : at;
                for (int i = 0; i < n; i++)
                    if (item_ok(&items[at = (at + step) % n])) break;
                if (!item_ok(&items[at])) at = -1;
            } else if ((e.key == '\n' || e.key == '\r') && at >= 0) id = items[at].id, done = 1;
            break;
        case WS_EV_WHEEL: break;
        default: pass = done = 1;                      /* closed, resized, new colours: for the views */
        }
        if (at != was && !done) draw_items(items, n, x, y, w, h, at);
    }
    all_dirty(the_root);
    if (pass) handle(the_root, &e);
    return id;
}

/* ---- Sheets ------------------------------------------------------------------ */

int v_sheet(view_t *sheet, view_t *first) {
    if (!win || !the_root || !sheet) return 0;
    set_hot(0);
    view_t *root = the_root, *was = focus;
    int (*hook)(void) = close_hook, quit = quit_code;
    pressed = grab = 0;
    focus = first;
    close_hook = 0;
    int r = v_run(win, sheet, 0, 0);
    free_tree(sheet);
    hot = pressed = grab = 0;
    last_click_row = -1;
    the_root = root;
    focus = was;
    close_hook = hook;
    quit_code = quit;
    relayout = 1;
    all_dirty(root);
    return r;
}

static void sheet_ok(view_t *b) { (void)b; v_quit(1); }
static void sheet_cancel(view_t *b) { (void)b; v_quit(0); }
static int sheet_key(view_t *v, int k) {
    (void)v;
    if (k != 27) return 0;
    v_quit(0);
    return 1;
}

static view_t *sheet_root(const char *title) {
    view_t *root = v_box(0, V_COLUMN);
    root->gap = 12;
    root->on_key = sheet_key;
    v_label(root, title)->style = UI_BOLD;
    return root;
}

static view_t *sheet_buttons(view_t *root, const char *ok, const char *cancel) {
    view_t *row = v_box(root, V_ROW);
    row->pad = 0;
    v_spacer(row);
    if (cancel) v_button(row, cancel, sheet_cancel);
    view_t *b = v_button(row, ok, sheet_ok);
    b->flags = UI_BTN_DEFAULT;
    return b;
}

int v_ask(const char *title, const char *message, const char *ok, const char *cancel) {
    view_t *root = sheet_root(title);
    /* (longer than a view's text: as many paragraphs as it takes) */
    for (const char *p = message; *p;) {
        char part[128];
        int n = snprintf(part, sizeof(part), "%s", p) < (int)sizeof(part) ? (int)strlen(p) : (int)sizeof(part) - 1;
        if (p[n]) {
            while (n > 1 && part[n - 1] != ' ') n--;
            if (n <= 1) n = (int)sizeof(part) - 1;
        }
        part[n] = 0;
        whole_chars(part, n);
        v_text(root, part);
        p += strlen(part) ? strlen(part) : 1;
    }
    v_spacer(root);
    view_t *b = sheet_buttons(root, ok, cancel);
    return v_sheet(root, b);
}

static view_t *prompt_field;
static char *prompt_out;
static int prompt_max;
static void prompt_ok(view_t *v) {
    (void)v;
    if (!prompt_field->text[0]) return;
    snprintf(prompt_out, (size_t)prompt_max, "%s", prompt_field->text);
    v_quit(1);
}

int v_prompt(const char *title, char *text, int max, const char *ok) {
    view_t *root = sheet_root(title);
    prompt_field = v_field(root, text, prompt_ok);
    prompt_out = text;
    prompt_max = max;
    v_spacer(root);
    sheet_buttons(root, ok, "Cancel")->on_click = prompt_ok;
    return v_sheet(root, prompt_field);
}

/* ---- Open and Save ------------------------------------------------------------- */

static struct {
    int save, n, max;
    char dir[FILES_PATH], *out;
    struct os_dirent *e;
    const char *const *endings;
    view_t *where, *table, *name, *note, *ok;
} fd;

static int ending_shown(const char *name) {
    if (!fd.endings) return 1;
    size_t n = strlen(name);
    for (const char *const *end = fd.endings; *end; end++)
        if (n >= strlen(*end) && path_ci_same(name + n - strlen(*end), *end)) return 1;
    return 0;
}

static void fd_cell(view_t *t, int row, int col, char *out, int max) {
    (void)t;
    const struct os_dirent *e = &fd.e[row];
    if (col == 0) snprintf(out, (size_t)max, "%s", e->name);
    else if (e->is_dir) snprintf(out, (size_t)max, "Folder");
    else if (e->size < 1000) snprintf(out, (size_t)max, "%u bytes", e->size);
    else snprintf(out, (size_t)max, "%u KB", e->size / 1000);
}
static const char *fd_icon(view_t *t, int row) { (void)t; return fd.e[row].is_dir ? "folder" : "file"; }

static void fd_load(const char *dir) {
    struct os_dirent *e;
    int n = files_list(dir, &e), k = 0;
    if (n < 0) {
        v_set_text(fd.note, files_error(n));
        return;
    }
    for (int i = 0; i < n; i++)
        if (e[i].is_dir || ending_shown(e[i].name)) e[k++] = e[i];
    free(fd.e);
    fd.e = e;
    fd.n = k;
    if (dir != fd.dir) snprintf(fd.dir, sizeof(fd.dir), "%s", dir);
    v_set_text(fd.where, strlen(dir) > 60 ? dir + strlen(dir) - 60 : dir);
    v_set_text(fd.note, k ? "" : "Nothing to show in this folder");
    fd.table->first_row = 0;
    v_table_select(fd.table, -1);
    v_table_rows(fd.table, k);
    v_dirty(fd.table);
}

static void fd_enter(const char *name) {
    char to[FILES_PATH];
    if (path_join(to, sizeof(to), fd.dir, name) == 0) fd_load(to);
}

static void fd_up(view_t *b) {
    (void)b;
    char to[FILES_PATH];
    if (path_parent(to, sizeof(to), fd.dir) == 0) fd_load(to);
}

static void fd_home(view_t *b) {
    (void)b;
    struct os_user u;
    if (getuser(&u) == 0 && u.home[0]) fd_load(u.home);
}

static void fd_new(view_t *b) {
    (void)b;
    char name[128] = "New Folder", path[FILES_PATH];
    if (!v_prompt("New Folder", name, sizeof(name), "Create")) return;
    int r = strchr(name, '/') ? SYSERR_BADNAME : path_join(path, sizeof(path), fd.dir, name);
    if (r == 0) r = mkdir(path);
    if (r < 0) v_set_text(fd.note, files_error(r));
    else fd_load(path);
}

static void fd_done(view_t *b) {
    (void)b;
    char path[FILES_PATH];
    int row = fd.table->selected;
    if (!fd.save || (focus == fd.table && row >= 0 && fd.e[row].is_dir)) {
        if (row < 0) return;
        if (fd.e[row].is_dir) {
            fd_enter(fd.e[row].name);
            return;
        }
    }
    const char *name = fd.save ? fd.name->text : fd.e[row].name;
    if (!name[0]) return;
    int r = fd.save && strchr(name, '/') ? SYSERR_BADNAME : path_join(path, sizeof(path), fd.dir, name);
    struct os_stat st;
    if (r == 0 && (int)strlen(path) >= fd.max) r = SYSERR_BADNAME;
    if (r == 0 && fd.save && stat(path, &st) == 0) {
        char q[200];
        if (st.is_dir) r = SYSERR_EXIST;
        else {
            snprintf(q, sizeof(q), "\"%s\" is already there.", name);
            if (!v_ask(q, "Saving replaces what is in it.", "Replace", "Cancel")) return;
        }
    }
    if (r < 0) {
        v_set_text(fd.note, files_error(r));
        return;
    }
    snprintf(fd.out, (size_t)fd.max, "%s", path);
    v_quit(1);
}

static void fd_picked(view_t *t, int row) {
    (void)t;
    if (fd.save && row >= 0 && !fd.e[row].is_dir && strlen(fd.e[row].name) < sizeof(fd.name->text))
        v_set_text(fd.name, fd.e[row].name);
}
static void fd_opened(view_t *t, int row) {
    v_table_select(t, row);
    v_focus(t);
    fd_done(t);
}

static int file_dialog(int save, const char *title, char *path, int max, const char *const *endings) {
    if (!win || !the_root) return 0;
    memset(&fd, 0, sizeof(fd));
    fd.save = save;
    fd.out = path;
    fd.max = max;
    fd.endings = endings;
    view_t *root = sheet_root(title), *bar = v_box(root, V_ROW);
    root->gap = 8;
    bar->pad = 0;
    bar->align = V_CENTER;
    view_t *b = v_button(bar, "Up", fd_up);
    b->want_w = 60;
    b = v_button(bar, "Home", fd_home);
    b->want_w = 70;
    fd.where = v_label(bar, "");
    fd.where->flex = 1;
    fd.where->color = UI_C_SECONDARY;
    if (save) v_button(bar, "New Folder", fd_new);
    static const char *heads[] = { "Name", "Size" };
    static const int widths[] = { 320, 100 };
    fd.table = v_table(root, 2, heads, widths, fd_cell);
    fd.table->row_icon = fd_icon;
    fd.table->on_open = fd_opened;
    fd.table->on_select = fd_picked;
    char full[FILES_PATH], dir[FILES_PATH];
    struct os_stat st;
    if (path_full(full, sizeof(full), path[0] ? path : ".") < 0) snprintf(full, sizeof(full), "/");
    int is_dir = !path[0] || (stat(full, &st) == 0 && st.is_dir);
    if (!path[0]) getcwd(dir, sizeof(dir));
    else if (is_dir) snprintf(dir, sizeof(dir), "%s", full);
    else path_parent(dir, sizeof(dir), full);
    if (save) {
        view_t *row = v_box(root, V_ROW);
        row->pad = 0;
        row->align = V_CENTER;
        v_label(row, "Name");
        fd.name = v_field(row, is_dir ? "" : path_name(full), fd_done);
        fd.name->flex = 1;
    }
    fd.note = v_label(root, "");
    fd.note->color = UI_C_SECONDARY;
    fd.ok = sheet_buttons(root, save ? "Save" : "Open", "Cancel");
    fd.ok->on_click = fd_done;
    snprintf(fd.dir, sizeof(fd.dir), "/");
    fd_load(dir);
    if (!fd.e) fd_load("/");
    int r = v_sheet(root, save ? fd.name : fd.table);
    free(fd.e);
    fd.e = 0;
    return r;
}

int v_file_open(const char *title, char *path, int max, const char *const *endings) {
    return file_dialog(0, title, path, max, endings);
}
int v_file_save(const char *title, char *path, int max) { return file_dialog(1, title, path, max, 0); }

static void alert_ok(view_t *b) {
    (void)b;
    v_quit(0);
}

void v_alert(const char *icon, const char *title, const char *message) {
    if (!ui_desktop()) {
        printf("%s: %s\n", title, message);
        return;
    }
    int s = ui_scale();
    ui_window w;
    if (ui_open(&w, "", 460 * s, 200 * s) < 0) return;
    view_t *root = v_box(0, V_ROW);
    root->gap = 16;
    root->align = V_START;
    v_icon(root, icon, 56);
    view_t *col = v_box(root, V_COLUMN);
    col->pad = 0;
    col->flex = 1;
    v_label(col, title)->style = UI_BOLD;
    v_text(col, message);
    v_spacer(col);
    view_t *row = v_box(col, V_ROW);
    row->pad = 0;
    v_spacer(row);
    v_button(row, "OK", alert_ok)->flags = UI_BTN_DEFAULT;
    v_run(&w, root, 0, 0);
}
