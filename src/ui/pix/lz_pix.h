/* Fast RGB565 pixel routines, and the hook that makes LVGL draw with them.
 *
 * On the T-Deck the long runs use the ESP32-S3's 128-bit vector unit
 * (lz_pix_s3.S); everywhere else, and for short runs, plain C. Every routine
 * gives exactly the pixels LVGL 8.3's own software renderer gives.
 *
 * Rules for all of them: pixels are native-order RGB565 (LV_COLOR_16_SWAP 0),
 * strides count pixels (masks: bytes), pointers need only their natural
 * alignment, any width and height including 0, nothing outside w x h is
 * written. Source and destination must not overlap. Not for interrupt handlers
 * (FreeRTOS saves the vector registers per task, not per interrupt). */
#ifndef LZ_PIX_H
#define LZ_PIX_H
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

/* opaque */
void lz_pix_fill(uint16_t *dst, int dst_stride, int w, int h, uint16_t color);
void lz_pix_copy(uint16_t *dst, int dst_stride, const uint16_t *src, int src_stride, int w, int h);

/* one colour over what is there; opa 0..255 (253 and up count as opaque) */
void lz_pix_fill_opa(uint16_t *dst, int dst_stride, int w, int h, uint16_t color, uint8_t opa);
/* the same through a coverage mask, one byte per pixel */
void lz_pix_fill_mask(uint16_t *dst, int dst_stride, int w, int h, uint16_t color, uint8_t opa,
                      const uint8_t *mask, int mask_stride);

/* an image over what is there */
void lz_pix_blend(uint16_t *dst, int dst_stride, const uint16_t *src, int src_stride, int w, int h, uint8_t opa);
void lz_pix_blend_mask(uint16_t *dst, int dst_stride, const uint16_t *src, int src_stride, int w, int h,
                       uint8_t opa, const uint8_t *mask, int mask_stride);

/* swap the two bytes of each of n pixels in place (panel byte order) */
void lz_pix_swap(uint16_t *px, uint32_t n);

/* ---- LVGL hook and diagnostics ---- */

typedef enum {
    LZ_PIX_LVGL,        /* LVGL's own renderer */
    LZ_PIX_C,           /* these routines, without the vector unit */
    LZ_PIX_VECTOR,      /* default; the same as LZ_PIX_C in the simulator */
} lz_pix_mode_t;

void lz_pix_install(void);                  /* after the display is registered */
void lz_pix_set_mode(lz_pix_mode_t m);      /* any time between frames */
lz_pix_mode_t lz_pix_mode(void);

typedef void (*lz_pix_out_t)(const char *line);
/* time spent per kind of drawing since the last call, then starts over */
void lz_pix_stats(lz_pix_out_t out);
/* compare every routine with LVGL's result; returns the number of differences */
int  lz_pix_selftest(int rounds, lz_pix_out_t out);
/* cycles per pixel: LVGL, C, vector (device only) */
void lz_pix_bench(lz_pix_out_t out);

#ifdef __cplusplus
}
#endif
#endif
