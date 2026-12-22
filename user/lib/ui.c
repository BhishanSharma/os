// ui.c - drawing, widgets, and windows from the window server (see ui.h)
//
// Text comes from UIFONT.BIN (scripts/gen-uifont.py): glyphs pre-rendered
// with anti-aliasing at each scale, blended onto the pixels; strings are
// UTF-8 (the file has ASCII and a list of other characters). Shapes have
// anti-aliased round corners (4x4 samples per edge pixel). Without the font
// file, the console's 8x16 font is used.
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <image.h>
#include <os.h>
#include <ui.h>

extern const unsigned char font8x16[256][16];

/* Appearance settings from the window server (WS_PREF_*). */
static unsigned prefs;
int ui_pref(int bit) { return (prefs & (unsigned)bit) != 0; }

/* ---- Pixels -------------------------------------------------------------- */

static inline unsigned div255(unsigned v) { return (v + 1 + (v >> 8)) >> 8; }

/* `color` over `dst` with coverage a (0-255). */
static inline unsigned mix(unsigned dst, unsigned color, unsigned a) {
    if (a >= 255) return color;
    unsigned na = 255 - a;
    unsigned r = div255(((color >> 16) & 255) * a + ((dst >> 16) & 255) * na);
    unsigned g = div255(((color >> 8) & 255) * a + ((dst >> 8) & 255) * na);
    unsigned b = div255((color & 255) * a + (dst & 255) * na);
    return r << 16 | g << 8 | b;
}

static inline int inside_clip(const ui_canvas *c, int x, int y) {
    return x >= c->cx0 && y >= c->cy0 && x < c->cx1 && y < c->cy1;
}

/* What was drawn on (clipped), for ui_present: only that is shown again. */
static inline void touch(ui_canvas *c, int x0, int y0, int x1, int y1) {
    if (x1 <= x0 || y1 <= y0) return;
    if (c->dx1 <= c->dx0) {
        c->dx0 = x0; c->dy0 = y0; c->dx1 = x1; c->dy1 = y1;
        return;
    }
    if (x0 < c->dx0) c->dx0 = x0;
    if (y0 < c->dy0) c->dy0 = y0;
    if (x1 > c->dx1) c->dx1 = x1;
    if (y1 > c->dy1) c->dy1 = y1;
}

static inline void blend(ui_canvas *c, int x, int y, unsigned color, unsigned a) {
    if (a && inside_clip(c, x, y)) {
        touch(c, x, y, x + 1, y + 1);
        unsigned *p = c->px + (long)y * c->stride + x;
        *p = mix(*p, color, a);
    }
}

/* ---- Canvas -------------------------------------------------------------- */

void ui_canvas_init(ui_canvas *c, unsigned *px, int w, int h, int stride) {
    c->px = px;
    c->w = w;
    c->h = h;
    c->stride = stride;
    c->dx0 = c->dy0 = c->dx1 = c->dy1 = 0;
    ui_noclip(c);
}

void ui_noclip(ui_canvas *c) {
    c->cx0 = c->cy0 = 0;
    c->cx1 = c->w;
    c->cy1 = c->h;
}

void ui_clip(ui_canvas *c, int x, int y, int w, int h) {
    c->cx0 = x < 0 ? 0 : x;
    c->cy0 = y < 0 ? 0 : y;
    c->cx1 = x + w > c->w ? c->w : x + w;
    c->cy1 = y + h > c->h ? c->h : y + h;
}

void ui_fill_a(ui_canvas *c, int x, int y, int w, int h, unsigned color, int alpha) {
    int x0 = x < c->cx0 ? c->cx0 : x, y0 = y < c->cy0 ? c->cy0 : y;
    int x1 = x + w > c->cx1 ? c->cx1 : x + w, y1 = y + h > c->cy1 ? c->cy1 : y + h;
    touch(c, x0, y0, x1, y1);
    for (int j = y0; j < y1; j++) {
        unsigned *row = c->px + (long)j * c->stride;
        if (alpha >= 255)
            for (int i = x0; i < x1; i++) row[i] = color;
        else
            for (int i = x0; i < x1; i++) row[i] = mix(row[i], color, (unsigned)alpha);
    }
}

void ui_fill(ui_canvas *c, int x, int y, int w, int h, unsigned color) { ui_fill_a(c, x, y, w, h, color, 255); }

void ui_blend_pixel(ui_canvas *c, int x, int y, unsigned color, int alpha) { blend(c, x, y, color, (unsigned)alpha); }

void ui_frame(ui_canvas *c, int x, int y, int w, int h, unsigned color) {
    ui_fill(c, x, y, w, 1, color);
    ui_fill(c, x, y + h - 1, w, 1, color);
    ui_fill(c, x, y, 1, h, color);
    ui_fill(c, x + w - 1, y, 1, h, color);
}

/* How much of pixel (i, j) of a corner square lies inside the quarter circle
 * of radius r centred at (r, r): 0-255, from 4x4 samples. */
static unsigned corner_cover(int i, int j, int r) {
    int R = 8 * r, inside = 0;
    for (int sy = 0; sy < 4; sy++) {
        int dy = R - (8 * j + 2 * sy + 1);
        for (int sx = 0; sx < 4; sx++) {
            int dx = R - (8 * i + 2 * sx + 1);
            if (dx <= 0 && dy <= 0) inside++;
            else if ((dx > 0 ? dx * dx : 0) + (dy > 0 ? dy * dy : 0) <= R * R) inside++;
        }
    }
    return (unsigned)(inside * 255 / 16);
}

/* Coverage of pixel (i, j) of a w x h rectangle with round `corners`
 * (UI_TL | UI_TR | UI_BL | UI_BR) of radius r. */
static unsigned rect_cover(int i, int j, int w, int h, int r, int corners) {
    int ci = -1, cj = -1;
    if (i < r) ci = i;
    else if (i >= w - r) ci = w - 1 - i;
    if (j < r) cj = j;
    else if (j >= h - r) cj = h - 1 - j;
    if (ci < 0 || cj < 0) return 255;
    int which = (j < r ? (i < r ? UI_TL : UI_TR) : (i < r ? UI_BL : UI_BR));
    if (!(corners & which)) return 255;
    return corner_cover(ci, cj, r);
}

void ui_round_ex(ui_canvas *c, int x, int y, int w, int h, int r, unsigned color, int alpha, int corners) {
    if (w <= 0 || h <= 0) return;
    if (r * 2 > h) r = h / 2;
    if (r * 2 > w) r = w / 2;
    int y0 = y < c->cy0 ? c->cy0 : y, y1 = y + h > c->cy1 ? c->cy1 : y + h;
    int x0 = x < c->cx0 ? c->cx0 : x, x1 = x + w > c->cx1 ? c->cx1 : x + w;
    touch(c, x0, y0, x1, y1);
    for (int py = y0; py < y1; py++) {
        int j = py - y;
        unsigned *row = c->px + (long)py * c->stride;
        int edge = j < r || j >= h - r;
        for (int px = x0; px < x1; px++) {
            int i = px - x;
            if (!edge && px == x + r && x + w - r > px) {    /* the middle: no corners */
                int end = x + w - r < x1 ? x + w - r : x1;
                for (; px < end; px++) row[px] = alpha >= 255 ? color : mix(row[px], color, (unsigned)alpha);
                px--;
                continue;
            }
            unsigned a = (edge && (i < r || i >= w - r)) ? rect_cover(i, j, w, h, r, corners) : 255;
            if (a) row[px] = mix(row[px], color, a * (unsigned)alpha / 255);
        }
    }
}

