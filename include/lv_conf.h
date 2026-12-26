/**
 * LimitlezzOS lv_conf.h — LVGL 8.3, stripped per master spec §4.4:
 * no theme system, no image decoders, no unused widgets, baked fonts only.
 * Anything not defined here falls back to lv_conf_internal.h defaults.
 */
#if 1 /* Set it to "1" to enable content */

#ifndef LV_CONF_H
#define LV_CONF_H

#define LV_COLOR_DEPTH 16
#define LV_COLOR_16_SWAP 0

#define LV_MEM_CUSTOM 0
#define LV_MEM_SIZE (96U * 1024U)
#ifdef LZ_TARGET_TDECK
/* The widget pool lives in PSRAM: small structs that the data cache serves well.
 * That frees 96 KB of internal RAM, part of which holds the render bands
 * (main_tdeck.cpp), where every pixel is written several times per frame. */
#define LV_MEM_POOL_INCLUDE "esp_heap_caps.h"
#define LV_MEM_POOL_ALLOC(size) heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
/* LV_ATTRIBUTE_FAST_MEM stays empty: what runs from internal RAM is chosen by
 * function in scripts/hot_functions.txt. LVGL's own choice was 14 KB, two thirds
 * of it for code a scrolling list never calls. */
#endif
/* libc memcpy copies words even when source and destination are misaligned to
 * each other; LVGL's own falls back to single bytes */
#define LV_MEMCPY_MEMSET_STD 1
/* anti-aliased corner tables, one per radius on screen (default 4 is fewer than
 * a screen uses, so they were rebuilt on every draw) */
#define LV_CIRCLE_CACHE_SIZE 16
/* keep the last blurred shadow corner (focus lens glow: 11 + radius), 1 KB */
#define LV_SHADOW_CACHE_SIZE 32

/* LVGL checks every allocation; its default answer to a full pool is to hang
 * for ever. Log it and restart instead (services/debug_trace.c). */
#define LV_ASSERT_HANDLER_INCLUDE "lz_tick.h"
#define LV_ASSERT_HANDLER lz_ui_out_of_memory();

#define LV_DISP_DEF_REFR_PERIOD 16      /* up to ~60 refreshes/s (Liquid UI target) */
#define LV_INDEV_DEF_READ_PERIOD 30

/* Tick from the platform (millis() on T-Deck, SDL_GetTicks() in sim) */
#define LV_TICK_CUSTOM 1
#define LV_TICK_CUSTOM_INCLUDE "lz_tick.h"
#define LV_TICK_CUSTOM_SYS_TIME_EXPR (lz_tick_ms())

#define LV_DPI_DEF 130

/* ---- Features stripped (spec: minimum RAM/flash for OS shell) ---- */
#define LV_USE_THEME_DEFAULT 0
#define LV_USE_THEME_BASIC 0
#define LV_USE_THEME_MONO 0
#define LV_USE_PNG 0
#define LV_USE_BMP 0
#define LV_USE_SJPG 0
#define LV_USE_GIF 0
#define LV_USE_QRCODE 1
#define LV_USE_FREETYPE 0
#define LV_USE_FFMPEG 0

/* Widgets: keep only what the shell draws with */
#define LV_USE_ARC 1        /* battery ring on System screen */
#define LV_USE_BAR 0
#define LV_USE_BTN 0
#define LV_USE_BTNMATRIX 0
#define LV_USE_CANVAS 1
#define LV_USE_CHECKBOX 0
#define LV_USE_DROPDOWN 0
#define LV_USE_IMGFONT 1    /* emoji: letters that are pictures */
#define LV_USE_IMG 1        /* needed by snapshot */
#define LV_USE_LABEL 1
#define LV_USE_LINE 1       /* composer send-arrow glyph */
#define LV_USE_ROLLER 0
#define LV_USE_SLIDER 0
#define LV_USE_SWITCH 0
#define LV_USE_TEXTAREA 0
#define LV_USE_TABLE 0
#define LV_USE_ANIMIMG 0
#define LV_USE_CALENDAR 0
#define LV_USE_CHART 0
#define LV_USE_COLORWHEEL 0
#define LV_USE_IMGBTN 0
#define LV_USE_KEYBOARD 0
#define LV_USE_LED 0
#define LV_USE_LIST 0
#define LV_USE_MENU 0
#define LV_USE_METER 0
#define LV_USE_MSGBOX 0
#define LV_USE_SPAN 0
#define LV_USE_SPINBOX 0
#define LV_USE_SPINNER 0
#define LV_USE_TABVIEW 0
#define LV_USE_TILEVIEW 0
#define LV_USE_WIN 0

#define LV_USE_SNAPSHOT 1   /* sim screenshot verification */
#define LV_USE_GRID 0
#define LV_USE_FLEX 1

/* ---- Fonts: baked tables in flash, no runtime loading ---- */
#define LV_FONT_MONTSERRAT_10 1
#define LV_FONT_MONTSERRAT_12 1
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_48 1
#define LV_FONT_UNSCII_8 1
#define LV_FONT_DEFAULT &lv_font_montserrat_12
#define LV_USE_FONT_COMPRESSED 0

#endif /* LV_CONF_H */
#endif /* End of "Content enable" */
