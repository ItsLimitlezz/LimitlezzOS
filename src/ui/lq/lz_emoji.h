/**
 * Emoji in every text of the UI: a font of small colour pictures behind the Inter
 * fonts (their `.fallback`), and the picker's larger ones.
 *
 * One character, one picture. What only changes the emoji before it (skin tones,
 * "show as emoji", the joiner, male and female) takes no room and is not drawn, so
 * a family is its people side by side, and a flag is its two letters.
 */
#ifndef LZ_EMOJI_H
#define LZ_EMOJI_H

#include "lvgl.h"

#define LZ_EMOJI_SIZE        13      /* fits the 13 px lines of the smallest text */
#define LZ_EMOJI_PICK_SIZE   20
#define LZ_EMOJI_N           1408
#define LZ_EMOJI_PICK_N      40
#define LZ_EMOJI_PICK_COLS   10
#define LZ_EMOJI_BYTES(size) (30 + (16 + (size) * (size) + 1) / 2)

extern const uint16_t lz_emoji_key[LZ_EMOJI_N];
extern const uint8_t  lz_emoji_px[LZ_EMOJI_N][LZ_EMOJI_BYTES(LZ_EMOJI_SIZE)];
extern const uint32_t lz_emoji_pick[LZ_EMOJI_PICK_N];
extern const uint8_t  lz_emoji_pick_px[LZ_EMOJI_PICK_N][LZ_EMOJI_BYTES(LZ_EMOJI_PICK_SIZE)];

extern const lv_font_t lz_emoji_font;
extern const lv_font_t lz_emoji_pick_font;   /* only the picker's emoji */

int  lz_emoji_find(uint32_t cp);             /* index of its picture, -1 = none */
bool lz_emoji_silent(uint32_t cp);           /* only changes the emoji before it */
/* the i-th of the picker as UTF-8, with "show as emoji" where phones need it; its length */
int  lz_emoji_pick_text(int i, char out[8]);
/* takes the last thing seen off a text: a letter, or an emoji with all that belongs to it */
void lz_text_pop(char *s);

#endif
