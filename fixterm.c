/*
 * fixterm - a terminal emulator with a constant-size character grid
 * (80x25 by default; --size=COLSxROWS to change).
 *
 * Copyright (C) 2026 Your Name
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The PTY is created at the grid size and never resized. When the
 * window changes size, glyphs are re-rasterized at a new size so the
 * grid always fills (or fits inside) the window.
 *
 * Stack: SDL2 (window/input/render), FreeType (glyphs),
 *        fontconfig (font lookup), libvterm (escape sequence emulation).
 *
 * Keys handled by fixterm itself:
 *   Shift+PageUp / Shift+PageDown   scroll back / forward
 *   Ctrl+Shift+C                    copy selection (or whole screen)
 *   Ctrl+Shift+A                    copy everything incl. scrollback
 *   Ctrl+Shift+V                    paste clipboard
 *   Left-drag                       select text
 *   Ctrl+Shift+F                    toggle letterbox <-> fill
 *   Ctrl+Shift+M                    show/hide the menu bar
 *   Right-click                     context menu
 *   Ctrl+Shift+Q                    quit
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <limits.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <SDL.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <vterm.h>

/* grid size: default 80x25, override with --size=COLSxROWS */
static int COLS = 80, ROWS = 25;
#define MAX_SCROLLBACK 5000
#define MAX_FACES 8
#define CACHE_SIZE 8192

/* ---------- global state ---------- */

static int master_fd = -1;
static pid_t child_pid = -1;

static VTerm *vt;
static VTermScreen *vts;

static SDL_Window *win;
static SDL_Renderer *ren;
static int win_w, win_h;
static int fill_mode = 0;
static int dirty = 1;

/* cursor properties */
static int cur_visible = 1, cur_blink = 1, cur_shape = VTERM_PROP_CURSORSHAPE_BLOCK;
static VTermPos cur_pos;
static int has_focus = 1;

/* scrollback ring */
static VTermScreenCell *sb[MAX_SCROLLBACK];
static int sb_count = 0, sb_head = 0; /* sb_head = next write slot */
static int sb_offset = 0;             /* lines scrolled back (0 = live) */

/* ---------- fonts ---------- */

typedef struct {
    FT_Face face;
} Font;

static FT_Library ft;
static Font fonts[MAX_FACES];
static int nfonts = 0;
static FT_Face bold_face = NULL;

/* metrics of the primary face, as ratios of the em size */
static double adv_ratio, lh_ratio, asc_ratio;

/* current layout */
static double cell_w, cell_h; /* float cell size in pixels */
static double em_w, em_h;     /* em size passed to FreeType */
static int off_x, off_y;      /* grid origin inside the window */
static int baseline;          /* pixels from cell top to baseline */

/* menu bar / UI state (UI text uses its own fixed-size font) */
static int menubar_visible = 1;
static char *primary_path;
static FT_Face ui_face;
static double ui_scale = 1.0;
static int ui_px = 15, ui_adv = 9, ui_asc = 12, ui_line = 18, mb_h = 0;
static int menu_open = 0, bar_open = -1, hover_item = -1, hover_bar = -1;
static void draw_menus(void);
static void close_menus(void);
static void toggle_menubar(void);

/* ---------- saved settings (~/.config/fixterm/config) ---------- */

static void config_path(char *out, size_t n, int make_dir) {
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    char dir[PATH_MAX - 16];
    if (xdg && *xdg) snprintf(dir, sizeof dir, "%s/fixterm", xdg);
    else snprintf(dir, sizeof dir, "%s/.config/fixterm", home ? home : ".");
    if (make_dir) {
        char parent[PATH_MAX - 16];
        snprintf(parent, sizeof parent, "%s", dir);
        char *slash = strrchr(parent, '/');
        if (slash) { *slash = 0; mkdir(parent, 0755); }
        mkdir(dir, 0755);
    }
    snprintf(out, n, "%s/config", dir);
}

static void load_config(void) {
    char path[PATH_MAX];
    config_path(path, sizeof path, 0);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        int v;
        if (sscanf(line, "fill=%d", &v) == 1) fill_mode = v != 0;
        else if (sscanf(line, "menubar=%d", &v) == 1) menubar_visible = v != 0;
    }
    fclose(f);
}

static void save_config(void) {
    char path[PATH_MAX];
    config_path(path, sizeof path, 1);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "fill=%d\nmenubar=%d\n", fill_mode, menubar_visible);
    fclose(f);
}

static char *find_font_path(const char *family, int bold) {
    if (strchr(family, '/')) return strdup(family);
    FcPattern *pat = FcPatternCreate();
    FcPatternAddString(pat, FC_FAMILY, (const FcChar8 *)family);
    if (bold) FcPatternAddInteger(pat, FC_WEIGHT, FC_WEIGHT_BOLD);
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res;
    FcPattern *m = FcFontMatch(NULL, pat, &res);
    char *out = NULL;
    if (m) {
        /* fontconfig always returns *something*; make sure it is what we asked for */
        FcChar8 *name;
        int ok = 0;
        for (int i = 0; FcPatternGetString(m, FC_FAMILY, i, &name) == FcResultMatch; i++)
            if (strcasecmp((const char *)name, family) == 0) ok = 1;
        FcChar8 *file;
        if (ok && FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch)
            out = strdup((const char *)file);
        FcPatternDestroy(m);
    }
    FcPatternDestroy(pat);
    return out;
}

static void add_font(const char *family) {
    if (nfonts >= MAX_FACES) return;
    char *path = find_font_path(family, 0);
    if (!path) return;
    FT_Face f;
    if (FT_New_Face(ft, path, 0, &f) == 0) {
        fonts[nfonts++].face = f;
        if (nfonts == 1) primary_path = strdup(path);
        if (nfonts == 1) {
            char *bp = find_font_path(family, 1);
            if (bp) {
                if (strcmp(bp, path) != 0 && FT_New_Face(ft, bp, 0, &bold_face) != 0)
                    bold_face = NULL;
                free(bp);
            }
        }
    }
    free(path);
}

static void set_face_size(FT_Face f) {
    FT_Set_Char_Size(f, (FT_F26Dot6)(em_w * 64), (FT_F26Dot6)(em_h * 64), 72, 72);
}

static void measure_primary(void) {
    FT_Face f = fonts[0].face;
    FT_Set_Char_Size(f, 1000 * 64, 1000 * 64, 72, 72);
    FT_Load_Char(f, 'M', FT_LOAD_DEFAULT);
    adv_ratio = (f->glyph->advance.x / 64.0) / 1000.0;
    lh_ratio = (f->size->metrics.height / 64.0) / 1000.0;
    asc_ratio = (f->size->metrics.ascender / 64.0) / 1000.0;
}

/* ---------- glyph cache ---------- */

