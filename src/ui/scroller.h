/* Scroll compositor: draws a moving list, or the pages of Home, without LVGL.
 *
 * Every line of the list is drawn by LVGL once, into PSRAM, as a picture that
 * can be laid over any background. While the list moves, each frame is put
 * together from the fixed wallpaper and those lines and sent straight to the
 * panel. When it stops, LVGL draws the resting screen again. See scroller.c. */
#ifndef LZ_SCROLLER_H
#define LZ_SCROLLER_H
#include "lvgl.h"
#ifdef __cplusplus
extern "C" {
#endif

/* ---- display side ---- */
#define LZ_SC_TILE_PX (320 * 48)      /* each buffer holds this many pixels */
#define LZ_SC_PARTS   4               /* queued: the two buffers are used by halves, */
#define LZ_SC_PART_PX (2 * LZ_SC_TILE_PX / LZ_SC_PARTS)
#define LZ_SC_COLS    32              /* each with so many columns: two blocks of the sender */
#define LZ_SC_RECTS   12
typedef struct { int16_t x, y, w, h; lv_color_t *px; } lz_sc_rect_t;   /* px by columns: px[(x) * h + y] */

typedef struct {
    lv_color_t *buf[2];               /* one is filled while the other is on the wire */
    void     (*begin)(void);
    /* send n rectangles that lie in one buffer or part; those in the same columns
     * follow each other. Queued: returns at once, and a part may be filled again
     * when it is no longer busy. Not queued: waits for the transfer before it and
     * may return while the last rectangle is still on the wire */
    void     (*send)(const lz_sc_rect_t *r, int n);
    bool     (*queued)(void);
    bool     (*busy)(int part);       /* not queued: a transfer is running, whichever */
    int      (*left_us)(void);        /* while one is busy: about how long there is for other work */
    void     (*finish)(void);         /* wait, hand the panel back to the normal path */
    void     (*frame)(uint32_t us, uint32_t px);   /* a frame went out (statistics) */
    uint32_t (*us)(void);
    void    *(*alloc_big)(size_t n);  /* PSRAM */
    void    *(*alloc_fast)(size_t n); /* internal RAM */
    void     (*nap)(int part);        /* sleep until it is no longer busy, or nearly so; may be NULL */
} lz_sc_ops_t;

void lz_sc_init(lv_disp_t *disp, const lz_sc_ops_t *ops);   /* after lv_disp_drv_register */
void lz_sc_run(void);                 /* call right after every lv_timer_handler() */
bool lz_sc_command(const char *line); /* `scroll ...`, `scrolltest ...`; false = not ours */

/* time spent outside the compositor, for the scrolltest table (us) */
enum { LZ_SC_T_TOUCH, LZ_SC_T_LVGL, LZ_SC_T_LVWAIT, LZ_SC_T_COUNT };
void lz_sc_time(int what, uint32_t us);
void lz_sc_lvgl_frame(void);          /* LVGL finished a refresh */

/* ---- UI side ---- */
void lz_sc_reset(void);               /* the screen is about to be rebuilt */
void lz_sc_scrolled(lv_obj_t *body);  /* from LV_EVENT_SCROLL */
void lz_sc_glide(void);               /* the next scroll is a jump: show it as a short glide */
void lz_sc_building(bool on);
void lz_sc_dirty(lv_obj_t *obj);      /* obj changed or was built while it may be off screen */
/* Home: the children of `view` are pages as wide as the screen, side by side. They
 * were moved, page 0 to x: this draws them there, and is the only one to do so */
void lz_sc_pages(lv_obj_t *view, int x);
/* a finger is on the screen or a list moves: a glide, a trackball jump, scrolltest.
 * Nothing may take long now. Until the list has been still for a moment; whatever
 * draws the whole screen may then do so before LVGL draws the resting list */
bool lz_sc_busy(void);
bool lz_sc_defers(void);              /* rows that come into reach are built through the pumps below */
bool lz_vlist_pump(void);             /* true = built something */
bool lz_lazy_pump(void);
bool lz_vlist_has(int y0, int y1);    /* the rows on these list lines exist */

/* ---- drawing side (lq_core.c) ---- */
/* backgrounds a glass panel can show: 0 sharp, 1 blurred, 2.. blurred + tint */
#define LZ_SC_BGS 5
bool lz_sc_capturing(void);
void lz_sc_mark(int bg);              /* fills until lz_sc_mark(-1) mean "this background shows here" */
const lv_color_t *lq_bg_pixels(int bg);   /* 320x240, or NULL */
lv_obj_t *lq_lens_shown(void);        /* the focus lens, or NULL */
lv_coord_t lq_lens_top(void);         /* it is cut off above this line */

/* ---- tests ---- */
void lz_sc_enable(bool on);
bool lz_sc_enabled(void);
bool lz_sc_moving(void);              /* the panel does not show LVGL's own picture yet */
unsigned lz_sc_frames(void);
int  lz_sc_pages_at(void);            /* where page 0 of Home is */

#ifdef __cplusplus
}
#endif
#endif
