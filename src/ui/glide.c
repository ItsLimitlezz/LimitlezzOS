/* Scroll glide after a flick, independent of the frame rate.
 *
 * LVGL 8.3 slows a glide by a fixed share per input read and drops the
 * fraction each time, so polling touch more often both halves the start speed
 * and stops the list sooner. Here the speed is kept as a float in px per 16 ms
 * and the real time between reads decides how far each step goes. */
#include "ui.h"
#include <math.h>

#define GLIDE_UNIT_MS 16.0f
/* LVGL's own losses, as before (10 % plus half a pixel on average, every
 * 30 ms), so that a flick travels as far as it used to */
#define GLIDE_KEEP    0.945f   /* speed kept per 16 ms */
#define GLIDE_DRAG    0.142f   /* and lost per 16 ms */
#define GLIDE_STOP    1.0f     /* px per 16 ms; slower looks like stutter */
#define PRESS_HALF_MS 36.0f

static float s_v, s_rest;      /* speed, and the part of a pixel not moved yet */
static int   s_sent;           /* what LVGL should still hold from our last step */
static bool  s_gliding;
static bool  s_down;
static float s_px, s_py;       /* the finger's speed, px per ms */
static float s_prev_dt;

/* Call from the pointer's read callback. The driver's scroll_throw must be 1:
 * LVGL then turns n+1 into exactly n (0 would hang its snap prediction).
 * `now` is when the position was measured, in ms; the same time again means
 * that the finger has not been measured since. */
void lz_glide_step(lv_indev_t *indev, bool pressed, uint32_t now)
{
    static uint32_t last;
    bool again = pressed && s_down && now == last;
    float dt = (float)(int32_t)(now - last);
    last = now;
    if(dt < 1) dt = 1;
    if(dt > 100) dt = 100;
    if(!indev) return;

    if(s_down && s_prev_dt > 0) {   /* `vect` is the finger's move at the previous read */
        /* LVGL averages the speed over the last few reads, which made short
         * flicks gentler; average over the same time, whatever the read rate */
        float w = 1 - powf(0.5f, s_prev_dt / PRESS_HALF_MS);
        s_px += (indev->proc.types.pointer.vect.x / s_prev_dt - s_px) * w;
        s_py += (indev->proc.types.pointer.vect.y / s_prev_dt - s_py) * w;
    } else if(!s_down) {
        s_px = s_py = 0;
    }
    if(again) { s_prev_dt = 0; return; }
    s_prev_dt = dt;
    s_down = pressed;
    if(pressed) { s_gliding = false; return; }
    if(!indev->proc.types.pointer.scroll_obj) { s_gliding = false; return; }

    lv_dir_t dir = indev->proc.types.pointer.scroll_dir;
    lv_coord_t *vect = dir == LV_DIR_VER ? &indev->proc.types.pointer.scroll_throw_vect.y
                     : dir == LV_DIR_HOR ? &indev->proc.types.pointer.scroll_throw_vect.x : NULL;
    if(!vect || *vect == 0) return;

    if(!s_gliding) {
        s_gliding = true;
        s_v = (dir == LV_DIR_VER ? s_py : s_px) * GLIDE_UNIT_MS;
        s_rest = 0;
    } else if(*vect != s_sent) {
        s_v = *vect;                           /* LVGL braked it at the end of the list */
        s_rest = 0;
    }
    float k = dt / GLIDE_UNIT_MS;
    for(float left = k; left > 0; left -= 1) {
        float part = left < 1 ? left : 1;
        s_v *= 1 - (1 - GLIDE_KEEP) * part;
        if(s_v > 0) { s_v -= GLIDE_DRAG * part; if(s_v < 0) s_v = 0; }
        else        { s_v += GLIDE_DRAG * part; if(s_v > 0) s_v = 0; }
    }
    if(s_v > -GLIDE_STOP && s_v < GLIDE_STOP) { *vect = 0; s_gliding = false; return; }

    float want = s_v * k + s_rest;
    int px = (int)want;
    s_rest = want - px;
    if(px == 0) px = s_v > 0 ? 1 : -1;
    s_sent = px;
    *vect = (lv_coord_t)(px + (px > 0 ? 1 : -1));
}