typedef struct {
    uint64_t key; /* 0 = empty */
    SDL_Texture *tex;
    int w, h, left, top;
    int stretch; /* box/block glyph: texture is a whole cell */
} Glyph;

static Glyph cache[CACHE_SIZE];
static int cache_used = 0;

static void cache_flush(void) {
    for (int i = 0; i < CACHE_SIZE; i++) {
        if (cache[i].tex) SDL_DestroyTexture(cache[i].tex);
        memset(&cache[i], 0, sizeof cache[i]);
    }
    cache_used = 0;
}

static int is_boxlike(uint32_t cp) { return cp >= 0x2500 && cp <= 0x259F; }

static SDL_Texture *make_texture(const uint8_t *alpha, int w, int h, int pitch) {
    if (w <= 0 || h <= 0) return NULL;
    uint32_t *px = malloc((size_t)w * h * 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            px[y * w + x] = ((uint32_t)alpha[y * pitch + x] << 24) | 0x00FFFFFF;
    SDL_Texture *t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, w, h);
    if (t) {
        SDL_UpdateTexture(t, NULL, px, w * 4);
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    }
    free(px);
    return t;
}

static int load_glyph_bitmap(uint32_t cp, int bold, FT_Face *out_face) {
    FT_Face order[MAX_FACES + 1];
    int n = 0;
    if (bold && bold_face) order[n++] = bold_face;
    for (int i = 0; i < nfonts; i++) order[n++] = fonts[i].face;
    for (int i = 0; i < n; i++) {
        FT_UInt idx = FT_Get_Char_Index(order[i], cp);
        if (!idx) continue;
        if (FT_Load_Glyph(order[i], idx, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT) == 0) {
            *out_face = order[i];
            return 1;
        }
    }
    return 0;
}

static Glyph *get_glyph(uint32_t cp, int bold, int cw, int ch) {
    int box = is_boxlike(cp);
    uint64_t key = ((uint64_t)cp << 40) | ((uint64_t)bold << 39) |
                   (box ? ((uint64_t)(cw & 0xFF) << 8 | (ch & 0xFF)) : 0) | (1ULL << 38);
    uint32_t h = (uint32_t)((key * 11400714819323198485ULL) >> 51) % CACHE_SIZE;
    for (int probe = 0; probe < CACHE_SIZE; probe++) {
        Glyph *g = &cache[(h + probe) % CACHE_SIZE];
        if (g->key == key) return g;
        if (g->key == 0) {
            if (cache_used > CACHE_SIZE * 3 / 4) { cache_flush(); return get_glyph(cp, bold, cw, ch); }
            g->key = key;
            cache_used++;
            FT_Face f;
            if (!load_glyph_bitmap(cp, bold, &f)) return g; /* tex == NULL: draws nothing */
            FT_GlyphSlot s = f->glyph;
            if (s->bitmap.pixel_mode != FT_PIXEL_MODE_GRAY) return g;
            if (box) {
                /* paint the glyph into a whole-cell buffer, then stretch it to
                   the exact destination rect so lines meet across cells */
                int bw = cw > 0 ? cw : 1, bh = ch > 0 ? ch : 1;
                uint8_t *buf = calloc((size_t)bw * bh, 1);
                int ox = s->bitmap_left, oy = baseline - s->bitmap_top;
                for (unsigned y = 0; y < s->bitmap.rows; y++)
                    for (unsigned x = 0; x < s->bitmap.width; x++) {
                        int dx = ox + (int)x, dy = oy + (int)y;
                        if (dx < 0 || dy < 0 || dx >= bw || dy >= bh) continue;
                        buf[dy * bw + dx] = s->bitmap.buffer[y * s->bitmap.pitch + x];
                    }
                g->tex = make_texture(buf, bw, bh, bw);
                g->w = bw; g->h = bh; g->stretch = 1;
                free(buf);
            } else {
                g->tex = make_texture(s->bitmap.buffer, s->bitmap.width, s->bitmap.rows, s->bitmap.pitch);
                g->w = s->bitmap.width; g->h = s->bitmap.rows;
                g->left = s->bitmap_left; g->top = s->bitmap_top;
            }
            return g;
        }
    }
    cache_flush();
    return get_glyph(cp, bold, cw, ch);
}

/* ---------- UI font (menus) ---------- */

typedef struct { SDL_Texture *tex; int w, h, left, top, loaded; } UiGlyph;
static UiGlyph ui_gl[128];

static void ui_setup(double scale) {
    for (int i = 0; i < 128; i++) {
        if (ui_gl[i].tex) SDL_DestroyTexture(ui_gl[i].tex);
        memset(&ui_gl[i], 0, sizeof ui_gl[i]);
    }
    if (!ui_face) { mb_h = 0; return; }
    ui_scale = scale;
    ui_px = (int)(15 * scale + 0.5);
    if (ui_px < 10) ui_px = 10;
    FT_Set_Pixel_Sizes(ui_face, 0, ui_px);
    FT_Load_Char(ui_face, 'M', FT_LOAD_DEFAULT);
    ui_adv = ui_face->glyph->advance.x >> 6;
    ui_asc = (ui_face->size->metrics.ascender + 63) >> 6;
    ui_line = (ui_face->size->metrics.height + 63) >> 6;
    mb_h = menubar_visible ? ui_line + (ui_px / 3) * 2 + 2 : 0;
}

static UiGlyph *ui_glyph(unsigned char ch) {
    if (ch >= 128) ch = '?';
    UiGlyph *g = &ui_gl[ch];
    if (g->loaded) return g;
    g->loaded = 1;
    if (FT_Load_Char(ui_face, ch, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT) == 0 &&
        ui_face->glyph->bitmap.pixel_mode == FT_PIXEL_MODE_GRAY) {
        FT_GlyphSlot s = ui_face->glyph;
        g->tex = make_texture(s->bitmap.buffer, s->bitmap.width, s->bitmap.rows, s->bitmap.pitch);
        g->w = s->bitmap.width; g->h = s->bitmap.rows;
        g->left = s->bitmap_left; g->top = s->bitmap_top;
    }
    return g;
}

static void ui_text(int x, int base, const char *str, int r, int g, int b) {
    for (const unsigned char *p = (const unsigned char *)str; *p; p++, x += ui_adv) {
        UiGlyph *gl = ui_glyph(*p);
        if (!gl->tex) continue;
        SDL_SetTextureColorMod(gl->tex, r, g, b);
        SDL_Rect d = {x + gl->left, base - gl->top, gl->w, gl->h};
        SDL_RenderCopy(ren, gl->tex, NULL, &d);
    }
}

static void ui_rect(int x, int y, int w, int h, int r, int g, int b) {
    SDL_SetRenderDrawColor(ren, r, g, b, 255);
    SDL_Rect q = {x, y, w, h};
    SDL_RenderFillRect(ren, &q);
}

