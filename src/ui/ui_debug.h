/* ui_debug: what is on screen, in words. Used by the trace (KEY/UI/TCH lines),
 * `dbg screen`, the on-screen HUD and the USB mirror. Reads UI state only. */
#ifndef LZ_UI_DEBUG_H
#define LZ_UI_DEBUG_H

#include "ui.h"

#ifdef __cplusplus
extern "C" {
#endif

const char *lz_view_name(lz_view_t v);       /* "Home", "Messages"...; "?" if out of range */
const char *lz_key_name(lz_key_t k);         /* "up", "enter", "char"... */
bool lz_dbg_typing(void);                    /* text entry is open: never log typed characters */

/* Visible labels, UI root first, then lv_layer_top(). Text is cleaned (no
 * recolor markup, newlines -> spaces) and cut to 63 bytes on a UTF-8 boundary.
 * Returns the number of labels reported; fn may be NULL to only count. */
typedef void (*lz_dbg_text_fn)(void *ctx, int x, int y, int w, int h, const char *text);
int  lz_dbg_walk_texts(lz_dbg_text_fn fn, void *ctx);

int  lz_dbg_screen_dump(void);               /* `dbg screen`; returns lines printed */
void lz_dbg_describe_point(int x, int y, char *out, size_t cap);   /* what a tap there would hit */

void lz_dbg_hud_set(bool on);
bool lz_dbg_hud_on(void);
void lz_dbg_note_input(const char *what);    /* last input, shown by the HUD (copied, 31 chars) */
const char *lz_dbg_last_input(void);

/* platform hooks; weak defaults return -1 (unknown) */
int  lz_dbg_fps(void);
int  lz_dbg_free_heap_kb(void);

#ifdef __cplusplus
}
#endif
#endif
