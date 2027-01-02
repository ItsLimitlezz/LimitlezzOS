/* What a roll of the trackball means: pulses in, focus steps out.
 *
 * The interrupts only count pulses. Every pass of the main loop hands over the new
 * ones and gets the steps to take. No hardware here, so the simulator can test it. */
#ifndef LZ_TRACKBALL_H
#define LZ_TRACKBALL_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* How the ball feels. Not measured: change these after a try on the device. */
#define LZ_BALL_STEP_V  3          /* pulses per row, up and down: more = calmer */
#define LZ_BALL_STEP_H  3          /* pulses per step sideways: left is also "back" */
#define LZ_BALL_MAX_V   2          /* rows per pass: what one slow pass may jump at most */
#define LZ_BALL_REST_MS 400        /* the ball lay still this long: a started row is forgotten */

typedef struct {
    int      v;                    /* pulses towards the next row, + is down */
    int      left, right;          /* ...and towards the next step sideways */
    uint32_t ms;                   /* the last pass with pulses up or down */
} lz_ball_t;
typedef struct {
    int  rows;                     /* + is down */
    bool left, right;
} lz_ball_steps_t;

/* the pulses since the last call; all zero = the ball rests */
lz_ball_steps_t lz_ball_roll(lz_ball_t *b, int up, int down, int left, int right, uint32_t now);

#ifdef __cplusplus
}
#endif
#endif
