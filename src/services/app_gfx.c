#include "app_gfx.h"
#include "lua.h"
#include "lauxlib.h"
#include <math.h>
#include <string.h>

#define SPRITE_MT  "lz.sprite"
#define KEY_COLOR  0xF81Fu            /* RGB565 of transparent sprite pixels */
#define TEXT_MAX   256

typedef struct { uint16_t w, h; uint16_t px[]; } sprite_t;

/* ---------------- canvas ---------------- */

void lz_gfx_init(lz_gfx_t *g, lv_color_t *px)
{
    memset(g, 0, sizeof *g);
    g->px = px;
    g->clip.x2 = LZ_APP_W - 1;
    g->clip.y2 = LZ_APP_H - 1;
}

static int area_px(const lv_area_t *a) { return (a->x2 - a->x1 + 1) * (a->y2 - a->y1 + 1); }

static lv_area_t area_join(const lv_area_t *a, const lv_area_t *b)
{
    lv_area_t r = { LV_MIN(a->x1, b->x1), LV_MIN(a->y1, b->y1), LV_MAX(a->x2, b->x2), LV_MAX(a->y2, b->y2) };
    return r;
}

/* Remember a changed area. Areas are joined when that sends hardly more pixels
 * than keeping them apart; when the list is full, where it costs least. */
static void mark(lz_gfx_t *g, lv_area_t a)
{
    for(;;) {
        int best = -1, best_cost = INT32_MAX;
        for(int i = 0; i < g->dirty_n; i++) {
            lv_area_t j = area_join(&g->dirty[i], &a);
            int cost = area_px(&j) - area_px(&g->dirty[i]) - area_px(&a);
            if(cost < best_cost) { best_cost = cost; best = i; }
        }
        if(best < 0 || (best_cost > 256 && g->dirty_n < LZ_APP_DIRTY_MAX)) break;
        a = area_join(&g->dirty[best], &a);
        g->dirty[best] = g->dirty[--g->dirty_n];       /* the joined one may now meet others */
    }
    g->dirty[g->dirty_n++] = a;
}

/* clip a box to the clip area; false = nothing left */
static bool clip_box(const lz_gfx_t *g, int x, int y, int w, int h, lv_area_t *out)
{
    int x2 = x + w - 1, y2 = y + h - 1;
    if(x < g->clip.x1) x = g->clip.x1;
    if(y < g->clip.y1) y = g->clip.y1;
    if(x2 > g->clip.x2) x2 = g->clip.x2;
    if(y2 > g->clip.y2) y2 = g->clip.y2;
    if(x > x2 || y > y2) return false;
    out->x1 = x; out->y1 = y; out->x2 = x2; out->y2 = y2;
    return true;
}

static void put_box(lz_gfx_t *g, int x, int y, int w, int h, lv_color_t c)   /* not marked */
{
    lv_area_t a;
    if(!clip_box(g, x, y, w, h, &a)) return;
    int n = a.x2 - a.x1 + 1;
    for(int r = a.y1; r <= a.y2; r++) lv_color_fill(g->px + r * LZ_APP_W + a.x1, c, n);
}

static void mark_box(lz_gfx_t *g, int x, int y, int w, int h)
{
    lv_area_t a;
    if(clip_box(g, x, y, w, h, &a)) mark(g, a);
}

void lz_gfx_fill(lz_gfx_t *g, int x, int y, int w, int h, lv_color_t c)
{
    put_box(g, x, y, w, h, c);
    mark_box(g, x, y, w, h);
}

/* filled circle quarters around a box: also used for rounded rectangles */
static void put_round(lz_gfx_t *g, int x, int y, int w, int h, int r, lv_color_t c)
{
    if(r > w / 2) r = w / 2;
    if(r > h / 2) r = h / 2;
    for(int i = 0; i < r; i++) {
        float dy = (float)(r - i) - 0.5f;
        int in = r - (int)(sqrtf((float)(r * r) - dy * dy) + 0.5f);
        put_box(g, x + in, y + i, w - 2 * in, 1, c);
        put_box(g, x + in, y + h - 1 - i, w - 2 * in, 1, c);
    }
    put_box(g, x, y + r, w, h - 2 * r, c);
}