/* ---------- layout ---------- */

static void relayout(void) {
    SDL_GetRendererOutputSize(ren, &win_w, &win_h);
    {
        int ww, wh;
        SDL_GetWindowSize(win, &ww, &wh);
        ui_setup(ww > 0 ? (double)win_w / ww : 1.0);
    }
    if (win_w < 80) win_w = 80;
    if (win_h < 50 + mb_h) win_h = 50 + mb_h;
    int avail_h = win_h - mb_h; /* the menu bar sits above the grid */
    if (fill_mode) {
        cell_w = win_w / (double)COLS;
        cell_h = avail_h / (double)ROWS;
        em_w = cell_w / adv_ratio;
        em_h = cell_h / lh_ratio;
        off_x = 0;
        off_y = mb_h;
    } else {
        double em = (win_w / (COLS * adv_ratio));
        double em2 = (avail_h / (ROWS * lh_ratio));
        if (em2 < em) em = em2;
        em_w = em_h = em;
        cell_w = em * adv_ratio;
        cell_h = em * lh_ratio;
        off_x = (int)((win_w - cell_w * COLS) / 2);
        off_y = mb_h + (int)((avail_h - cell_h * ROWS) / 2);
    }
    for (int i = 0; i < nfonts; i++) set_face_size(fonts[i].face);
    if (bold_face) set_face_size(bold_face);
    baseline = (int)(asc_ratio * em_h + 0.5);
    cache_flush();
    dirty = 1;
}

static void toggle_menubar(void) {
    menubar_visible = !menubar_visible;
    save_config();
    close_menus();
    relayout();
}

/* ---------- libvterm callbacks ---------- */

static void pty_write(const char *buf, size_t len) {
    while (len > 0) {
        ssize_t n = write(master_fd, buf, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) {
                struct pollfd p = {master_fd, POLLOUT, 0};
                poll(&p, 1, 100);
                continue;
            }
            return;
        }
        buf += n;
        len -= n;
    }
}

static void vt_output(const char *s, size_t len, void *user) {
    (void)user;
    pty_write(s, len);
}

static int cb_damage(VTermRect r, void *u) { (void)r; (void)u; dirty = 1; return 1; }
static int cb_movecursor(VTermPos pos, VTermPos old, int visible, void *u) {
    (void)old; (void)u;
    cur_pos = pos; cur_visible = visible; dirty = 1;
    return 1;
}
static int cb_settermprop(VTermProp prop, VTermValue *val, void *u) {
    (void)u;
    switch (prop) {
    case VTERM_PROP_CURSORVISIBLE: cur_visible = val->boolean; break;
    case VTERM_PROP_CURSORBLINK:   cur_blink = val->boolean; break;
    case VTERM_PROP_CURSORSHAPE:   cur_shape = val->number; break;
    default: break;
    }
    dirty = 1;
    return 1;
}
static int cb_bell(void *u) { (void)u; return 1; }

static int cb_sb_pushline(int cols, const VTermScreenCell *cells, void *u) {
    (void)u;
    if (!sb[sb_head]) sb[sb_head] = malloc(sizeof(VTermScreenCell) * COLS);
    int n = cols < COLS ? cols : COLS;
    memcpy(sb[sb_head], cells, sizeof(VTermScreenCell) * n);
    for (int i = n; i < COLS; i++) memset(&sb[sb_head][i], 0, sizeof(VTermScreenCell));
    sb_head = (sb_head + 1) % MAX_SCROLLBACK;
    if (sb_count < MAX_SCROLLBACK) sb_count++;
    if (sb_offset > 0 && sb_offset < sb_count) sb_offset++; /* keep view stable */
    return 1;
}
static int cb_sb_popline(int cols, VTermScreenCell *cells, void *u) {
    (void)cols; (void)cells; (void)u;
    return 0;
}

static int cb_sb_clear(void *u) {
    (void)u;
    for (int i = 0; i < MAX_SCROLLBACK; i++) { free(sb[i]); sb[i] = NULL; }
    sb_count = sb_head = sb_offset = 0;
    dirty = 1;
    return 1;
}

static const VTermScreenCallbacks screen_cbs = {
    .damage = cb_damage,
    .movecursor = cb_movecursor,
    .settermprop = cb_settermprop,
    .bell = cb_bell,
    .sb_pushline = cb_sb_pushline,
    .sb_popline = cb_sb_popline,
    .sb_clear = cb_sb_clear,
};

/* ---------- colors ---------- */

/* IBM VGA text-mode palette */
static const uint8_t vga[16][3] = {
    {0x00, 0x00, 0x00}, {0xAA, 0x00, 0x00}, {0x00, 0xAA, 0x00}, {0xAA, 0x55, 0x00},
    {0x00, 0x00, 0xAA}, {0xAA, 0x00, 0xAA}, {0x00, 0xAA, 0xAA}, {0xAA, 0xAA, 0xAA},
    {0x55, 0x55, 0x55}, {0xFF, 0x55, 0x55}, {0x55, 0xFF, 0x55}, {0xFF, 0xFF, 0x55},
    {0x55, 0x55, 0xFF}, {0xFF, 0x55, 0xFF}, {0x55, 0xFF, 0xFF}, {0xFF, 0xFF, 0xFF},
};

static void setup_palette(void) {
    VTermState *st = vterm_obtain_state(vt);
    for (int i = 0; i < 16; i++) {
        VTermColor c;
        vterm_color_rgb(&c, vga[i][0], vga[i][1], vga[i][2]);
        vterm_state_set_palette_color(st, i, &c);
    }
    VTermColor fg, bg;
    vterm_color_rgb(&fg, 0xAA, 0xAA, 0xAA);
    vterm_color_rgb(&bg, 0x00, 0x00, 0x00);
    vterm_state_set_default_colors(st, &fg, &bg);
}

static void to_rgb(VTermColor c, uint8_t *r, uint8_t *g, uint8_t *b) {
    vterm_screen_convert_color_to_rgb(vts, &c);
    *r = c.rgb.red; *g = c.rgb.green; *b = c.rgb.blue;
}

/* ---------- rendering ---------- */

static int col_x(int c) { return off_x + (int)(c * cell_w + 0.5); }
static int row_y(int r) { return off_y + (int)(r * cell_h + 0.5); }