void ui_round(ui_canvas *c, int x, int y, int w, int h, int r, unsigned color) {
    ui_round_ex(c, x, y, w, h, r, color, 255, UI_ALL);
}

void ui_circle(ui_canvas *c, int cx, int cy, int r, unsigned color) {
    ui_round(c, cx - r, cy - r, 2 * r, 2 * r, r, color);
}

void ui_copy(ui_canvas *c, int x, int y, const unsigned *src, int w, int h, int stride) {
    int x0 = x < c->cx0 ? c->cx0 : x, y0 = y < c->cy0 ? c->cy0 : y;
    int x1 = x + w > c->cx1 ? c->cx1 : x + w, y1 = y + h > c->cy1 ? c->cy1 : y + h;
    if (x1 <= x0) return;
    touch(c, x0, y0, x1, y1);
    for (int j = y0; j < y1; j++)
        memcpy(c->px + (long)j * c->stride + x0, src + (long)(j - y) * stride + (x0 - x),
               (size_t)(x1 - x0) * 4);
}

/* Like ui_copy, with round corners: corner pixels are blended over what is
 * already there (draw the background first). */
void ui_copy_round(ui_canvas *c, int x, int y, const unsigned *src, int w, int h, int stride, int r, int corners) {
    if (r * 2 > h) r = h / 2;
    if (r * 2 > w) r = w / 2;
    int x0 = x < c->cx0 ? c->cx0 : x, y0 = y < c->cy0 ? c->cy0 : y;
    int x1 = x + w > c->cx1 ? c->cx1 : x + w, y1 = y + h > c->cy1 ? c->cy1 : y + h;
    if (x1 <= x0) return;
    touch(c, x0, y0, x1, y1);
    for (int py = y0; py < y1; py++) {
        int j = py - y;
        unsigned *dst = c->px + (long)py * c->stride;
        const unsigned *from = src + (long)j * stride - x;
        if (j >= r && j < h - r) {
            memcpy(dst + x0, from + x0, (size_t)(x1 - x0) * 4);
            continue;
        }
        for (int px = x0; px < x1; px++) {
            int i = px - x;
            unsigned a = (i < r || i >= w - r) ? rect_cover(i, j, w, h, r, corners) : 255;
            dst[px] = mix(dst[px], from[px], a);
        }
    }
}

static int isqrt(int v) {
    if (v <= 0) return 0;
    int r = 0, bit = 1 << 30;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

/* A soft shadow of a w x h rectangle with corners of radius r: darkest well
 * inside its edge, fading out `size` pixels beyond it. The middle (which the
 * window covers) is skipped. With `outside` only: for see-through things. */
/* Shadows are dithered: their faint edge has only a few whole alpha levels,
 * which a 6-bit laptop panel shows as rings. The darkening is worked out in
 * 1/256ths and rounded with an 8x8 ordered dither, in the panel's steps
 * (shaders.cl shade_dith). */
static const unsigned char bayer8[64] = {
    0, 32, 8, 40, 2, 34, 10, 42, 48, 16, 56, 24, 50, 18, 58, 26, 12, 44, 4, 36, 14, 46, 6, 38,
    60, 28, 52, 20, 62, 30, 54, 22, 3, 35, 11, 43, 1, 33, 9, 41, 51, 19, 59, 27, 49, 17, 57, 25,
    15, 47, 7, 39, 13, 45, 5, 37, 63, 31, 55, 23, 61, 29, 53, 21 };

static unsigned panel_step(void) {
    static int step;
    if (!step) {
        int depth = gfx_depth();
        step = depth > 0 && depth < 8 ? 1 << (8 - depth) : 1;
    }
    return (unsigned)step;
}

static unsigned shade_dith(unsigned c, int a_fx, unsigned t, unsigned step) {
    int v = (int)c * 256 - (int)c * a_fx / 255;
    unsigned q = ((unsigned)v + t * step) / (256 * step) * step;
    return q > 255 ? 255 : q;
}

void ui_shadow_ex(ui_canvas *c, int x, int y, int w, int h, int r, int size, int alpha, int outside) {
    unsigned step = panel_step();
    int x0 = x - size, y0 = y - size, x1 = x + w + size, y1 = y + h + size;
    if (x0 < c->cx0) x0 = c->cx0;
    if (y0 < c->cy0) y0 = c->cy0;
    if (x1 > c->cx1) x1 = c->cx1;
    if (y1 > c->cy1) y1 = c->cy1;
    touch(c, x0, y0, x1, y1);
    for (int py = y0; py < y1; py++) {
        unsigned *row = c->px + (long)py * c->stride;
        int qy = y + r - py;
        if (py - (y + h - 1 - r) > qy) qy = py - (y + h - 1 - r);
        if (qy < 0) qy = 0;
        int half = size / 2, inner = py >= y + half && py < y + h - half;
        for (int px = x0; px < x1; px++) {
            if (inner && px == x + r + half && x + w - r - half > px) {   /* skip the middle */
                px = x + w - r - half - 1;
                continue;
            }
            int qx = x + r - px;
            if (px - (x + w - 1 - r) > qx) qx = px - (x + w - 1 - r);
            if (qx < 0) qx = 0;
            /* Distance outside the edge in quarter pixels; inside it counts as
               negative (down to -size/2, the darkest). */
            int d = isqrt((qx * qx + qy * qy) * 16) - r * 4;
            if (d <= 0 && outside) continue;
            if (d <= 0) {
                int ix = px - x < x + w - 1 - px ? px - x : x + w - 1 - px;
                int iy = py - y < y + h - 1 - py ? py - y : y + h - 1 - py;
                int in = ix < iy ? ix : iy;
                if (in > r && qx == 0 && qy == 0) d = -in * 4;
            }
            int span = size * 6;                                   /* -size/2 .. size */
            int f = size * 4 - d;
            if (f <= 0) continue;
            if (f > span) f = span;
            int a_fx = alpha * 256 * f / span * f / span;
            if (!a_fx) continue;
            unsigned v = row[px], t = (unsigned)bayer8[(py & 7) * 8 + (px & 7)] * 4 + 2;
            row[px] = shade_dith(v >> 16 & 255, a_fx, t, step) << 16 | shade_dith(v >> 8 & 255, a_fx, t, step) << 8 |
                      shade_dith(v & 255, a_fx, t, step);
        }
    }
}

void ui_shadow(ui_canvas *c, int x, int y, int w, int h, int r, int size, int alpha) {
    ui_shadow_ex(c, x, y, w, h, r, size, alpha, 0);
}

/* ---- Text ---------------------------------------------------------------- */

typedef struct __attribute__((packed)) {
    unsigned char style, scale;
    unsigned short px, line_h, baseline;
    unsigned int glyphs;
} face_t;

typedef struct __attribute__((packed)) {
    unsigned short advance;               /* 1/64 pixel */
    short x0, y0;
    unsigned char w, h;
    unsigned int bitmap;
} glyph_t;

static const unsigned char *font;
static int font_faces, font_tried;
static const unsigned *font_extra;          /* UIF2: the characters after ASCII, sorted */
static int font_n_extra;

/* A file of the system (RAM disk: /SYS when a disk is mounted at /), mapped
 * read-only; 0 if missing or without the 4-byte `magic`. */
static const unsigned char *system_file(const char *name, const char *magic) {
    char path[64];
    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof(path), "%s/%s", i ? "" : "/SYS", name);
        struct os_stat st;
        if (stat(path, &st) != 0 || st.size < 8) continue;
        int fd = open(path, OPEN_READ);
        if (fd < 0) continue;
        const unsigned char *data = mmap(st.size, PROT_READ, fd);
        close(fd);
        if (data && memcmp(data, magic, 4) == 0) return data;
    }
    return 0;
}

