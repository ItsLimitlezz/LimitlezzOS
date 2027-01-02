#include "trackball.h"
#include <stdlib.h>

/* one step per pass, one flick must not leave twice: what is more than that is dropped */
static bool side_step(int *n)
{
    int steps = *n / LZ_BALL_STEP_H;
    *n = steps > 1 ? 0 : *n % LZ_BALL_STEP_H;
    return steps > 0;
}

lz_ball_steps_t lz_ball_roll(lz_ball_t *b, int up, int down, int left, int right, uint32_t now)
{
    lz_ball_steps_t s = { 0, false, false };
    if(up || down) {
        if(now - b->ms > LZ_BALL_REST_MS) b->v = 0;
        b->ms = now;
    }
    b->v += down - up;                   /* a ball that trembles goes nowhere */
    b->left += left;
    b->right += right;

    const int v = abs(b->v), h = b->left > b->right ? b->left : b->right;
    if(v >= LZ_BALL_STEP_V && v >= h) {
        s.rows = b->v / LZ_BALL_STEP_V;
        b->v %= LZ_BALL_STEP_V;
        /* pulses of a slow pass count, but the list must not jump: the rest is dropped */
        if(abs(s.rows) > LZ_BALL_MAX_V) { s.rows = s.rows > 0 ? LZ_BALL_MAX_V : -LZ_BALL_MAX_V; b->v = 0; }
        b->left = b->right = 0;          /* drift: a long roll down must not add up to "back" */
        return s;
    }
    s.left = side_step(&b->left);
    s.right = side_step(&b->right);
    if(s.left || s.right) b->v = 0;      /* the same the other way round */
    return s;
}