static void render_cell(const VTermScreenCell *cell, int r, int c, int is_cursor, int blink_on, int sel) {
    if (cell->chars[0] == (uint32_t)-1) return; /* right half of a wide char */
    int width = cell->width > 0 ? cell->width : 1;
    int x0 = col_x(c), x1 = col_x(c + width), y0 = row_y(r), y1 = row_y(r + 1);
    int cw = x1 - x0, ch = y1 - y0;

    uint8_t fr, fg, fb, br, bg, bb;
    to_rgb(cell->fg, &fr, &fg, &fb);
    to_rgb(cell->bg, &br, &bg, &bb);
    if (cell->attrs.reverse ^ sel) {
        uint8_t t;
        t = fr; fr = br; br = t;
        t = fg; fg = bg; bg = t;
        t = fb; fb = bb; bb = t;
    }
    int block_cursor = is_cursor && cur_visible && has_focus && (!cur_blink || blink_on) &&
                       cur_shape == VTERM_PROP_CURSORSHAPE_BLOCK;
    if (block_cursor) {
        uint8_t t;
        t = fr; fr = br; br = t;
        t = fg; fg = bg; bg = t;
        t = fb; fb = bb; bb = t;
    }

    SDL_Rect cellr = {x0, y0, cw, ch};
    SDL_SetRenderDrawColor(ren, br, bg, bb, 255);
    SDL_RenderFillRect(ren, &cellr);

    int show_text = !(cell->attrs.blink && !blink_on);
    if (show_text) {
        SDL_Rect clip = cellr;
        SDL_RenderSetClipRect(ren, &clip);
        for (int i = 0; i < VTERM_MAX_CHARS_PER_CELL && cell->chars[i]; i++) {
            uint32_t cp = cell->chars[i];
            if (cp == ' ' || cp < 0x20) continue;
            Glyph *g = get_glyph(cp, cell->attrs.bold, cw, ch);
            if (!g->tex) continue;
            SDL_SetTextureColorMod(g->tex, fr, fg, fb);
            if (g->stretch) {
                SDL_RenderCopy(ren, g->tex, NULL, &cellr);
            } else {
                SDL_Rect d = {x0 + g->left, y0 + baseline - g->top, g->w, g->h};
                SDL_RenderCopy(ren, g->tex, NULL, &d);
            }
        }
        SDL_RenderSetClipRect(ren, NULL);
    }
    SDL_SetRenderDrawColor(ren, fr, fg, fb, 255);
    if (cell->attrs.underline) {
        SDL_Rect u = {x0, y1 - (ch / 12 > 1 ? ch / 12 : 1) - 1, cw, ch / 12 > 1 ? ch / 12 : 1};
        SDL_RenderFillRect(ren, &u);
    }
    if (cell->attrs.strike) {
        SDL_Rect s = {x0, y0 + ch / 2, cw, 1};
        SDL_RenderFillRect(ren, &s);
    }
    if (is_cursor && cur_visible && (!cur_blink || blink_on || !has_focus)) {
        uint8_t cr, cg, cb;
        to_rgb(cell->fg, &cr, &cg, &cb);
        SDL_SetRenderDrawColor(ren, cr, cg, cb, 255);
        if (!has_focus) {
            SDL_RenderDrawRect(ren, &cellr);
        } else if (cur_shape == VTERM_PROP_CURSORSHAPE_UNDERLINE) {
            SDL_Rect u = {x0, y1 - (ch / 8 > 1 ? ch / 8 : 2), cw, ch / 8 > 1 ? ch / 8 : 2};
            SDL_RenderFillRect(ren, &u);
        } else if (cur_shape == VTERM_PROP_CURSORSHAPE_BAR_LEFT) {
            SDL_Rect b = {x0, y0, cw / 8 > 1 ? cw / 8 : 2, ch};
            SDL_RenderFillRect(ren, &b);
        }
    }
}

/* ---------- selection and copy ---------- */

static int sel_active = 0, sel_dragging = 0;
static int sel_ar, sel_ac, sel_br, sel_bc; /* anchor and current end, in view cells */

/* the cell shown at view position (r,c): live screen or scrollback */
static void get_view_cell(int r, int c, VTermScreenCell *cell) {
    int srow = r - sb_offset;
    if (srow >= 0) {
        VTermPos p = {srow, c};
        vterm_screen_get_cell(vts, p, cell);
    } else {
        int back = -srow; /* 1 = newest scrollback line */
        if (back > sb_count) memset(cell, 0, sizeof *cell);
        else *cell = sb[(sb_head - back + MAX_SCROLLBACK) % MAX_SCROLLBACK][c];
    }
}

static void sel_order(int *r0, int *c0, int *r1, int *c1) {
    if (sel_ar < sel_br || (sel_ar == sel_br && sel_ac <= sel_bc)) {
        *r0 = sel_ar; *c0 = sel_ac; *r1 = sel_br; *c1 = sel_bc;
    } else {
        *r0 = sel_br; *c0 = sel_bc; *r1 = sel_ar; *c1 = sel_ac;
    }
}

static int in_selection(int r, int c) {
    if (!sel_active) return 0;
    int r0, c0, r1, c1;
    sel_order(&r0, &c0, &r1, &c1);
    if (r < r0 || r > r1) return 0;
    if (r == r0 && c < c0) return 0;
    if (r == r1 && c > c1) return 0;
    return 1;
}

static char *put_utf8(char *p, uint32_t cp) {
    if (cp < 0x80) *p++ = cp;
    else if (cp < 0x800) { *p++ = 0xC0 | (cp >> 6); *p++ = 0x80 | (cp & 0x3F); }
    else if (cp < 0x10000) { *p++ = 0xE0 | (cp >> 12); *p++ = 0x80 | ((cp >> 6) & 0x3F); *p++ = 0x80 | (cp & 0x3F); }
    else { *p++ = 0xF0 | (cp >> 18); *p++ = 0x80 | ((cp >> 12) & 0x3F); *p++ = 0x80 | ((cp >> 6) & 0x3F); *p++ = 0x80 | (cp & 0x3F); }
    return p;
}

/* copy the selection, or the whole visible screen if nothing is selected */
static void copy_to_clipboard(void) {
    int r0 = 0, c0 = 0, r1 = ROWS - 1, c1 = COLS - 1;
    if (sel_active) sel_order(&r0, &c0, &r1, &c1);
    char *buf = malloc((size_t)ROWS * (COLS * 4 * VTERM_MAX_CHARS_PER_CELL + 1) + 1), *p = buf;
    for (int r = r0; r <= r1; r++) {
        char *line_start = p;
        int from = (r == r0) ? c0 : 0, to = (r == r1) ? c1 : COLS - 1;
        for (int c = from; c <= to; c++) {
            VTermScreenCell cell;
            get_view_cell(r, c, &cell);
            if (cell.chars[0] == (uint32_t)-1) continue; /* wide-char continuation */
            if (cell.chars[0] == 0) { *p++ = ' '; continue; }
            for (int i = 0; i < VTERM_MAX_CHARS_PER_CELL && cell.chars[i]; i++)
                p = put_utf8(p, cell.chars[i]);
        }
        while (p > line_start && p[-1] == ' ') p--; /* trim trailing blanks */
        if (r < r1) *p++ = '\n';
    }
    while (p > buf && p[-1] == '\n') p--; /* drop trailing blank lines */
    *p = 0;
    SDL_SetClipboardText(buf);
    free(buf);
}