/* UIF1: ASCII only. UIF2: then u32 n_extra after the face count, the faces,
 * and n_extra sorted code points; each face's table has 96 + n_extra glyphs. */
static void load_font(void) {
    font_tried = 1;
    font = system_file("UIFONT.BIN", "UIF2");
    if (font) {
        font_faces = *(const int *)(font + 4);
        font_n_extra = *(const int *)(font + 8);
        font_extra = (const unsigned *)(font + 12 + font_faces * 12);
        return;
    }
    font = system_file("UIFONT.BIN", "UIF1");
    if (font) font_faces = *(const int *)(font + 4);
}

static int faces_at(void) { return font_extra || font_n_extra ? 12 : 8; }

/* The face for `style` at `scale`, or the largest smaller one; 0: none. */
static const face_t *find_face(int style, int scale) {
    if (!font_tried) load_font();
    if (!font) return 0;
    const face_t *best = 0;
    for (int i = 0; i < font_faces; i++) {
        const face_t *f = (const face_t *)(font + faces_at() + i * sizeof(face_t));
        if (f->style != style) continue;
        if (f->scale == scale) return f;
        if (f->scale < scale && (!best || f->scale > best->scale)) best = f;
    }
    if (!best && style != UI_REGULAR) return find_face(UI_REGULAR, scale);
    return best;
}

/* The glyph of code point cp ('?' when the font has none). */
static const glyph_t *glyph(const face_t *f, unsigned cp) {
    int index = '?' - 32;
    if (cp >= 32 && cp < 128) {
        index = (int)cp - 32;
    } else if (cp == 0xA0) {                          /* (a no-break space is a space) */
        index = 0;
    } else if (font_n_extra) {
        int lo = 0, hi = font_n_extra - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (font_extra[mid] == cp) { index = 96 + mid; break; }
            if (font_extra[mid] < cp) lo = mid + 1; else hi = mid - 1;
        }
    }
    return (const glyph_t *)(font + f->glyphs + index * sizeof(glyph_t));
}

/* ---- UTF-8 ---- */

unsigned ui_utf8(const char **sp) {
    const unsigned char *s = (const unsigned char *)*sp;
    unsigned c = *s;
    if (!c) return 0;
    int n = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
    if (n < 0) {                                       /* not UTF-8: the byte as Latin-1 */
        *sp += 1;
        return c;
    }
    unsigned cp = n == 0 ? c : n == 1 ? c & 0x1F : n == 2 ? c & 0x0F : c & 0x07;
    for (int i = 1; i <= n; i++) {
        if ((s[i] & 0xC0) != 0x80) {                   /* cut short: the lead byte alone */
            *sp += 1;
            return c;
        }
        cp = cp << 6 | (s[i] & 0x3F);
    }
    *sp += n + 1;
    return cp;
}

int ui_utf8_len(const char *s) {
    int n = 0;
    while (*s) {
        ui_utf8(&s);
        n++;
    }
    return n;
}

int ui_key_text(int key, char *out) {
    if (key >= ' ' && key < 127) return ui_utf8_put(out, (unsigned)key);
    if (key == 0x80) return ui_utf8_put(out, 0x20AC);  /* the euro (the other layouts' keys are Latin-1) */
    return key >= 0xA0 && key <= 0xFF ? ui_utf8_put(out, (unsigned)key) : 0;
}

int ui_utf8_put(char *out, unsigned cp) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | cp >> 6); out[1] = (char)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | cp >> 12);
        out[1] = (char)(0x80 | (cp >> 6 & 63));
        out[2] = (char)(0x80 | (cp & 63));
        return 3;
    }
    out[0] = (char)(0xF0 | cp >> 18);
    out[1] = (char)(0x80 | (cp >> 12 & 63));
    out[2] = (char)(0x80 | (cp >> 6 & 63));
    out[3] = (char)(0x80 | (cp & 63));
    return 4;
}

/* One glyph with its pen at 1/64 pixel x64, line box top y. */
static void draw_glyph(ui_canvas *c, const face_t *f, const glyph_t *g, long x64, int y, unsigned color) {
    if (!g->w) return;
    int gx = (int)((x64 + 32) >> 6) + g->x0, gy = y + g->y0;
    if (gx >= c->cx1 || gy >= c->cy1 || gx + g->w <= c->cx0 || gy + g->h <= c->cy0) return;
    touch(c, gx < c->cx0 ? c->cx0 : gx, gy < c->cy0 ? c->cy0 : gy,
          gx + g->w > c->cx1 ? c->cx1 : gx + g->w, gy + g->h > c->cy1 ? c->cy1 : gy + g->h);
    const unsigned char *bits = font + g->bitmap;
    for (int j = 0; j < g->h; j++) {
        int py = gy + j;
        if (py < c->cy0 || py >= c->cy1) continue;
        unsigned *row = c->px + (long)py * c->stride;
        for (int i = 0; i < g->w; i++) {
            unsigned a = bits[j * g->w + i];
            int px = gx + i;
            if (a && px >= c->cx0 && px < c->cx1) row[px] = mix(row[px], color, a);
        }
    }
}

static int bitmap_char(ui_canvas *c, int x, int y, unsigned char ch, unsigned color, int scale) {
    if (x >= c->cx1 || y >= c->cy1 || x + 8 * scale <= c->cx0 || y + 16 * scale <= c->cy0) return 8 * scale;
    const unsigned char *g = font8x16[ch];
    for (int j = 0; j < 16; j++) {
        unsigned char bits = g[j];
        if (!bits) continue;
        for (int i = 0; i < 8; i++)
            if (bits & (0x80 >> i)) ui_fill(c, x + i * scale, y + j * scale, scale, scale, color);
    }
    return 8 * scale;
}

/* Tracking in 1/64 pixel, from the macOS type spec: body text -0.43 px at 17
 * (-0.025 em), large titles -1.05 px at 34 (-0.031 em). The monospaced face
 * (terminal cells) is not tracked. */
#ifndef UI_TRACKING
#define UI_TRACKING 1
#endif
static int tracking64(const face_t *f) {
    if (!UI_TRACKING || f->style == UI_MONO) return 0;
    int em1000 = f->px < 20 ? 253 : 309;
    return -(int)(((long)f->px * 64 * em1000 + 5000) / 10000);
}

