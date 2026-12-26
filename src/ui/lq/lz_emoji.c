#include "lz_emoji.h"
#include <string.h>

#define SHOW_AS_EMOJI 0xFE0Fu
#define JOINER        0x200Du

int lz_emoji_find(uint32_t cp)
{
    if(cp < 0x2000 || (cp >= 0x10000 && cp < 0x1F000) || cp >= 0x20000) return -1;
    const uint32_t key = cp < 0x10000 ? cp : cp - 0x1F000;
    int lo = 0, hi = LZ_EMOJI_N - 1;
    while(lo <= hi) {
        const int mid = (lo + hi) / 2;
        if(lz_emoji_key[mid] == key) return (cp < 0x10000) == (key >= 0x2000) ? mid : -1;
        if(lz_emoji_key[mid] < key) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

static bool skin(uint32_t cp) { return cp >= 0x1F3FB && cp <= 0x1F3FF; }
bool lz_emoji_silent(uint32_t cp)
{
    return cp == JOINER || (cp >= 0xFE00 && cp <= SHOW_AS_EMOJI) || skin(cp) || cp == 0x20E3
        || cp == 0x2640 || cp == 0x2642 || (cp >= 0xE0020 && cp <= 0xE007F);
}

/* ---------------- the fonts ---------------- */

/* Colour and alpha for LVGL. One picture each: it is drawn before the next is asked for. */
static const uint8_t *unpack(lv_img_dsc_t *img, uint8_t *out, const uint8_t *px, int size)
{
    const uint8_t *half = px + 30;
    for(int i = 0; i < size * size; i++) {
        const int k = i + 16, c = k & 1 ? half[k >> 1] & 15 : half[k >> 1] >> 4;
        const uint8_t a = c & 1 ? half[c >> 1] & 15 : half[c >> 1] >> 4;
        lv_color_t col = { .full = 0 };
        if(c) col.full = (uint16_t)(px[2 * c - 2] | px[2 * c - 1] << 8);
        memcpy(out + 2 * i, &col, 2);
        out[2 * size * size + i] = (uint8_t)(c ? a * 17 : 0);
    }
    img->header.cf = LV_IMG_CF_RGB565A8;
    img->header.w = img->header.h = (uint32_t)size & 0x7FF;
    img->data_size = (uint32_t)(3 * size * size);
    img->data = out;
    return (const uint8_t *)img;
}

static bool glyph(const lv_font_t *f, lv_font_glyph_dsc_t *g, int size, bool there, bool silent)
{
    if(!there && !silent) return false;
    memset(g, 0, sizeof *g);
    g->resolved_font = f;
    if(silent) { g->bpp = 1; return true; }
    g->adv_w = (uint16_t)(size + 1);
    g->box_w = g->box_h = (uint16_t)size;
    g->bpp = LV_IMGFONT_BPP;
    return true;
}

static bool small_dsc(const lv_font_t *f, lv_font_glyph_dsc_t *g, uint32_t cp, uint32_t next)
{
    (void)next;
    const bool silent = lz_emoji_silent(cp);
    if(!glyph(f, g, LZ_EMOJI_SIZE, !silent && lz_emoji_find(cp) >= 0, silent)) return false;
    g->ofs_y = (int16_t)-f->base_line;
    return true;
}
static const uint8_t *small_px(const lv_font_t *f, uint32_t cp)
{
    (void)f;
    static lv_img_dsc_t img;
    static uint8_t out[3 * LZ_EMOJI_SIZE * LZ_EMOJI_SIZE] __attribute__((aligned(4)));
    const int i = lz_emoji_find(cp);
    return i < 0 ? NULL : unpack(&img, out, lz_emoji_px[i], LZ_EMOJI_SIZE);
}

static int pick_find(uint32_t cp)
{
    for(int i = 0; i < LZ_EMOJI_PICK_N; i++) if(lz_emoji_pick[i] == cp) return i;
    return -1;
}
static bool pick_dsc(const lv_font_t *f, lv_font_glyph_dsc_t *g, uint32_t cp, uint32_t next)
{
    (void)next;
    return glyph(f, g, LZ_EMOJI_PICK_SIZE, pick_find(cp) >= 0, lz_emoji_silent(cp));
}
static const uint8_t *pick_px(const lv_font_t *f, uint32_t cp)
{
    (void)f;
    static lv_img_dsc_t img;
    static uint8_t out[3 * LZ_EMOJI_PICK_SIZE * LZ_EMOJI_PICK_SIZE] __attribute__((aligned(4)));
    const int i = pick_find(cp);
    return i < 0 ? NULL : unpack(&img, out, lz_emoji_pick_px[i], LZ_EMOJI_PICK_SIZE);
}

/* base_line 3 is that of the small Inter fonts: the picture fills the line */
const lv_font_t lz_emoji_font = {
    .get_glyph_dsc = small_dsc, .get_glyph_bitmap = small_px,
    .line_height = LZ_EMOJI_SIZE, .base_line = 3, .subpx = LV_FONT_SUBPX_NONE,
};
const lv_font_t lz_emoji_pick_font = {
    .get_glyph_dsc = pick_dsc, .get_glyph_bitmap = pick_px,
    .line_height = LZ_EMOJI_PICK_SIZE, .base_line = 0, .subpx = LV_FONT_SUBPX_NONE,
};

/* LVGL's own font for the Terminal, 9 px lines: the edges of a picture are cut off there */
static const lv_font_t mono_emoji = {
    .get_glyph_dsc = small_dsc, .get_glyph_bitmap = small_px,
    .line_height = LZ_EMOJI_SIZE, .base_line = 2, .subpx = LV_FONT_SUBPX_NONE,
};
const lv_font_t *lz_mono_font(void)
{
    static lv_font_t f;
    if(!f.fallback) { f = lv_font_unscii_8; f.fallback = &mono_emoji; }
    return &f;
}

/* ---------------- text ---------------- */

static int put(char *out, uint32_t cp)
{
    if(cp < 0x10000) {
        out[0] = (char)(0xE0 | cp >> 12); out[1] = (char)(0x80 | (cp >> 6 & 63)); out[2] = (char)(0x80 | (cp & 63));
        return 3;
    }
    out[0] = (char)(0xF0 | cp >> 18); out[1] = (char)(0x80 | (cp >> 12 & 63));
    out[2] = (char)(0x80 | (cp >> 6 & 63)); out[3] = (char)(0x80 | (cp & 63));
    return 4;
}

int lz_emoji_pick_text(int i, char out[8])
{
    const uint32_t cp = lz_emoji_pick[i];
    int n = put(out, cp);
    if(cp == 0x2764 || cp == 0x26A0 || cp == 0x26F0 || cp == 0x1F3D5) n += put(out + n, SHOW_AS_EMOJI);
    out[n] = 0;
    return n;
}

/* the last character of s[0..n) and where it begins */
static uint32_t last(const char *s, size_t n, size_t *at)
{
    size_t i = n - 1;
    while(i && n - i < 4 && ((uint8_t)s[i] & 0xC0) == 0x80) i--;
    *at = i;
    uint32_t cp = (uint8_t)s[i], len = (uint32_t)(n - i);
    if(len > 1) cp &= 0x7Fu >> len;
    for(uint32_t k = 1; k < len; k++) cp = cp << 6 | ((uint8_t)s[i + k] & 63);
    return cp;
}
static bool flag_letter(uint32_t cp) { return cp >= 0x1F1E6 && cp <= 0x1F1FF; }

void lz_text_pop(char *s)
{
    size_t n = strlen(s), at;
    while(n) {
        const uint32_t cp = last(s, n, &at);
        n = at;
        if(lz_emoji_silent(cp)) continue;             /* belongs to the one before */
        if(n && last(s, n, &at) == JOINER) continue;  /* and so does what is joined to it */
        if(flag_letter(cp)) {                         /* two letters are one flag */
            int before = 0;
            for(size_t k = n; k && flag_letter(last(s, k, &at)); k = at) before++;
            if(before & 1) { last(s, n, &at); n = at; }
        }
        break;
    }
    s[n] = 0;
}
