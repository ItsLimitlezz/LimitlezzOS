/* Emoji: the lookup, the pictures, and taking the last one off a text. */
#include "../src/ui/lq/lq.h"
#include "../src/ui/lq/lz_emoji.h"
#include <stdio.h>
#include <string.h>

int emoji_selftest(void)
{
    int fails = 0;
    #define CHECK(cond, msg) do { const bool ok_ = (cond); printf("%s: emoji: %s\n", ok_ ? "ok  " : "FAIL", msg); fails += !ok_; } while(0)

    bool sorted = true, all = true, shown = true;
    for(int i = 0; i < LZ_EMOJI_N; i++) {
        const uint32_t cp = lz_emoji_key[i] >= 0x2000 ? lz_emoji_key[i] : lz_emoji_key[i] + 0x1F000u;
        if(i && lz_emoji_key[i] <= lz_emoji_key[i - 1]) sorted = false;
        if(lz_emoji_find(cp) != i) all = false;
        if(lz_emoji_silent(cp)) continue;
        lv_font_glyph_dsc_t g;
        if(!lv_font_get_glyph_dsc(LQ_F_BODY, &g, cp, 0) || g.is_placeholder) { shown = false; continue; }
        if(g.resolved_font != &lz_emoji_font) continue;        /* an arrow Inter has itself */
        const lv_img_dsc_t *img = (const lv_img_dsc_t *)lv_font_get_glyph_bitmap(g.resolved_font, cp);
        int seen = 0;
        for(int k = 0; k < LZ_EMOJI_SIZE * LZ_EMOJI_SIZE; k++) seen += img->data[2 * LZ_EMOJI_SIZE * LZ_EMOJI_SIZE + k] > 128;
        if(seen < 8) { shown = false; printf("      U+%X shows %d pixels\n", (unsigned)cp, seen); }
    }
    CHECK(sorted && all, "every one is found");
    CHECK(shown, "every one has a picture in message text");
    CHECK(lz_emoji_find('a') < 0 && lz_emoji_find(0x4E2D) < 0 && lz_emoji_find(0x1F600 - 0x1F000) < 0 &&
          lz_emoji_find(0x21000) < 0 && lz_emoji_find(0x10FFFF) < 0, "nothing else is");

    bool pick = true;
    for(int i = 0; i < LZ_EMOJI_PICK_N; i++) {
        char t[8] = "";
        uint32_t at = 0;
        const int n = lz_emoji_pick_text(i, t);
        if(_lv_txt_encoded_next(t, &at) != lz_emoji_pick[i] || (int)strlen(t) != n || lz_emoji_find(lz_emoji_pick[i]) < 0) pick = false;
        lz_text_pop(t);
        if(t[0]) pick = false;
    }
    CHECK(pick, "the picker's can all be typed, shown and deleted");

    lv_point_t a, b;
    lv_txt_get_size(&a, "\U0001F44D", LQ_F_BODY, 0, 0, LV_COORD_MAX, 0);
    lv_txt_get_size(&b, "\U0001F44D\U0001F3FD\uFE0F", LQ_F_BODY, 0, 0, LV_COORD_MAX, 0);
    CHECK(a.x == LZ_EMOJI_SIZE + 1 && a.x == b.x, "a skin tone takes no room");

    static const char *const POP[][2] = {
        { "", "" }, { "a", "" }, { "hi", "h" }, { "h\u00E9", "h" },
        { "a\U0001F44D", "a" }, { "a\U0001F44D\U0001F3FD", "a" }, { "a\u2764\uFE0F", "a" },
        { "a\U0001F937\u200D\u2642\uFE0F", "a" }, { "a\U0001F468\u200D\U0001F469\u200D\U0001F467", "a" },
        { "\U0001F1EB\U0001F1EE", "" }, { "\U0001F1EB\U0001F1EE\U0001F1F8\U0001F1EA", "\U0001F1EB\U0001F1EE" },
        { "\U0001F1EB\U0001F1EE\U0001F1F8", "\U0001F1EB\U0001F1EE" }, { "\uFE0F", "" }, { "\x9F\x98", "" },
    };
    bool pop = true;
    for(unsigned i = 0; i < sizeof POP / sizeof *POP; i++) {
        char s[64];
        snprintf(s, sizeof s, "%s", POP[i][0]);
        for(int k = 0; k < (i == 13 ? 2 : 1); k++) lz_text_pop(s);
        if(strcmp(s, POP[i][1])) { pop = false; printf("      case %u leaves %d bytes\n", i, (int)strlen(s)); }
    }
    CHECK(pop, "backspace takes one letter or one whole emoji");
    #undef CHECK
    return fails;
}