int ui_text_style(ui_canvas *c, int x, int y, const char *s, unsigned color, int scale, int style) {
    const face_t *f = find_face(style, scale);
    if (!f) {
        int start = x;
        while (*s) x += bitmap_char(c, x, y, (unsigned char)*s++, color, scale);
        return x - start;
    }
    y += (16 * scale - f->line_h) / 2;            /* a smaller face: centred */
    int trk = tracking64(f);
    long x64 = (long)x * 64;
    while (*s) {
        const glyph_t *g = glyph(f, ui_utf8(&s));
        draw_glyph(c, f, g, x64, y, color);
        x64 += g->advance + (*s ? trk : 0);        /* none after the last letter */
    }
    return (int)((x64 + 32) >> 6) - x;
}

int ui_text_style_width(const char *s, int scale, int style) {
    const face_t *f = find_face(style, scale);
    if (!f) return ui_utf8_len(s) * 8 * scale;
    int trk = tracking64(f);
    long x64 = 0;
    while (*s) {
        unsigned cp = ui_utf8(&s);
        x64 += glyph(f, cp)->advance + (*s ? trk : 0);
    }
    return (int)((x64 + 32) >> 6);
}

/* Leading: 129% of the font size. */
int ui_leading(int scale) {
    const face_t *f = find_face(UI_REGULAR, scale);
    int px = f ? f->px : 16 * scale;
    return (px * 129 + 50) / 100;
}

/* Word wrap into `width` pixels ('\n' breaks a line); one leading per line. */
int ui_text_block(ui_canvas *c, int x, int y, int width, const char *s, unsigned color, int scale, int style) {
    int lead = ui_leading(scale), lines = 0;
    char line[128];
    while (*s) {
        int n = 0, last_space = -1;
        const char *p = s;
        while (*p && *p != '\n' && n < (int)sizeof(line) - 1) {
            line[n++] = *p++;
            line[n] = 0;
            if (line[n - 1] == ' ') last_space = n - 1;
            if (ui_text_style_width(line, scale, style) > width && n > 1) {   /* too long: back to a space */
                if (last_space > 0) {
                    p -= n - last_space;
                    n = last_space;
                } else {
                    do {                               /* back by one character */
                        p--;
                        n--;
                    } while (n > 1 && ((unsigned char)line[n] & 0xC0) == 0x80);
                }
                break;
            }
        }
        line[n] = 0;
        if (c) ui_text_style(c, x, y + lines * lead + (lead - 16 * scale) / 2, line, color, scale, style);
        lines++;
        s = p;
        if (*s == '\n' || *s == ' ') s++;
    }
    return lines * lead;
}

int ui_text(ui_canvas *c, int x, int y, const char *s, unsigned color, int scale) {
    return ui_text_style(c, x, y, s, color, scale, UI_REGULAR);
}

int ui_text_bold(ui_canvas *c, int x, int y, const char *s, unsigned color, int scale) {
    return ui_text_style(c, x, y, s, color, scale, UI_BOLD);
}

int ui_text_width(const char *s, int scale) { return ui_text_style_width(s, scale, UI_REGULAR); }

/* A character cell of the monospaced font (Terminal): 8 x 16 times scale. */
int ui_char(ui_canvas *c, int x, int y, unsigned char ch, unsigned color, int scale) {
    return ui_glyph(c, x, y, ch, color, scale);
}

int ui_glyph(ui_canvas *c, int x, int y, unsigned cp, unsigned color, int scale) {
    const face_t *f = find_face(UI_MONO, scale);
    if (!f || f->scale != scale) return bitmap_char(c, x, y, cp < 256 ? (unsigned char)cp : '?', color, scale);
    const glyph_t *g = glyph(f, cp);
    long x64 = (long)x * 64 + ((long)8 * scale * 64 - g->advance) / 2;   /* centred in the cell */
    draw_glyph(c, f, g, x64, y, color);
    return 8 * scale;
}

/* ---- The clipboard and notifications (shared memory, ws.h) ---------------- */

static void *session_shm(const char *what, unsigned long size) {
    struct os_user u;
    char name[32];
    if (getuser(&u) != 0) u.uid = 0;
    snprintf(name, sizeof(name), "%s.%u", what, u.uid);
    return shm_map(name, size);
}

/* Held for a copy at most; one held for half a second belongs to a program
 * that ended holding it (a bad pointer to ui_clip_set): taken over. */
