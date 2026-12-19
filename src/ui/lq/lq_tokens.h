/**
 * Liquid UI design tokens (spec: limitlezzOS-liquid-UI-spec.md §2). All values
 * are 1x device pixels on the 320x240 panel. Colors are paint for the Glass
 * look; components ask lq_* helpers (lq.h) for look-dependent paint.
 */
#ifndef LQ_TOKENS_H
#define LQ_TOKENS_H

#include "lvgl.h"

/* ---- color (§2.1) ---- */
#define LQ_C_BG_BASE        lv_color_hex(0x060A13)
#define LQ_C_TEXT           lv_color_hex(0xF4F7FB)
#define LQ_OPA_TEXT_MUTED   174                      /* 68% */
#define LQ_C_MESH           lv_color_hex(0x3FE6C8)   /* Meshtastic accent */
#define LQ_C_MESH_SOFT      lv_color_hex(0xA6F5E6)
#define LQ_C_CORE           lv_color_hex(0xF0B24A)   /* MeshCore accent */
#define LQ_C_ACTION_A       lv_color_hex(0x0D7D74)   /* primary gradient start */
#define LQ_C_ACTION_B       lv_color_hex(0x0A5F6B)   /* primary gradient end */
#define LQ_C_BUBBLE_OUT_A   lv_color_hex(0x0E8279)
#define LQ_C_BUBBLE_OUT_B   lv_color_hex(0x0A6470)
#define LQ_C_DANGER_TEXT    lv_color_hex(0xFFB0B0)
#define LQ_C_BADGE          lv_color_hex(0xFF4D5E)
#define LQ_C_TX             lv_color_hex(0x9B7BFF)   /* pill TX pulse (violet) */
#define LQ_C_WHITE          lv_color_hex(0xFFFFFF)
#define LQ_C_BLACK          lv_color_hex(0x000000)
#define LQ_C_ON_MESH        lv_color_hex(0x06140F)   /* dark text on mesh-teal fills */

/* glass tints: color + opacity */
#define LQ_C_GLASS_LIGHT    lv_color_hex(0xFFFFFF)
#define LQ_OPA_GLASS_LIGHT  28                       /* 11% */
#define LQ_C_GLASS_DARK     lv_color_hex(0x0A101C)
#define LQ_OPA_GLASS_DARK   117                      /* 46% */
#define LQ_C_GLASS_DARKER   lv_color_hex(0x080C16)
#define LQ_OPA_GLASS_DARKER 158                      /* 62% */
#define LQ_OPA_GLASS_EDGE   51                       /* white 20% border */
#define LQ_OPA_GLASS_HILITE 92                       /* white 36% top inner line */
#define LQ_C_SCRIM          lv_color_hex(0x02040A)
#define LQ_OPA_SCRIM        115                      /* 45% */

/* Outdoor look (§2.1 overrides) */
#define LQ_C_OUT_BG         lv_color_hex(0xFFFFFF)
#define LQ_C_OUT_TEXT       lv_color_hex(0x000000)
#define LQ_C_OUT_HILITE     lv_color_hex(0xFFE36B)
#define LQ_OUT_BORDER_W     2

/* ---- radius (§2.2) ---- */
#define LQ_R_CAPSULE        LV_RADIUS_CIRCLE
#define LQ_R_CARD           12
#define LQ_R_ROW            9
#define LQ_R_TILE_GRID      11
#define LQ_R_TILE_DOCK      10
#define LQ_R_TILE_ROW       6
#define LQ_R_BUBBLE         11
#define LQ_R_BUBBLE_TAIL    4
#define LQ_R_SHEET          16

/* ---- spacing and sizes (§2.3) ---- */
#define LQ_MARGIN_CHROME    6
#define LQ_MARGIN_CONTENT   9
#define LQ_HEADER_Y         6
#define LQ_HEADER_H         33
#define LQ_CONTENT_Y        45
#define LQ_COMPOSER_H       33
#define LQ_COMPOSER_BOTTOM  7
#define LQ_ROW_H2           32      /* two-line row */
#define LQ_ROW_H1           27      /* single-line settings row */
#define LQ_GROUP_PAD        3       /* 2.5 rounded up */
#define LQ_ROW_GAP          1
#define LQ_TILE_GRID        36
#define LQ_TILE_DOCK        32
#define LQ_TILE_ROW         21
#define LQ_TOGGLE_W         27
#define LQ_TOGGLE_H         16
#define LQ_CHIP_H           17
#define LQ_BUTTON_H         25
#define LQ_CIRCLE_BTN       23
#define LQ_PILL_H           18
#define LQ_AVATAR           22
#define LQ_KEYCAP_MIN       10

/* ---- motion (§2.5), ms ---- */
#define LQ_MOTION_FAST      120
#define LQ_MOTION_BASE      160
#define LQ_MOTION_SLOW      220

#endif