/* copy everything: all scrollback lines (oldest first) plus the live screen */
static void copy_all_to_clipboard(void) {
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    VTermScreenCell *row = malloc(sizeof *row * COLS);
    int total = sb_count + ROWS;
    for (int i = 0; i < total; i++) {
        const VTermScreenCell *cells;
        if (i < sb_count) {
            cells = sb[(sb_head - sb_count + i + MAX_SCROLLBACK) % MAX_SCROLLBACK];
        } else {
            for (int c = 0; c < COLS; c++) {
                VTermPos p = {i - sb_count, c};
                vterm_screen_get_cell(vts, p, &row[c]);
            }
            cells = row;
        }
        size_t need = (size_t)COLS * 4 * VTERM_MAX_CHARS_PER_CELL + 2;
        if (len + need > cap) {
            while (len + need > cap) cap *= 2;
            buf = realloc(buf, cap);
        }
        char *p = buf + len, *line_start = p;
        for (int c = 0; c < COLS; c++) {
            if (cells[c].chars[0] == (uint32_t)-1) continue; /* wide-char continuation */
            if (cells[c].chars[0] == 0) { *p++ = ' '; continue; }
            for (int k = 0; k < VTERM_MAX_CHARS_PER_CELL && cells[c].chars[k]; k++)
                p = put_utf8(p, cells[c].chars[k]);
        }
        while (p > line_start && p[-1] == ' ') p--; /* trim trailing blanks */
        *p++ = '\n';
        len = p - buf;
    }
    while (len > 0 && buf[len - 1] == '\n') len--; /* drop trailing blank lines */
    buf[len] = 0;
    SDL_SetClipboardText(buf);
    free(buf);
    free(row);
}

static void render(int blink_on) {
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
    SDL_RenderClear(ren);
    for (int r = 0; r < ROWS; r++)
        for (int c = 0; c < COLS; c++) {
            VTermScreenCell cell;
            get_view_cell(r, c, &cell);
            int is_cursor = (sb_offset == 0 && r == cur_pos.row && c == cur_pos.col);
            render_cell(&cell, r, c, is_cursor, blink_on, in_selection(r, c));
        }
    draw_menus();
    SDL_RenderPresent(ren);
}

/* ---------- input ---------- */

static void send_text(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    VTermModifier mod = VTERM_MOD_NONE;
    if (SDL_GetModState() & KMOD_ALT) mod |= VTERM_MOD_ALT;
    while (*p) {
        uint32_t cp;
        int n;
        if (*p < 0x80) { cp = *p; n = 1; }
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; n = 2; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; n = 3; }
        else { cp = *p & 0x07; n = 4; }
        for (int i = 1; i < n && p[i]; i++) cp = (cp << 6) | (p[i] & 0x3F);
        vterm_keyboard_unichar(vt, cp, mod);
        p += n;
    }
}

static void paste_clipboard(void) {
    char *t = SDL_GetClipboardText();
    if (!t) return;
    vterm_keyboard_start_paste(vt);
    for (char *p = t; *p; p++) {
        /* terminals send CR for newlines in pasted text */
        if (*p == '\n') pty_write("\r", 1);
        else pty_write(p, 1);
    }
    vterm_keyboard_end_paste(vt);
    SDL_free(t);
}

static void scroll_view(int delta) {
    sel_active = 0;
    sb_offset += delta;
    if (sb_offset < 0) sb_offset = 0;
    if (sb_offset > sb_count) sb_offset = sb_count;
    dirty = 1;
}

static void handle_key(const SDL_KeyboardEvent *k) {
    SDL_Keymod m = k->keysym.mod;
    VTermModifier mod = VTERM_MOD_NONE;
    if (m & KMOD_SHIFT) mod |= VTERM_MOD_SHIFT;
    if (m & KMOD_ALT) mod |= VTERM_MOD_ALT;
    if (m & KMOD_CTRL) mod |= VTERM_MOD_CTRL;
    SDL_Keycode sym = k->keysym.sym;
    if (menu_open && sym == SDLK_ESCAPE) { close_menus(); return; }

    /* terminal-level shortcuts */
    if ((m & KMOD_CTRL) && (m & KMOD_SHIFT)) {
        if (sym == SDLK_v) { paste_clipboard(); return; }
        if (sym == SDLK_c) { copy_to_clipboard(); return; }
        if (sym == SDLK_a) { copy_all_to_clipboard(); return; }
        if (sym == SDLK_m) { toggle_menubar(); return; }
        if (sym == SDLK_f) { fill_mode = !fill_mode; save_config(); relayout(); return; }
        if (sym == SDLK_q) { SDL_Event q = {.type = SDL_QUIT}; SDL_PushEvent(&q); return; }
    }
    if ((m & KMOD_SHIFT) && sym == SDLK_PAGEUP) { scroll_view(ROWS - 1); return; }
    if ((m & KMOD_SHIFT) && sym == SDLK_PAGEDOWN) { scroll_view(-(ROWS - 1)); return; }

    VTermKey vk = VTERM_KEY_NONE;
    switch (sym) {
    case SDLK_RETURN: case SDLK_KP_ENTER: vk = VTERM_KEY_ENTER; break;
    case SDLK_TAB:       vk = VTERM_KEY_TAB; break;
    case SDLK_BACKSPACE: vk = VTERM_KEY_BACKSPACE; break;
    case SDLK_ESCAPE:    vk = VTERM_KEY_ESCAPE; break;
    case SDLK_UP:        vk = VTERM_KEY_UP; break;
    case SDLK_DOWN:      vk = VTERM_KEY_DOWN; break;
    case SDLK_LEFT:      vk = VTERM_KEY_LEFT; break;
    case SDLK_RIGHT:     vk = VTERM_KEY_RIGHT; break;
    case SDLK_INSERT:    vk = VTERM_KEY_INS; break;
    case SDLK_DELETE:    vk = VTERM_KEY_DEL; break;
    case SDLK_HOME:      vk = VTERM_KEY_HOME; break;
    case SDLK_END:       vk = VTERM_KEY_END; break;
    case SDLK_PAGEUP:    vk = VTERM_KEY_PAGEUP; break;
    case SDLK_PAGEDOWN:  vk = VTERM_KEY_PAGEDOWN; break;
    default:
        if (sym >= SDLK_F1 && sym <= SDLK_F12) vk = VTERM_KEY_FUNCTION(sym - SDLK_F1 + 1);
        break;
    }
    if (vk != VTERM_KEY_NONE) {
        sb_offset = 0;
        sel_active = 0;
        close_menus();
        vterm_keyboard_key(vt, vk, mod);
        return;
    }
    /* Ctrl+key: SDL_TEXTINPUT does not deliver these, so do it here */
    if ((m & KMOD_CTRL) && sym < 0x80) {
        int c = -1;
        if (sym >= 'a' && sym <= 'z') c = sym - 'a' + 1;
        else if (sym == SDLK_SPACE || sym == '2') c = 0;
        else if (sym == '[') c = 27;
        else if (sym == '\\') c = 28;
        else if (sym == ']') c = 29;
        else if (sym == '6' || sym == '^') c = 30;
        else if (sym == '-' || sym == '/' || sym == '_') c = 31;
        if (c >= 0) {
            sb_offset = 0;
            sel_active = 0;
            close_menus();
            if (m & KMOD_ALT) pty_write("\033", 1);
            char ch = (char)c;
            pty_write(&ch, 1);
        }
    }
}