static void spin_lock(volatile int *l) {
    unsigned long t0 = 0;
    for (int i = 0; __atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE); i++) {
        if (i < 100) continue;
        if (!t0) t0 = uptime_ms();
        else if (uptime_ms() - t0 > 500) return;
        yield();
    }
}
static void spin_unlock(volatile int *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

static struct ws_clipboard *clipboard(void) {
    static struct ws_clipboard *c;
    if (!c) c = session_shm(WS_CLIPBOARD, sizeof(*c));
    return c;
}

int ui_clip_set(const char *text, int len) {
    struct ws_clipboard *c = clipboard();
    if (!c) return SYSERR_NOMEM;
    if (len < 0) len = (int)strlen(text);
    if (len > WS_CLIP_MAX) len = WS_CLIP_MAX;
    spin_lock(&c->lock);
    memcpy(c->text, text, (size_t)len);
    c->len = (unsigned)len;
    c->seq++;
    spin_unlock(&c->lock);
    return 0;
}

int ui_clip_get(char *buf, int max) {
    struct ws_clipboard *c = clipboard();
    if (!c || max <= 0) return 0;
    spin_lock(&c->lock);
    int n = (int)c->len < max - 1 ? (int)c->len : max - 1;
    memcpy(buf, c->text, (size_t)n);
    buf[n] = 0;
    spin_unlock(&c->lock);
    return n;
}

unsigned ui_clip_seq(void) {
    struct ws_clipboard *c = clipboard();
    return c ? c->seq : 0;
}

static char app_name[24];                       /* ui_open's title */

int ui_notify(const char *title, const char *body) {
    static struct ws_notify *q;
    if (!q) q = session_shm(WS_NOTIFY, sizeof(*q));
    if (!q) return SYSERR_NOMEM;
    if (!app_name[0]) {                          /* no window: the program's name */
        struct os_task t;
        int me = getpid();
        for (int i = 0, used; (used = taskinfo(i, &t)) >= 0; i++)
            if (used && t.pid == me) {
                snprintf(app_name, sizeof(app_name), "%s", t.name);
                break;
            }
    }
    spin_lock(&q->lock);
    unsigned seq = q->seq + 1;
    struct ws_note *n = &q->n[seq % WS_NOTES];
    n->pid = getpid();
    snprintf(n->app, sizeof(n->app), "%s", app_name);
    snprintf(n->title, sizeof(n->title), "%s", title ? title : "");
    snprintf(n->body, sizeof(n->body), "%s", body ? body : "");
    n->seq = seq;
    q->seq = seq;
    spin_unlock(&q->lock);
    return 0;
}

/* ---- Icons (ICONS.BIN: scripts/gen-icons.py) ------------------------------ */

typedef struct __attribute__((packed)) {
    char name[16];
    struct { unsigned int size, offset; } m[3];      /* 48, 96, 192 pixels */
} icon_t;

static const unsigned char *icons;
static int icon_count, icons_tried;

static const icon_t *find_icon(const char *name) {
    if (!icons_tried) {
        icons_tried = 1;
        icons = system_file("ICONS.BIN", "ICN1");
        if (icons) icon_count = *(const int *)(icons + 4);
    }
    for (int i = 0; icons && i < icon_count; i++) {
        const icon_t *ic = (const icon_t *)(icons + 8 + i * sizeof(icon_t));
        if (!strncmp(ic->name, name, 16)) return ic;
    }
    return 0;
}

/* An icon from a picture file (an installed app's icon.png): `name` is its
 * path. Square, halved (averaged) down to 256 pixels at most; kept once read. */
#define FILE_ICONS 24
static struct { char path[128]; int s; unsigned *px; } file_icons[FILE_ICONS];
static int n_file_icons;

static const unsigned *file_icon(const char *path, int *s) {
    for (int i = 0; i < n_file_icons; i++)
        if (!strcmp(file_icons[i].path, path)) {
            *s = file_icons[i].s;
            return file_icons[i].px;
        }
    if (n_file_icons == FILE_ICONS || strlen(path) >= sizeof(file_icons[0].path)) return 0;
    int k = n_file_icons++;
    snprintf(file_icons[k].path, sizeof(file_icons[k].path), "%s", path);   /* (a failed one: px 0) */
    struct os_stat st;
    if (stat(path, &st) != 0 || st.is_dir || !st.size || st.size > 4 * 1024 * 1024) return 0;
    unsigned char *data = malloc(st.size);
    int fd = data ? open(path, OPEN_READ) : -1;
    long got = fd >= 0 ? read(fd, data, st.size) : -1;
    if (fd >= 0) close(fd);
    image_t img;
    const char *error;
    int ok = got == (long)st.size && image_decode_rgba(data, st.size, &img, &error) == 0;
    free(data);
    if (!ok) return 0;
    int n = img.width < img.height ? img.width : img.height;        /* the middle square */
    unsigned *px = malloc((size_t)n * n * 4);
    if (!px) {
        image_free(&img);
        return 0;
    }
    for (int y = 0; y < n; y++)
        memcpy(px + (long)y * n, img.pixels + (long)(y + (img.height - n) / 2) * img.width + (img.width - n) / 2, (size_t)n * 4);
    image_free(&img);
    while (n > 256) {                                  /* halve: each pixel the average of four */
        int h = n / 2;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < h; x++) {
                unsigned q[4] = { px[2 * y * n + 2 * x], px[2 * y * n + 2 * x + 1], px[(2 * y + 1) * n + 2 * x], px[(2 * y + 1) * n + 2 * x + 1] };
                unsigned out = 0;
                for (int b = 0; b < 32; b += 8)
                    out |= (((q[0] >> b & 255) + (q[1] >> b & 255) + (q[2] >> b & 255) + (q[3] >> b & 255) + 2) / 4) << b;
                px[y * h + x] = out;
            }
        n = h;
    }
    file_icons[k].s = n;
    file_icons[k].px = px;
    *s = n;
    return px;
}

int ui_has_icon(const char *name) {
    int s;
    return name[0] == '/' ? file_icon(name, &s) != 0 : find_icon(name) != 0;
}

/* Premultiplied 0xAARRGGBB of texel (x, y). */
static inline unsigned texel(const unsigned *px, int s, int x, int y) {
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= s) x = s - 1;
    if (y >= s) y = s - 1;
    unsigned p = px[y * s + x], a = p >> 24;
    return a << 24 | div255(((p >> 16) & 255) * a) << 16 | div255(((p >> 8) & 255) * a) << 8 | div255((p & 255) * a);
}

static inline unsigned lerp4(unsigned a, unsigned b, unsigned f) {   /* each byte, f of 256 */
    unsigned r = 0;
    for (int k = 0; k < 32; k += 8) {
        unsigned x = (a >> k) & 255, y = (b >> k) & 255;
        r |= ((x * (256 - f) + y * f) >> 8) << k;
    }
    return r;
}

/* The icon `name` in a size x size square at (x, y), smoothly scaled from
 * the nearest stored size; alpha 0-255 fades it. -> 0, -1 if there is none. */
int ui_icon(ui_canvas *c, int x, int y, int size, const char *name, int alpha) {
    int s;
    const unsigned *px;
    if (size <= 0) return -1;
    if (name[0] == '/') {                              /* a picture file (file_icon) */
        if (!(px = file_icon(name, &s))) return -1;
    } else {
        const icon_t *ic = find_icon(name);
        if (!ic) return -1;
        int k = 0;
        while (k < 2 && (int)ic->m[k].size < size) k++;
        s = (int)ic->m[k].size;
        px = (const unsigned *)(icons + ic->m[k].offset);
    }
    int y0 = y < c->cy0 ? c->cy0 : y, y1 = y + size > c->cy1 ? c->cy1 : y + size;
    int x0 = x < c->cx0 ? c->cx0 : x, x1 = x + size > c->cx1 ? c->cx1 : x + size;
    touch(c, x0, y0, x1, y1);
    for (int py = y0; py < y1; py++) {
        int v = ((2 * (py - y) + 1) * s * 128) / size - 128;  /* 1/256 texels */
        int ty = v >> 8;
        unsigned fy = (unsigned)(v & 255);
        unsigned *row = c->px + (long)py * c->stride;
        for (int ppx = x0; ppx < x1; ppx++) {
            int u = ((2 * (ppx - x) + 1) * s * 128) / size - 128, tx = u >> 8;
            unsigned fx = (unsigned)(u & 255);
            unsigned top = lerp4(texel(px, s, tx, ty), texel(px, s, tx + 1, ty), fx);
            unsigned bot = lerp4(texel(px, s, tx, ty + 1), texel(px, s, tx + 1, ty + 1), fx);
            unsigned p = lerp4(top, bot, fy), a = p >> 24;
            if (alpha < 255) {
                p = lerp4(0, p, (unsigned)alpha);
                a = p >> 24;
            }
            if (!a) continue;
            unsigned d = row[ppx], na = 255 - a;           /* premultiplied over */
            unsigned r = ((p >> 16) & 255) + div255(((d >> 16) & 255) * na);
            unsigned g = ((p >> 8) & 255) + div255(((d >> 8) & 255) * na);
            unsigned b = (p & 255) + div255((d & 255) * na);
            row[ppx] = (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b);
        }
    }
    return 0;
}

/* ---- Widgets ------------------------------------------------------------- */

/* Semantic colours: [High Contrast][Dark][token]. DOOR default = monochrome navy-grey
 * (design/tokens.json): hue ~215 deg, low saturation, no pure black or white anywhere. */
