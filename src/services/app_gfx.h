/**
 * Drawing for scripted apps (API 0.2): a RGB565 canvas in PSRAM, the list of
 * areas that changed, and the `gfx` table the script sees.
 *
 * Runs on the app task. It touches only the canvas, the script's own memory and
 * constant fonts: no LVGL calls that keep state, no SPI, no files.
 */
#ifndef LZ_APP_GFX_H
#define LZ_APP_GFX_H

#include "lvgl.h"
#include <stdbool.h>
#include <stdint.h>

struct lua_State;

#define LZ_APP_W 320
#define LZ_APP_H 216              /* the OS keeps the top 24 rows for its own bar */
#define LZ_APP_DIRTY_MAX 8

typedef struct {
    lv_color_t *px;               /* LZ_APP_W * LZ_APP_H */
    lv_area_t   clip;
    lv_area_t   dirty[LZ_APP_DIRTY_MAX];
    int         dirty_n;
} lz_gfx_t;

void lz_gfx_init(lz_gfx_t *g, lv_color_t *px);
void lz_gfx_fill(lz_gfx_t *g, int x, int y, int w, int h, lv_color_t c);

/* pushes the `gfx` table on the Lua stack */
void lz_gfx_open(struct lua_State *L, lz_gfx_t *g);
/* decode an uncompressed BMP (24 or 32 bit) into a sprite: pushes it, or raises an error */
void lz_gfx_push_bmp(struct lua_State *L, const uint8_t *data, size_t n, const char *name);

#endif