/* ---------- menus ---------- */

typedef enum { ACT_NONE, ACT_COPY, ACT_COPYALL, ACT_PASTE, ACT_FILEMGR, ACT_FILL, ACT_MENUBAR, ACT_QUIT } Action;
typedef struct { const char *label; const char *key; Action act; int *check; } Item;
typedef struct { const char *name; Item *items; int n; } Menu;

#define SEP {NULL, NULL, ACT_NONE, NULL}
#define NITEMS(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* To add a menu entry, add a line here (and an Action + case in do_action). */
static Item file_items[] = {
    {"Open File Manager Here", "", ACT_FILEMGR, NULL},
    SEP,
    {"Quit", "Ctrl+Shift+Q", ACT_QUIT, NULL},
};
static Item edit_items[] = {
    {"Copy", "Ctrl+Shift+C", ACT_COPY, NULL},
    {"Copy All with Scrollback", "Ctrl+Shift+A", ACT_COPYALL, NULL},
    {"Paste", "Ctrl+Shift+V", ACT_PASTE, NULL},
};
static Item view_items[] = {
    {"Fill Window", "Ctrl+Shift+F", ACT_FILL, &fill_mode},
    {"Menu Bar", "Ctrl+Shift+M", ACT_MENUBAR, &menubar_visible},
};
static Item popup_tbl[] = {
    {"Copy", "Ctrl+Shift+C", ACT_COPY, NULL},
    {"Copy All with Scrollback", "Ctrl+Shift+A", ACT_COPYALL, NULL},
    {"Paste", "Ctrl+Shift+V", ACT_PASTE, NULL},
    SEP,
    {"Open File Manager Here", "", ACT_FILEMGR, NULL},
    SEP,
    {"Menu Bar", "Ctrl+Shift+M", ACT_MENUBAR, &menubar_visible},
};
static Menu menus[] = {
    {"File", file_items, NITEMS(file_items)},
    {"Edit", edit_items, NITEMS(edit_items)},
    {"View", view_items, NITEMS(view_items)},
};
#define NMENUS NITEMS(menus)

static Item *menu_items;
static int menu_n, menu_x, menu_y, menu_w, menu_h;

static void close_menus(void) {
    if (menu_open || bar_open >= 0) dirty = 1;
    menu_open = 0;
    bar_open = -1;
    hover_item = -1;
}

static int pad_x(void) { return ui_px * 2 / 3; }
static int item_h(const Item *it) { return it->label ? ui_line + ui_px / 3 : ui_px / 2; }

static void bar_geom(int i, int *x, int *w) {
    int cx = 4;
    for (int j = 0; j < (int)NMENUS; j++) {
        int ww = (int)strlen(menus[j].name) * ui_adv + 2 * pad_x();
        if (j == i) { *x = cx; *w = ww; return; }
        cx += ww;
    }
    *x = *w = 0;
}

static int bar_at(int px) {
    for (int i = 0; i < (int)NMENUS; i++) {
        int x, w;
        bar_geom(i, &x, &w);
        if (px >= x && px < x + w) return i;
    }
    return -1;
}

static void place_menu(int x, int y) {
    int maxl = 0, maxk = 0, h = 4;
    for (int i = 0; i < menu_n; i++) {
        const Item *it = &menu_items[i];
        h += item_h(it);
        if (!it->label) continue;
        int l = (int)strlen(it->label), k = (int)strlen(it->key);
        if (l > maxl) maxl = l;
        if (k > maxk) maxk = k;
    }
    menu_w = 2 * pad_x() + (4 + maxl) * ui_adv + (maxk ? (2 + maxk) * ui_adv : 0);
    menu_h = h;
    if (x + menu_w > win_w) x = win_w - menu_w;
    if (y + menu_h > win_h) y = win_h - menu_h;
    menu_x = x < 0 ? 0 : x;
    menu_y = y < 0 ? 0 : y;
    menu_open = 1;
    hover_item = -1;
    dirty = 1;
}

static void open_bar_menu(int i) {
    int x, w;
    bar_geom(i, &x, &w);
    menu_items = menus[i].items;
    menu_n = menus[i].n;
    bar_open = i;
    place_menu(x, mb_h);
}

static void open_popup(int px, int py) {
    if (!ui_face) return;
    menu_items = popup_tbl;
    menu_n = NITEMS(popup_tbl);
    bar_open = -1;
    place_menu(px, py);
}

/* index of the item under (px,py); -1 outside the menu, -2 on border/separator */
static int item_at(int px, int py) {
    if (!menu_open || px < menu_x || px >= menu_x + menu_w || py < menu_y || py >= menu_y + menu_h)
        return -1;
    int y = menu_y + 2;
    for (int i = 0; i < menu_n; i++) {
        int h = item_h(&menu_items[i]);
        if (py >= y && py < y + h) return menu_items[i].label ? i : -2;
        y += h;
    }
    return -2;
}