static const unsigned color_table[2][2][UI_C_COUNT] = {
    [0][0] = {
        [UI_C_LABEL] = 0x1A2030,   [UI_C_SECONDARY] = 0x465066,   [UI_C_TERTIARY] = 0x5F6B80,
        [UI_C_WINDOW] = 0xF2F4F8,  [UI_C_TOOLBAR] = 0xF2F4F8,     [UI_C_CONTENT] = 0xF8F9FB,
        [UI_C_SIDEBAR] = 0xE9EDF2, [UI_C_SEPARATOR] = 0xD8DBE0,   [UI_C_ACCENT] = 0x3B4E6E,
        [UI_C_ROW_ALT] = 0xF1F2F5, [UI_C_FIELD] = 0xF8F9FB,       [UI_C_CONTROL] = 0xF8F9FB,
        [UI_C_CONTROL_EDGE] = 0xB1B4BC, [UI_C_CONTROL_OFF] = 0xDDE2EA,
        [UI_C_SURFACE1] = 0xF2F4F8, [UI_C_SURFACE2] = 0xF8F9FB, [UI_C_SURFACE3] = 0xDDE2EA,
        [UI_C_BORDER_STRONG] = 0xB1B4BC, [UI_C_ON_ACCENT] = 0xF8F9FB,
        [UI_C_DANGER] = 0xA83A3A,  [UI_C_SUCCESS] = 0x2F6F4E,
    },
    [0][1] = {
        [UI_C_LABEL] = 0xE8ECF2,   [UI_C_SECONDARY] = 0xAAB3C2,   [UI_C_TERTIARY] = 0x8590A0,
        [UI_C_WINDOW] = 0x1A202A,  [UI_C_TOOLBAR] = 0x1A202A,     [UI_C_CONTENT] = 0x131820,
        [UI_C_SIDEBAR] = 0x1A202A, [UI_C_SEPARATOR] = 0x333842,   [UI_C_ACCENT] = 0xA9B8D0,
        [UI_C_ROW_ALT] = 0x1C2028, [UI_C_FIELD] = 0x131820,       [UI_C_CONTROL] = 0x232A36,
        [UI_C_CONTROL_EDGE] = 0x4B515A, [UI_C_CONTROL_OFF] = 0x1A202A,
        [UI_C_SURFACE1] = 0x1A202A, [UI_C_SURFACE2] = 0x232A36, [UI_C_SURFACE3] = 0x2D3543,
        [UI_C_BORDER_STRONG] = 0x4B515A, [UI_C_ON_ACCENT] = 0x131820,
        [UI_C_DANGER] = 0xE07A7A,  [UI_C_SUCCESS] = 0x7FB89A,
    },
    [1][0] = {
        [UI_C_LABEL] = 0x0B0F17,   [UI_C_SECONDARY] = 0x232B3B,   [UI_C_TERTIARY] = 0x465066,
        [UI_C_WINDOW] = 0xF2F4F8,  [UI_C_TOOLBAR] = 0xF2F4F8,     [UI_C_CONTENT] = 0xF8F9FB,
        [UI_C_SIDEBAR] = 0xE9EDF2, [UI_C_SEPARATOR] = 0xB1B4BC,   [UI_C_ACCENT] = 0x2A3A56,
        [UI_C_ROW_ALT] = 0xE9EDF2, [UI_C_FIELD] = 0xF8F9FB,       [UI_C_CONTROL] = 0xF8F9FB,
        [UI_C_CONTROL_EDGE] = 0x465066, [UI_C_CONTROL_OFF] = 0xDDE2EA,
        [UI_C_SURFACE1] = 0xF2F4F8, [UI_C_SURFACE2] = 0xF8F9FB, [UI_C_SURFACE3] = 0xDDE2EA,
        [UI_C_BORDER_STRONG] = 0x465066, [UI_C_ON_ACCENT] = 0xF8F9FB,
        [UI_C_DANGER] = 0x8A2626,  [UI_C_SUCCESS] = 0x1F5236,
    },
    [1][1] = {
        [UI_C_LABEL] = 0xF7F9FC,   [UI_C_SECONDARY] = 0xD3D9E3,   [UI_C_TERTIARY] = 0xAAB3C2,
        [UI_C_WINDOW] = 0x1A202A,  [UI_C_TOOLBAR] = 0x1A202A,     [UI_C_CONTENT] = 0x131820,
        [UI_C_SIDEBAR] = 0x1A202A, [UI_C_SEPARATOR] = 0x4B515A,   [UI_C_ACCENT] = 0xC4D0E2,
        [UI_C_ROW_ALT] = 0x232A36, [UI_C_FIELD] = 0x131820,       [UI_C_CONTROL] = 0x232A36,
        [UI_C_CONTROL_EDGE] = 0xAAB3C2, [UI_C_CONTROL_OFF] = 0x1A202A,
        [UI_C_SURFACE1] = 0x1A202A, [UI_C_SURFACE2] = 0x232A36, [UI_C_SURFACE3] = 0x2D3543,
        [UI_C_BORDER_STRONG] = 0xAAB3C2, [UI_C_ON_ACCENT] = 0x131820,
        [UI_C_DANGER] = 0xF09A9A,  [UI_C_SUCCESS] = 0xA0D3B5,
    },
};

/* The accent presets (System Settings > Appearance): [accent][High Contrast][Dark].
 * Dark values are light tints, light values are darkened for 4.5:1 on surface1. */
static const unsigned accents[WS_ACCENTS][2][2] = {
    [WS_ACCENT_SLATE] = { { 0x3B4E6E, 0xA9B8D0 }, { 0x2A3A56, 0xC4D0E2 } },
    [WS_ACCENT_SAGE]  = { { 0x2F6B4A, 0x9DC4A8 }, { 0x1F5236, 0xB5D6BE } },
    [WS_ACCENT_CLAY]  = { { 0x8A4A32, 0xD9A38C }, { 0x6B3622, 0xEBBBA7 } },
    [WS_ACCENT_SKY]   = { { 0x2D5F8E, 0x9BB9D6 }, { 0x1E4A74, 0xB5CEE6 } },
    [WS_ACCENT_ROSE]  = { { 0x8A3D55, 0xD6A0B0 }, { 0x6B2A40, 0xE8BAC8 } },
    [WS_ACCENT_LILAC] = { { 0x5B4A8A, 0xB7A8D6 }, { 0x45366E, 0xCDC1E6 } },
    [WS_ACCENT_MINT]  = { { 0x1F6F62, 0x8FCFC0 }, { 0x14564B, 0xAADDD1 } },
    [WS_ACCENT_STONE] = { { 0x4D5565, 0xB6BCC8 }, { 0x2F3644, 0xD3D8E1 } },
};

unsigned ui_accent_color(int accent, int dark, int contrast) {
    if (accent < 0 || accent >= WS_ACCENTS) accent = 0;
    return accents[accent][contrast != 0][dark != 0];
}

/* The desktop's gradients (System Settings > Desktop & Dock): top, bottom.
 * Gradient 0 is the default, a different pair in Dark. */
