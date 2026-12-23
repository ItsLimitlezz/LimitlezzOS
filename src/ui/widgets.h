/**
 * Home widgets. To add one, write a build function and add a line to
 * LZ_WIDGETS in widgets.c: the picker, the layout file and Home need nothing else.
 *
 * build() runs while a page is drawn: only use what the OS has in memory
 * (lz_svc_*, S). No SD card, radio, Wi-Fi or other slow work in here.
 */
#ifndef LZ_WIDGETS_H
#define LZ_WIDGETS_H

#include "ui.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *id;                  /* saved in the layout file, max 23 letters, never change it */
    const char *name, *info;         /* for the picker */
    const char *icon;
    int         hue;
    int         cols;                /* width in Home columns, 1 or 2 */
    void      (*build)(lv_obj_t *card);
    lz_view_t   open;                /* a tap goes there */
    uint32_t  (*version)(void);      /* optional: asked once a second, another value redraws the
                                      * card. New messages and nodes redraw Home by themselves. */
} lz_widget_t;

extern const lz_widget_t LZ_WIDGETS[];
extern const int         LZ_WIDGET_COUNT;

#define LZ_WIDGET_H 62

const lz_widget_t *lz_widget_find(const char *id);
lv_obj_t *lz_widget_create(lv_obj_t *parent, const lz_widget_t *w);

#ifdef __cplusplus
}
#endif
#endif