static void open_file_manager(void) {
    char path[PATH_MAX], link[64];
    ssize_t n = -1;
    pid_t fg = master_fd >= 0 ? tcgetpgrp(master_fd) : -1;
    if (fg > 0) {
        snprintf(link, sizeof link, "/proc/%d/cwd", (int)fg);
        n = readlink(link, path, sizeof path - 1);
    }
    if (n <= 0 && child_pid > 0) {
        snprintf(link, sizeof link, "/proc/%d/cwd", (int)child_pid);
        n = readlink(link, path, sizeof path - 1);
    }
    if (n <= 0) {
        const char *home = getenv("HOME");
        snprintf(path, sizeof path, "%s", home ? home : "/");
    } else {
        path[n] = 0;
    }
    pid_t p = fork();
    if (p == 0) { /* double fork so the file manager is not our child */
        if (fork() == 0) {
            setsid();
            if (!freopen("/dev/null", "r", stdin)) _exit(127);
            if (!freopen("/dev/null", "w", stdout)) _exit(127);
            if (!freopen("/dev/null", "w", stderr)) _exit(127);
            unsetenv("SDL_VIDEO_X11_WMCLASS");
            unsetenv("SDL_VIDEO_WAYLAND_WMCLASS");
            execlp("xdg-open", "xdg-open", path, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    if (p > 0) waitpid(p, NULL, 0);
}

static void do_action(Action a) {
    switch (a) {
    case ACT_COPY: copy_to_clipboard(); break;
    case ACT_COPYALL: copy_all_to_clipboard(); break;
    case ACT_PASTE: paste_clipboard(); break;
    case ACT_FILEMGR: open_file_manager(); break;
    case ACT_FILL: fill_mode = !fill_mode; save_config(); relayout(); break;
    case ACT_MENUBAR: toggle_menubar(); break;
    case ACT_QUIT: { SDL_Event q = {.type = SDL_QUIT}; SDL_PushEvent(&q); } break;
    default: break;
    }
}

static void draw_menus(void) {
    if (!ui_face) return;
    if (menubar_visible) {
        ui_rect(0, 0, win_w, mb_h, 0x2b, 0x2b, 0x2b);
        ui_rect(0, mb_h - 1, win_w, 1, 0x55, 0x55, 0x55);
        for (int i = 0; i < (int)NMENUS; i++) {
            int x, w;
            bar_geom(i, &x, &w);
            if ((menu_open && bar_open == i) || (!menu_open && hover_bar == i))
                ui_rect(x, 0, w, mb_h - 1, 0x3b, 0x6e, 0xa5);
            ui_text(x + pad_x(), (mb_h - 1 - ui_line) / 2 + ui_asc, menus[i].name, 0xdd, 0xdd, 0xdd);
        }
    }
    if (!menu_open) return;
    ui_rect(menu_x, menu_y, menu_w, menu_h, 0x66, 0x66, 0x66);
    ui_rect(menu_x + 1, menu_y + 1, menu_w - 2, menu_h - 2, 0x2b, 0x2b, 0x2b);
    int y = menu_y + 2;
    for (int i = 0; i < menu_n; i++) {
        const Item *it = &menu_items[i];
        int h = item_h(it);
        if (!it->label) {
            ui_rect(menu_x + 6, y + h / 2, menu_w - 12, 1, 0x55, 0x55, 0x55);
        } else {
            if (i == hover_item) ui_rect(menu_x + 2, y, menu_w - 4, h, 0x3b, 0x6e, 0xa5);
            int base = y + (h - ui_line) / 2 + ui_asc;
            if (it->check) ui_text(menu_x + pad_x(), base, *it->check ? "[x]" : "[ ]", 0xdd, 0xdd, 0xdd);
            ui_text(menu_x + pad_x() + 4 * ui_adv, base, it->label, 0xee, 0xee, 0xee);
            int kl = (int)strlen(it->key);
            if (kl) ui_text(menu_x + menu_w - pad_x() - kl * ui_adv, base, it->key, 0x99, 0x99, 0x99);
        }
        y += h;
    }
}

static void grid_mouse(int px, int py, int down) {
    int col = (int)((px - off_x) / cell_w), row = (int)((py - off_y) / cell_h);
    col = col < 0 ? 0 : col >= COLS ? COLS - 1 : col;
    row = row < 0 ? 0 : row >= ROWS ? ROWS - 1 : row;
    if (down) {
        sel_ar = sel_br = row;
        sel_ac = sel_bc = col;
        sel_active = sel_dragging = 1;
    } else {
        sel_br = row;
        sel_bc = col;
    }
    dirty = 1;
}

static void handle_mouse(const SDL_Event *e) {
    int mx, my, btn = 0;
    if (e->type == SDL_MOUSEMOTION) { mx = e->motion.x; my = e->motion.y; }
    else { mx = e->button.x; my = e->button.y; btn = e->button.button; }
    int ww, wh;
    SDL_GetWindowSize(win, &ww, &wh);
    int px = (int)(mx * (ww ? (double)win_w / ww : 1.0));
    int py = (int)(my * (wh ? (double)win_h / wh : 1.0));
    int in_bar = menubar_visible && ui_face && py < mb_h;

    if (e->type == SDL_MOUSEMOTION) {
        int hb = in_bar ? bar_at(px) : -1;
        if (hb != hover_bar) { hover_bar = hb; dirty = 1; }
        if (menu_open) {
            int hi = item_at(px, py);
            if (hi != hover_item) { hover_item = hi >= 0 ? hi : -1; dirty = 1; }
            if (bar_open >= 0 && hb >= 0 && hb != bar_open) open_bar_menu(hb);
        }
        if (sel_dragging) grid_mouse(px, py, 0);
        return;
    }
    if (e->type == SDL_MOUSEBUTTONUP) {
        if (btn == SDL_BUTTON_LEFT && sel_dragging) {
            sel_dragging = 0;
            if (sel_ar == sel_br && sel_ac == sel_bc) { sel_active = 0; dirty = 1; }
        }
        return;
    }
    /* button down */
    if (menu_open) {
        int it = item_at(px, py);
        if (it >= 0) {
            Action a = menu_items[it].act;
            close_menus();
            do_action(a);
        } else if (it == -1) {
            int bi = in_bar ? bar_at(px) : -1;
            int was = bar_open;
            close_menus();
            if (bi >= 0 && bi != was) open_bar_menu(bi);
        }
        return;
    }
    if (btn == SDL_BUTTON_LEFT && in_bar) {
        int bi = bar_at(px);
        if (bi >= 0) open_bar_menu(bi);
        return;
    }
    if (btn == SDL_BUTTON_RIGHT) { open_popup(px, py); return; }
    if (btn == SDL_BUTTON_LEFT) grid_mouse(px, py, 1);
}

/* ---------- child process ---------- */

static void spawn(char **argv) {
    struct winsize ws = {.ws_row = ROWS, .ws_col = COLS};
    child_pid = forkpty(&master_fd, NULL, NULL, &ws);
    if (child_pid < 0) { perror("forkpty"); exit(1); }
    if (child_pid == 0) {
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        char cols[8], rows[8];
        snprintf(cols, sizeof cols, "%d", COLS);
        snprintf(rows, sizeof rows, "%d", ROWS);
        setenv("COLUMNS", cols, 1);
        setenv("LINES", rows, 1);
        if (argv) execvp(argv[0], argv);
        const char *sh = getenv("SHELL");
        if (!sh) sh = "/bin/sh";
        execlp(sh, sh, (char *)NULL);
        perror("exec");
        _exit(127);
    }
    int fl = fcntl(master_fd, F_GETFL);
    fcntl(master_fd, F_SETFL, fl | O_NONBLOCK);
}

/* ---------- window icon (drawn in code; matches fixterm.svg) ---------- */

static double seg_dist(double px, double py, double ax, double ay, double bx, double by) {
    double dx = bx - ax, dy = by - ay;
    double t = ((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy);
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    double cx = ax + t * dx - px, cy = ay + t * dy - py;
    return sqrt(cx * cx + cy * cy);
}

static void set_window_icon(void) {
    const int N = 64;
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, N, N, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!s) return;
    uint32_t *px = s->pixels;
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            double fx = x + 0.5, fy = y + 0.5;
            double qx = fabs(fx - 32) - 22, qy = fabs(fy - 32) - 22; /* rounded square, r=10 */
            double ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
            if (sqrt(ox * ox + oy * oy) > 10) { px[y * N + x] = 0; continue; }
            uint32_t c = 0xFF000000;
            if (fabs(fx - 32) > 29 || fabs(fy - 32) > 29) c = 0xFF555555;
            if (seg_dist(fx, fy, 14, 17, 32, 32) < 3.2 || seg_dist(fx, fy, 32, 32, 14, 47) < 3.2 ||
                (fx > 37 && fx < 52 && fy > 42 && fy < 48))
                c = 0xFFAAAAAA;
            px[y * N + x] = c;
        }
    SDL_SetWindowIcon(win, s);
    SDL_FreeSurface(s);
}

/* ---------- main ---------- */

static int parse_size(const char *str) {
    int c, r;
    if (sscanf(str, "%d%*[xX]%d", &c, &r) != 2 || c < 20 || c > 400 || r < 5 || r > 200) return 0;
    COLS = c;
    ROWS = r;
    return 1;
}

static void usage(const char *me) {
    fprintf(stderr,
            "usage: %s [--size=COLSxROWS] [-f font] [-m letterbox|fill] [-e command [args...]]\n"
            "  --size  grid size (default 80x25; columns 20-400, rows 5-200)\n"
            "  -f  font family name (e.g. \"Hack\") or path to a .ttf file\n"
            "  -m  scaling mode for this run (otherwise the saved View setting is used)\n"
            "  -e  run command instead of $SHELL (must be last)\n",
            me);
}

int main(int argc, char **argv) {
    const char *user_font = NULL;
    char **cmd = NULL;
    load_config(); /* saved View settings; command-line options below override them */
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--size=", 7) || (!strcmp(argv[i], "--size") && i + 1 < argc)) {
            const char *v = argv[i][6] == '=' ? argv[i] + 7 : argv[++i];
            if (!parse_size(v)) { fprintf(stderr, "bad --size '%s' (expected e.g. 80x25)\n", v); return 2; }
            continue;
        }
        if (!strcmp(argv[i], "-f") && i + 1 < argc) user_font = argv[++i];
        else if (!strcmp(argv[i], "-m") && i + 1 < argc) fill_mode = !strcmp(argv[++i], "fill");
        else if (!strcmp(argv[i], "-e") && i + 1 < argc) { cmd = &argv[i + 1]; break; }
        else { usage(argv[0]); return 2; }
    }

    /* fonts: user's choice first, then the fallback chain */
    if (FT_Init_FreeType(&ft)) { fprintf(stderr, "FreeType init failed\n"); return 1; }
    if (user_font) add_font(user_font);
    static const char *chain[] = {"Hack", "DejaVu Sans Mono", "Liberation Mono",
                                  "Noto Sans Symbols2", "Noto Sans Symbols",
                                  "Symbols Nerd Font Mono", NULL};
    for (int i = 0; chain[i]; i++) add_font(chain[i]);
    if (nfonts == 0) {
        fprintf(stderr, "no usable fonts found (try: apt install fonts-hack fonts-dejavu-core)\n");
        return 1;
    }
    measure_primary();
    if (primary_path && FT_New_Face(ft, primary_path, 0, &ui_face) != 0) ui_face = NULL;

    setenv("SDL_VIDEO_X11_WMCLASS", "fixterm", 1);     /* taskbar/menu matching */
    setenv("SDL_VIDEO_WAYLAND_WMCLASS", "fixterm", 1);
    if (SDL_Init(SDL_INIT_VIDEO) != 0) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    int iw = COLS * 12, ih = ROWS * 24 + 30; /* roughly 12x24 px per cell plus the menu bar */
    SDL_Rect ub;
    if (SDL_GetDisplayUsableBounds(0, &ub) == 0) {
        if (iw > ub.w * 9 / 10) iw = ub.w * 9 / 10;
        if (ih > ub.h * 9 / 10) ih = ub.h * 9 / 10;
    }
    win = SDL_CreateWindow("fixterm", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                           iw, ih, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!win) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
    set_window_icon();
    ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!ren) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
    SDL_StartTextInput();

    /* terminal emulation */
    vt = vterm_new(ROWS, COLS);
    vterm_set_utf8(vt, 1);
    vterm_output_set_callback(vt, vt_output, NULL);
    vts = vterm_obtain_screen(vt);
    vterm_screen_enable_altscreen(vts, 1);
    vterm_screen_set_callbacks(vts, &screen_cbs, NULL);
    setup_palette();
    vterm_screen_reset(vts, 1);

    signal(SIGPIPE, SIG_IGN);
    spawn(cmd);
    relayout();

    int running = 1;
    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_QUIT: running = 0; break;
            case SDL_KEYDOWN: handle_key(&e.key); break;
            case SDL_TEXTINPUT:
                if (!(SDL_GetModState() & KMOD_CTRL)) { sb_offset = 0; sel_active = 0; close_menus(); send_text(e.text.text); }
                break;
            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP:
            case SDL_MOUSEMOTION: handle_mouse(&e); break;
            case SDL_MOUSEWHEEL: scroll_view(e.wheel.y * 3); break;
            case SDL_WINDOWEVENT:
                if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                    e.window.event == SDL_WINDOWEVENT_EXPOSED) relayout();
                else if (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) { has_focus = 1; dirty = 1; }
                else if (e.window.event == SDL_WINDOWEVENT_FOCUS_LOST) { has_focus = 0; dirty = 1; }
                break;
            }
        }

        struct pollfd p = {master_fd, POLLIN, 0};
        if (poll(&p, 1, 8) > 0) {
            if (p.revents & POLLIN) {
                char buf[65536];
                ssize_t n;
                while ((n = read(master_fd, buf, sizeof buf)) > 0) vterm_input_write(vt, buf, n);
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) running = 0;
            } else if (p.revents & (POLLHUP | POLLERR)) {
                running = 0;
            }
        }

        static Uint32 last_phase = 0;
        Uint32 phase = (SDL_GetTicks() / 500) & 1;
        if (phase != last_phase) { last_phase = phase; dirty = 1; }
        if (dirty) {
            dirty = 0;
            render(!phase);
        }
    }

    if (child_pid > 0) { kill(child_pid, SIGHUP); waitpid(child_pid, NULL, WNOHANG); }
    cache_flush();
    vterm_free(vt);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