void ui_wall_gradient(int i, int dark, unsigned *top, unsigned *bottom) {
    static const unsigned g[WS_WALL_GRADIENTS][2] = {
        { 0x234AC4, 0x9B5CC9 },   /* Terminal OS (dark: 0x0F1F5C, 0x4A2B72) */
        { 0xFF7E5F, 0xFEB47B },   /* Sunset */
        { 0x2193B0, 0x6DD5ED },   /* Ocean */
        { 0x134E5E, 0x71B280 },   /* Forest */
        { 0x2C3E50, 0xFD746C },   /* Dusk */
        { 0x0F2027, 0x2C5364 },   /* Night */
        { 0xEE9CA7, 0xFFDDE1 },   /* Rose */
        { 0x1D2B64, 0xF8CDDA },   /* Aurora */
    };
    if (i < 0 || i >= WS_WALL_GRADIENTS) i = 0;
    *top = g[i][0];
    *bottom = g[i][1];
    if (i == 0 && dark) {
        *top = 0x0F1F5C;
        *bottom = 0x4A2B72;
    }
}

unsigned ui_color(int token) {
    if (token < 0 || token >= UI_C_COUNT) return 0;
    int accent = WS_PREF_ACCENT(prefs);
    if (token == UI_C_ACCENT && accent) return ui_accent_color(accent, ui_pref(UI_PREF_DARK), ui_pref(UI_PREF_CONTRAST));
    return color_table[ui_pref(UI_PREF_CONTRAST)][ui_pref(UI_PREF_DARK)][token];
}

/* `c` darkened by pct percent (a pressed accent button). */
static unsigned shade(unsigned c, int pct) {
    unsigned r = ((c >> 16) & 255) * (100 - pct) / 100, g = ((c >> 8) & 255) * (100 - pct) / 100,
             b = (c & 255) * (100 - pct) / 100;
    return r << 16 | g << 8 | b;
}

/* The ring sits 2 px outside the control: its radius is the control's + 2 px. */
void ui_focus_ring(ui_canvas *c, int x, int y, int w, int h, int r, int scale) {
    int g = 2 * scale;
    ui_round_ex(c, x - g, y - g, w + 2 * g, h + 2 * g, r + g, UI_ACCENT, ui_pref(UI_PREF_CONTRAST) ? 255 : 150, UI_ALL);
}

void ui_button_ex(ui_canvas *c, int x, int y, int w, int h, const char *label, int scale, int flags) {
    int r = (flags & UI_BTN_LARGE) ? UI_R_FULL : UI_R_MEDIUM * scale;      /* capsule, or radius.medium */
    int off = flags & UI_BTN_DISABLED, down = (flags & UI_BTN_PRESSED) && !off;
    int accent = (down || ((flags & UI_BTN_DEFAULT) && !off));
    unsigned face = off ? ui_color(UI_C_CONTROL_OFF) : accent ? (down ? shade(UI_ACCENT, 20) : UI_ACCENT) : ui_color(UI_C_CONTROL);
    unsigned ink = off ? ui_color(UI_C_TERTIARY) : accent ? ui_color(UI_C_ON_ACCENT) : UI_TEXT;
    if ((flags & UI_BTN_FOCUSED) && !off) ui_focus_ring(c, x, y, w, h, r > h / 2 ? h / 2 : r, scale);
    if (!off) ui_shadow(c, x, y + scale, w, h, r > h / 2 ? h / 2 : r, 2 * scale, 40);
    ui_round(c, x, y, w, h, r, accent ? face : ui_color(UI_C_CONTROL_EDGE));
    ui_round(c, x + 1, y + 1, w - 2, h - 2, r > h / 2 ? (h - 2) / 2 : r - 1, face);
    if ((flags & UI_BTN_HOVER) && !off)                                    /* hover: +10% */
        ui_round_ex(c, x, y, w, h, r, (accent || ui_pref(UI_PREF_DARK)) ? 0xFFFFFF : 0x000000, 26, UI_ALL);
    ui_text(c, x + (w - ui_text_width(label, scale)) / 2, y + (h - 16 * scale) / 2, label, ink, scale);
}

void ui_button(ui_canvas *c, int x, int y, int w, int h, const char *label, int scale, int pressed) {
    ui_button_ex(c, x, y, w, h, label, scale, pressed ? UI_BTN_PRESSED : 0);
}

void ui_textfield(ui_canvas *c, int x, int y, int w, int h, const char *text, int scale, int focused) {
    ui_textfield_at(c, x, y, w, h, text, scale, focused, (int)strlen(text));
}

/* Bytes [from, to) of s, as wide as drawn. */
static int width_of(const char *s, int from, int to, int scale) {
    char part[256];
    int n = to - from;
    if (n <= 0) return 0;
    if (n > 255) n = 255;
    memcpy(part, s + from, (size_t)n);
    part[n] = 0;
    return ui_text_width(part, scale);
}

void ui_textfield_at(ui_canvas *c, int x, int y, int w, int h, const char *text, int scale, int focused, int caret) {
    int r = UI_R_MEDIUM * scale;                                           /* radius.medium: inputs */
    if (focused) ui_focus_ring(c, x, y, w, h, r, scale);
    ui_round(c, x, y, w, h, r, focused ? UI_ACCENT : ui_color(UI_C_CONTROL_EDGE));
    ui_round(c, x + 1, y + 1, w - 2, h - 2, r - 1, ui_color(UI_C_FIELD));
    int n = (int)strlen(text), room = w - 16 * scale;
    if (caret < 0 || caret > n) caret = n;
    int from = 0;                                       /* the caret stays in view */
    while (from < caret && width_of(text, from, caret, scale) > room) {
        from++;
        while (from < caret && ((unsigned char)text[from] & 0xC0) == 0x80) from++;
    }
    int tx = x + 8 * scale, ty = y + (h - 16 * scale) / 2;
    ui_clip(c, x + 4 * scale, y, w - 8 * scale, h);
    ui_text(c, tx, ty, text + from, UI_TEXT, scale);
    ui_noclip(c);
    if (focused) ui_fill(c, tx + width_of(text, from, caret, scale) + scale, ty + scale, scale, 14 * scale, UI_ACCENT);
}

static int row_height(int scale) { return 24 * scale; }

int ui_list_rows(int h, int scale) { return h / row_height(scale); }
int ui_list_hit(int y, int scale) { return y < 0 ? -1 : y / row_height(scale); }

void ui_list_icons(ui_canvas *c, int x, int y, int w, int h, const char *const *items,
                   const char *const *icon_names, int count, int selected, int first, int scale) {
    ui_fill(c, x, y, w, h, ui_color(UI_C_CONTENT));
    int rows = ui_list_rows(h, scale), rh = row_height(scale), is = 16 * scale;
    for (int i = 0; i < rows && first + i < count; i++) {
        int k = first + i, ry = y + i * rh, tx = x + 16 * scale;
        if (k == selected) ui_round(c, x + 4 * scale, ry + 2 * scale, w - 8 * scale, rh - 4 * scale, UI_R_SMALL * scale, UI_ACCENT);
        else if (k % 2) ui_fill(c, x, ry, w, rh, ui_color(UI_C_ROW_ALT));
        if (icon_names && icon_names[k] && ui_icon(c, tx, ry + (rh - is) / 2, is, icon_names[k], 255) == 0)
            tx += is + 8 * scale;
        ui_text(c, tx, ry + (rh - 16 * scale) / 2, items[k], k == selected ? ui_color(UI_C_ON_ACCENT) : UI_TEXT, scale);
    }
}

