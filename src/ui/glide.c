/* Scroll glide after a flick, independent of the frame rate.
 *
 * LVGL 8.3 slows a glide by a fixed share per input read and drops the
 * fraction each time, so polling touch more often both halves the start speed
 * and stops the list sooner. Here the speed is kept as a float in px per 16 ms
 * and the real time between reads decides how far each step goes. */
#include "ui.h"

#define GLIDE_UNIT_MS 16.0f
#define GLIDE_KEEP    0.93f    /* speed kept per 16 ms */

static float s_v, s_rest;      /* speed, and the part of a pixel not moved yet */
static int   s_sent;           /* what LVGL should still hold from our last step */
static bool  s_gliding;
static float s_press_dt = GLIDE_UNIT_MS;

/* Call from the pointer's read callback. The driver's scroll_throw must be 1:
 * LVGL then turns n+1 into exactly n (0 would hang its snap prediction). */
void lz_glide_step(lv_indev_t *indev, bool pressed)
{
    static uint32_t last;
    uint32_t now = lv_tick_get();
    float dt = (float)(now - last);
    last = now;
    if(dt < 1) dt = 1;
    if(dt > 100) dt = 100;
    if(!indev) return;

    if(pressed) {
        s_press_dt = (s_press_dt + dt) / 2;    /* LVGL averages the finger's speed the same way */
        s_gliding = false;
        return;
    }
    if(!indev->proc.types.pointer.scroll_obj) { s_gliding = false; return; }

    lv_dir_t dir = indev->proc.types.pointer.scroll_dir;
    lv_coord_t *vect = dir == LV_DIR_VER ? &indev->proc.types.pointer.scroll_throw_vect.y
                     : dir == LV_DIR_HOR ? &indev->proc.types.pointer.scroll_throw_vect.x : NULL;
    if(!vect || *vect == 0) return;

    if(!s_gliding) {
        s_gliding = true;
        s_v = *vect * GLIDE_UNIT_MS / s_press_dt;
        s_rest = 0;
        dt = s_press_dt;
    } else if(*vect != s_sent) {
        s_v = *vect;                           /* LVGL braked it at the end of the list */
        s_rest = 0;
    }
    float k = dt / GLIDE_UNIT_MS;
    for(float left = k; left > 0; left -= 1) s_v *= left >= 1 ? GLIDE_KEEP : 1 - (1 - GLIDE_KEEP) * left;
    if(s_v > -1 && s_v < 1) { *vect = 0; s_gliding = false; return; }

    float want = s_v * k + s_rest;
    int px = (int)want;
    s_rest = want - px;
    if(px == 0) px = s_v > 0 ? 1 : -1;
    s_sent = px;
    *vect = (lv_coord_t)(px + (px > 0 ? 1 : -1));
}