static void put_line(lz_gfx_t *g, int x0, int y0, int x1, int y1, lv_color_t c)
{
    int dx = LV_ABS(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -LV_ABS(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for(;;) {
        if(x0 >= g->clip.x1 && x0 <= g->clip.x2 && y0 >= g->clip.y1 && y0 <= g->clip.y2)
            g->px[y0 * LZ_APP_W + x0] = c;
        if(x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if(e2 >= dy) { err += dy; x0 += sx; }
        if(e2 <= dx) { err += dx; y0 += sy; }
    }
}

/* ---------------- text ----------------
 * The UI's own fonts, through copies without the "last glyph" cache: the UI task
 * uses that cache at the same time. Size 40 is the 20 px font at double size: a
 * real font that big costs 92 KB of flash, and no screen of the OS links one. */
typedef struct { lv_font_t f; lv_font_fmt_txt_dsc_t d; int zoom; } app_font_t;

static void font_for(int size, app_font_t *tmp)
{
    const lv_font_t *f = size <= 10 ? &lv_font_montserrat_10 : size <= 12 ? &lv_font_montserrat_12 :
                         size <= 14 ? &lv_font_montserrat_14 : size <= 16 ? &lv_font_montserrat_16 :
                         &lv_font_montserrat_20;
    tmp->zoom = size > 20 ? 2 : 1;
    tmp->f = *f;
    tmp->d = *(const lv_font_fmt_txt_dsc_t *)f->dsc;
    tmp->d.cache = NULL;
    tmp->f.dsc = &tmp->d;
    tmp->f.fallback = NULL;
}

/* how much of a glyph's pixel is covered, 0-255; 0 outside its box */
static int cover(const uint8_t *bmp, const lv_font_glyph_dsc_t *d, int q, int r)
{
    if(q < 0 || r < 0 || q >= d->box_w || r >= d->box_h) return 0;
    int bpp = d->bpp, bit = (r * d->box_w + q) * bpp, max = (1 << bpp) - 1;
    return ((bmp[bit >> 3] >> (8 - bpp - (bit & 7))) & max) * 255 / max;
}

/* the same for a pixel of the doubled glyph: smoothed, then the edge made crisp again */
static int cover2(const uint8_t *bmp, const lv_font_glyph_dsc_t *d, int q, int r)
{
    int x = q >> 1, y = r >> 1, nx = q & 1 ? x + 1 : x - 1, ny = r & 1 ? y + 1 : y - 1;
    int a = (9 * cover(bmp, d, x, y) + 3 * cover(bmp, d, nx, y) + 3 * cover(bmp, d, x, ny) + cover(bmp, d, nx, ny)) / 16;
    a = (a - 128) * 2 + 128;
    return a < 0 ? 0 : a > 255 ? 255 : a;
}

/* draw (or with draw = false only measure) up to TEXT_MAX bytes; returns the width */
static int text_run(lz_gfx_t *g, int x0, int y0, const char *s, lv_color_t c, const app_font_t *af, bool draw, int *height)
{
    const lv_font_t *f = &af->f;
    int k = af->zoom, line = f->line_height * k;
    int x = x0, y = y0, wide = 0;
    uint32_t i = 0;
    *height = line;
    while(s[i] && i < TEXT_MAX) {
        uint32_t ch = _lv_txt_encoded_next(s, &i);
        if(ch == '\n') { x = x0; y += line; *height += line; continue; }
        uint32_t peek = i, nx = s[i] ? _lv_txt_encoded_next(s, &peek) : 0;
        lv_font_glyph_dsc_t d;
        if(!lv_font_get_glyph_dsc_fmt_txt(f, &d, ch, nx)) continue;      /* not in the font */
        const uint8_t *bmp = draw && d.box_w && d.box_h ? lv_font_get_bitmap_fmt_txt(f, ch) : NULL;
        if(bmp) {
            int gx = x + d.ofs_x * k, gy = y + (f->line_height - f->base_line - d.box_h - d.ofs_y) * k;
            int r0 = LV_MAX(0, g->clip.y1 - gy), r1 = LV_MIN(d.box_h * k - 1, g->clip.y2 - gy);
            int q0 = LV_MAX(0, g->clip.x1 - gx), q1 = LV_MIN(d.box_w * k - 1, g->clip.x2 - gx);
            for(int r = r0; r <= r1; r++) {
                lv_color_t *row = g->px + (gy + r) * LZ_APP_W;
                for(int q = q0; q <= q1; q++) {
                    int a = k == 1 ? cover(bmp, &d, q, r) : cover2(bmp, &d, q, r);
                    if(a == 255) row[gx + q] = c;
                    else if(a) row[gx + q] = lv_color_mix(c, row[gx + q], (uint8_t)a);
                }
            }
        }
        x += d.adv_w * k;
        if(x - x0 > wide) wide = x - x0;
    }
    return wide;
}

/* ---------------- Lua side ---------------- */

static lz_gfx_t *G(lua_State *L) { return (lz_gfx_t *)lua_touserdata(L, lua_upvalueindex(1)); }

/* any number, rounded down and kept in a range where nothing overflows */
static int coord(lua_State *L, int i)
{
    lua_Number v = luaL_checknumber(L, i);
    if(!(v > -4000)) return -4000;
    if(v > 4000) return 4000;
    int n = (int)v;
    return v < n ? n - 1 : n;
}

static lv_color_t color(lua_State *L, int i)
{
    return lv_color_hex((uint32_t)luaL_checkinteger(L, i) & 0xFFFFFFu);
}

/* drawing is work the instruction hook does not see */
static void work(lua_State *L, int w, int h)
{
    if(w > LZ_APP_W) w = LZ_APP_W;
    if(h > LZ_APP_H) h = LZ_APP_H;
    if(w > 0 && h > 0) LZ_TICK(L, 1 + w * h / 32);
}

static int g_clear(lua_State *L)
{
    lv_color_t c = lua_isnoneornil(L, 1) ? lv_color_black() : color(L, 1);
    work(L, LZ_APP_W, LZ_APP_H);
    lz_gfx_fill(G(L), 0, 0, LZ_APP_W, LZ_APP_H, c);
    return 0;
}

static int g_rect(lua_State *L)
{
    int x = coord(L, 1), y = coord(L, 2), w = coord(L, 3), h = coord(L, 4);
    lv_color_t c = color(L, 5);
    work(L, w, h);
    if(w > 0 && h > 0) lz_gfx_fill(G(L), x, y, w, h, c);
    return 0;
}

static int g_frame(lua_State *L)
{
    lz_gfx_t *g = G(L);
    int x = coord(L, 1), y = coord(L, 2), w = coord(L, 3), h = coord(L, 4);
    lv_color_t c = color(L, 5);
    work(L, w, 2);
    if(w <= 0 || h <= 0) return 0;
    lz_gfx_fill(g, x, y, w, 1, c);
    lz_gfx_fill(g, x, y + h - 1, w, 1, c);
    lz_gfx_fill(g, x, y, 1, h, c);
    lz_gfx_fill(g, x + w - 1, y, 1, h, c);
    return 0;
}

static int g_round(lua_State *L)
{
    int x = coord(L, 1), y = coord(L, 2), w = coord(L, 3), h = coord(L, 4), r = coord(L, 5);
    lv_color_t c = color(L, 6);
    work(L, w, h);
    if(w <= 0 || h <= 0) return 0;
    put_round(G(L), x, y, w, h, r < 0 ? 0 : r, c);
    mark_box(G(L), x, y, w, h);
    return 0;
}

static int g_circle(lua_State *L)
{
    int x = coord(L, 1), y = coord(L, 2), r = coord(L, 3);
    lv_color_t c = color(L, 4);
    if(r < 1) return 0;
    if(r > 400) r = 400;
    work(L, 2 * r, 2 * r);
    put_round(G(L), x - r, y - r, 2 * r + 1, 2 * r + 1, r, c);
    mark_box(G(L), x - r, y - r, 2 * r + 1, 2 * r + 1);
    return 0;
}

static int g_line(lua_State *L)
{
    lz_gfx_t *g = G(L);
    int x0 = coord(L, 1), y0 = coord(L, 2), x1 = coord(L, 3), y1 = coord(L, 4);
    lv_color_t c = color(L, 5);
    LZ_TICK(L, 32 + LV_ABS(x1 - x0) / 8 + LV_ABS(y1 - y0) / 8);
    put_line(g, x0, y0, x1, y1, c);
    mark_box(g, LV_MIN(x0, x1), LV_MIN(y0, y1), LV_ABS(x1 - x0) + 1, LV_ABS(y1 - y0) + 1);
    return 0;
}

static int g_text(lua_State *L)
{
    lz_gfx_t *g = G(L);
    int x = coord(L, 1), y = coord(L, 2), h;
    const char *s = luaL_checkstring(L, 3);
    lv_color_t c = color(L, 4);
    app_font_t tmp;
    font_for(lua_isnoneornil(L, 5) ? 14 : coord(L, 5), &tmp);
    LZ_TICK(L, 256 * tmp.zoom);
    int w = text_run(g, x, y, s, c, &tmp, true, &h);
    /* glyphs may reach a pixel or two past their advance width */
    if(w) mark_box(g, x - 2, y, w + 4, h);
    lua_pushinteger(L, w);
    return 1;
}

static int g_text_width(lua_State *L)
{
    int h;
    const char *s = luaL_checkstring(L, 1);
    app_font_t tmp;
    font_for(lua_isnoneornil(L, 2) ? 14 : coord(L, 2), &tmp);
    LZ_TICK(L, 64);
    lua_pushinteger(L, text_run(NULL, 0, 0, s, lv_color_black(), &tmp, false, &h));
    lua_pushinteger(L, h);
    return 2;
}

static int g_clip(lua_State *L)
{
    lz_gfx_t *g = G(L);
    g->clip.x1 = g->clip.y1 = 0;
    g->clip.x2 = LZ_APP_W - 1;
    g->clip.y2 = LZ_APP_H - 1;
    if(lua_isnoneornil(L, 1)) return 0;
    lv_area_t a;
    if(!clip_box(g, coord(L, 1), coord(L, 2), coord(L, 3), coord(L, 4), &a)) {
        a.x1 = a.y1 = 1; a.x2 = a.y2 = 0;                 /* empty: draw nothing */
    }
    g->clip = a;
    return 0;
}

static int g_rgb(lua_State *L)
{
    uint32_t v = 0;
    for(int i = 1; i <= 3; i++) {
        int c = coord(L, i);
        v = (v << 8) | (uint32_t)(c < 0 ? 0 : c > 255 ? 255 : c);
    }
    lua_pushinteger(L, (lua_Integer)v);
    return 1;
}

static uint16_t solid(lv_color_t c) { return c.full == KEY_COLOR ? KEY_COLOR - 1 : c.full; }

static sprite_t *sprite_new(lua_State *L, int w, int h)
{
    sprite_t *s = lua_newuserdatauv(L, sizeof *s + (size_t)w * h * sizeof s->px[0], 0);
    s->w = (uint16_t)w;
    s->h = (uint16_t)h;
    luaL_setmetatable(L, SPRITE_MT);
    return s;
}

/* gfx.sprite({"..##..", ...}, {["#"] = 0xFFFFFF}): characters without a color are see-through */
static int g_sprite(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TTABLE);
    lua_settop(L, 2);
    int h = (int)lua_rawlen(L, 1);
    luaL_argcheck(L, h >= 1 && h <= LZ_APP_H, 1, "needs 1 to 216 rows");
    uint16_t pal[256];
    for(int i = 0; i < 256; i++) pal[i] = KEY_COLOR;
    lua_pushnil(L);
    while(lua_next(L, 2)) {
        size_t n = 0;
        const char *k = lua_type(L, -2) == LUA_TSTRING ? lua_tolstring(L, -2, &n) : NULL;
        luaL_argcheck(L, k && n == 1 && lua_isinteger(L, -1), 2, "needs entries like [\"#\"] = 0xFFFFFF");
        pal[(uint8_t)k[0]] = solid(lv_color_hex((uint32_t)lua_tointeger(L, -1) & 0xFFFFFFu));
        lua_pop(L, 1);
    }
    lua_rawgeti(L, 1, 1);
    size_t w = 0;
    luaL_argcheck(L, lua_type(L, -1) == LUA_TSTRING, 1, "rows must be strings");
    lua_tolstring(L, -1, &w);
    lua_pop(L, 1);
    luaL_argcheck(L, w >= 1 && w <= LZ_APP_W, 1, "rows need 1 to 320 characters");
    LZ_TICK(L, 1 + w * h / 16);
    sprite_t *s = sprite_new(L, (int)w, h);
    for(int y = 0; y < h; y++) {
        size_t n = 0;
        lua_rawgeti(L, 1, y + 1);
        const char *r = lua_type(L, -1) == LUA_TSTRING ? lua_tolstring(L, -1, &n) : NULL;
        if(!r || n != w) return luaL_error(L, "sprite row %d has %d characters, the first has %d", y + 1, (int)n, (int)w);
        for(size_t x = 0; x < w; x++) s->px[y * w + x] = pal[(uint8_t)r[x]];
        lua_pop(L, 1);
    }
    return 1;
}

static uint32_t rd32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

void lz_gfx_push_bmp(lua_State *L, const uint8_t *b, size_t n, const char *name)
{
    if(n < 54 || b[0] != 'B' || b[1] != 'M') luaL_error(L, "%s is not a BMP image", name);
    uint32_t off = rd32(b + 10), comp = rd32(b + 30);
    int32_t w = (int32_t)rd32(b + 18), h = (int32_t)rd32(b + 22);
    int bpp = b[28] | b[29] << 8;
    bool down = h < 0;
    if(h < 0 && h > -100000) h = -h;
    if((bpp != 24 && bpp != 32) || (comp != 0 && comp != 3)) luaL_error(L, "%s: save it as an uncompressed 24-bit BMP", name);
    if(w < 1 || h < 1 || w > LZ_APP_W || h > LZ_APP_H) luaL_error(L, "%s: at most 320 x 216 pixels", name);
    size_t stride = ((size_t)w * bpp / 8 + 3) & ~(size_t)3;
    if(off > n || stride * h > n - off) luaL_error(L, "%s is cut short", name);
    sprite_t *s = sprite_new(L, w, h);
    for(int y = 0; y < h; y++) {
        const uint8_t *r = b + off + stride * (down ? y : h - 1 - y);
        for(int x = 0; x < w; x++, r += bpp / 8)          /* pure magenta is see-through */
            s->px[y * w + x] = r[2] == 255 && r[1] == 0 && r[0] == 255 ? KEY_COLOR
                               : solid(lv_color_make(r[2], r[1], r[0]));
    }
}

/* gfx.draw(sprite, x, y [, scale]) */
static int g_draw(lua_State *L)
{
    lz_gfx_t *g = G(L);
    const sprite_t *s = luaL_checkudata(L, 1, SPRITE_MT);
    int x0 = coord(L, 2), y0 = coord(L, 3);
    int k = lua_isnoneornil(L, 4) ? 1 : coord(L, 4);
    luaL_argcheck(L, k >= 1 && k <= 16, 4, "scale must be 1 to 16");
    lv_area_t a;
    if(!clip_box(g, x0, y0, s->w * k, s->h * k, &a)) return 0;
    work(L, a.x2 - a.x1 + 1, a.y2 - a.y1 + 1);
    for(int y = a.y1; y <= a.y2; y++) {
        const uint16_t *src = s->px + (y - y0) / k * s->w;
        lv_color_t *d = g->px + y * LZ_APP_W;
        if(k == 1) {
            for(int x = a.x1; x <= a.x2; x++) if(src[x - x0] != KEY_COLOR) d[x].full = src[x - x0];
        } else {
            for(int x = a.x1; x <= a.x2; x++) if(src[(x - x0) / k] != KEY_COLOR) d[x].full = src[(x - x0) / k];
        }
    }
    mark(g, a);
    return 0;
}

static int sprite_size(lua_State *L)
{
    const sprite_t *s = luaL_checkudata(L, 1, SPRITE_MT);
    lua_pushinteger(L, s->w);
    lua_pushinteger(L, s->h);
    return 2;
}

void lz_gfx_open(lua_State *L, lz_gfx_t *g)
{
    static const luaL_Reg fns[] = {
        { "clear", g_clear }, { "rect", g_rect }, { "frame", g_frame }, { "round", g_round },
        { "circle", g_circle }, { "line", g_line }, { "text", g_text }, { "text_width", g_text_width },
        { "clip", g_clip }, { "rgb", g_rgb }, { "sprite", g_sprite }, { "draw", g_draw }, { NULL, NULL }
    };
    luaL_newmetatable(L, SPRITE_MT);
    lua_createtable(L, 0, 1);
    lua_pushcfunction(L, sprite_size);
    lua_setfield(L, -2, "size");
    lua_setfield(L, -2, "__index");
    lua_pushboolean(L, 0);
    lua_setfield(L, -2, "__metatable");           /* getmetatable(sprite) shows nothing */
    lua_pop(L, 1);

    lua_newtable(L);
    lua_pushlightuserdata(L, g);
    luaL_setfuncs(L, fns, 1);
    lua_pushinteger(L, LZ_APP_W); lua_setfield(L, -2, "W");
    lua_pushinteger(L, LZ_APP_H); lua_setfield(L, -2, "H");
}