void ui_list(ui_canvas *c, int x, int y, int w, int h, const char *const *items, int count,
             int selected, int first, int scale) {
    ui_list_icons(c, x, y, w, h, items, 0, count, selected, first, scale);
}

/* ---- Windows ------------------------------------------------------------- */

int ui_desktop(void) {
    int p = port_lookup(WS_SERVICE);
    if (p < 0) return 0;
    port_close(p);
    return 1;
}

int ui_scale(void) {
    struct os_gfx_info g;
    if (gfx_info(&g) < 0) return 1;
    if (g.cell_w >= 16) return 2;
    static struct ws_settings *cfg;                   /* Larger Text (Accessibility) */
    if (!cfg) cfg = shm_map(WS_SETTINGS, sizeof(*cfg));
    return cfg && cfg->magic == WS_SETTINGS_MAGIC && cfg->large_text && g.width >= 1600 ? 2 : 1;
}

int ui_open(ui_window *w, const char *title, int width, int height) {
    int server = -1;
    for (int i = 0; i < 20 && (server = port_lookup(WS_SERVICE)) < 0; i++) sleep_ms(50);
    if (server < 0) return server;
    struct ws_request q;
    memset(&q, 0, sizeof(q));
    q.op = WS_CREATE;
    q.w = width;
    q.h = height;
    q.pid = getpid();
    snprintf(q.title, sizeof(q.title), "%s", title);
    if (!app_name[0]) snprintf(app_name, sizeof(app_name), "%s", title);
    struct ws_reply r;
    int n = port_call(server, &q, sizeof(q), &r, sizeof(r), 5000);
    port_close(server);
    if (n < (int)sizeof(r)) return n < 0 ? n : SYSERR_BADCALL;
    if (r.id < 0) return r.id;
    width = r.w;                                     /* maybe smaller: it fits the screen */
    height = r.h;
    w->s = shm_map(r.shm, ws_surface_size(width, height));
    if (!w->s) return SYSERR_NOMEM;
    w->id = r.id;
    w->x = r.x;
    w->y = r.y;
    w->scale = ui_scale();
    prefs = w->s->prefs;
    ui_canvas_init(&w->c, (unsigned *)((char *)w->s + WS_HEADER), width, height, width);
    return 0;
}

void ui_set_title(ui_window *w, const char *title) {
    int server = port_lookup(WS_SERVICE);
    if (server < 0) return;
    struct ws_request q;
    memset(&q, 0, sizeof(q));
    q.op = WS_TITLE;
    q.id = w->id;
    q.pid = getpid();
    snprintf(q.title, sizeof(q.title), "%s", title);
    port_send(server, &q, sizeof(q), -1);
    port_close(server);
}

/* The frame is done: the server may show it. Returns once the server has
 * read it (by the CPU or the GPU), so the next drawing cannot be seen half
 * done; this also paces a program at the screen's rate. At most 50 ms (a
 * busy or stopped server does not stop the program). */
void ui_damage(ui_window *w, int x, int y, int width, int height) {
    ui_canvas *c = &w->c;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + width > c->w ? c->w : x + width, y1 = y + height > c->h ? c->h : y + height;
    touch(c, x0, y0, x1, y1);
}

void ui_present(ui_window *w) {
    prefs = w->s->prefs;
    ui_canvas *c = &w->c;
    struct ws_surface *s = w->s;
    if (c->dx1 <= c->dx0) {                          /* nothing through ui_: all of it (to be safe) */
        c->dx0 = c->dy0 = 0;
        c->dx1 = c->w;
        c->dy1 = c->h;
    }
    if (s->dirty_x1 <= s->dirty_x0) {                /* the server took the last: this one alone */
        s->dirty_x0 = c->dx0; s->dirty_y0 = c->dy0; s->dirty_x1 = c->dx1; s->dirty_y1 = c->dy1;
    } else {                                         /* not looked at yet: both */
        if (c->dx0 < s->dirty_x0) s->dirty_x0 = c->dx0;
        if (c->dy0 < s->dirty_y0) s->dirty_y0 = c->dy0;
        if (c->dx1 > s->dirty_x1) s->dirty_x1 = c->dx1;
        if (c->dy1 > s->dirty_y1) s->dirty_y1 = c->dy1;
    }
    c->dx0 = c->dy0 = c->dx1 = c->dy1 = 0;
    unsigned d = ++w->s->damage;
    unsigned long until = uptime_ms() + 50;
    while ((int)(w->s->released - d) < 0 && uptime_ms() < until) sleep_ms(1);
}

void ui_set_resizable(ui_window *w) {
    int server = port_lookup(WS_SERVICE);
    if (server < 0) return;
    struct ws_request q;
    memset(&q, 0, sizeof(q));
    q.op = WS_RESIZABLE;
    q.id = w->id;
    q.pid = getpid();
    port_send(server, &q, sizeof(q), -1);
    port_close(server);
}

/* WS_EV_RESIZE: a new surface of that size from the server, the canvas on it. */
static void resize(ui_window *w, int width, int height) {
    int server = port_lookup(WS_SERVICE);
    if (server < 0) return;
    struct ws_request q;
    memset(&q, 0, sizeof(q));
    q.op = WS_RESIZE;
    q.id = w->id;
    q.pid = getpid();
    q.w = width;
    q.h = height;
    struct ws_reply r;
    int n = port_call(server, &q, sizeof(q), &r, sizeof(r), 5000);
    port_close(server);
    if (n < (int)sizeof(r) || r.id < 0) return;
    struct ws_surface *s = shm_map(r.shm, ws_surface_size(width, height));
    if (!s) return;
    munmap(w->s);
    w->s = s;
    w->x = r.x;
    w->y = r.y;
    ui_canvas_init(&w->c, (unsigned *)((char *)s + WS_HEADER), width, height, width);
}

int ui_poll(ui_window *w, struct ws_event *e) {
    struct ws_surface *s = w->s;
    prefs = s->prefs;
    if (s->ev_tail == s->ev_head) return 0;
    *e = s->ev[s->ev_tail % WS_EVENTS];
    s->ev_tail++;
    /* Pointer moves with no button down: only the newest of a run counts
     * (hover). With a button down every one does (drawing, dragging). */
    while (e->type == WS_EV_MOVE && !e->buttons && s->ev_tail != s->ev_head &&
           s->ev[s->ev_tail % WS_EVENTS].type == WS_EV_MOVE && !s->ev[s->ev_tail % WS_EVENTS].buttons) {
        *e = s->ev[s->ev_tail % WS_EVENTS];
        s->ev_tail++;
    }
    if (e->type == WS_EV_RESIZE) resize(w, e->x, e->y);
    return 1;
}

/* Sleeps on the event counter: the server wakes it (a futex in the shared
 * surface) as soon as it adds an event. */
int ui_wait(ui_window *w, struct ws_event *e, int timeout_ms) {
    unsigned long until = uptime_ms() + (unsigned long)timeout_ms;
    while (!ui_poll(w, e)) {
        if (timeout_ms && uptime_ms() >= until) return 0;
        futex(FUTEX_WAIT, (volatile int *)&w->s->ev_head, (int)w->s->ev_tail);
    }
    return 1;
}