/**
 * Trackball tests (part of `--selftest`): how many steps the pulses of a roll make.
 */
#include "services/trackball.h"
#include <stdio.h>
#include <stdlib.h>

static int g_fails;
static void check(bool ok, const char *what)
{
    printf("%s: trackball: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) g_fails++;
}

static lz_ball_t g_ball;
static uint32_t g_now;
static int g_rows, g_most, g_left, g_right;      /* steps so far; the most rows in one pass */
static void start(void)
{
    g_ball = (lz_ball_t){ 0 };
    g_now = UINT32_MAX - 300;                    /* the clock starts over during most tests */
    g_rows = g_most = g_left = g_right = 0;
}
static void pass(uint32_t ms, int up, int down, int left, int right)
{
    g_now += ms;
    lz_ball_steps_t s = lz_ball_roll(&g_ball, up, down, left, right, g_now);
    g_rows += s.rows;
    if(abs(s.rows) > g_most) g_most = abs(s.rows);
    g_left += s.left;
    g_right += s.right;
}
/* n pulses, one every 15 ms with two empty passes in between */
static void roll(int n, int up, int down, int left, int right)
{
    while(n-- > 0) { pass(5, up, down, left, right); pass(5, 0, 0, 0, 0); pass(5, 0, 0, 0, 0); }
}
static void rest(uint32_t ms) { for(; ms >= 5; ms -= 5) pass(5, 0, 0, 0, 0); }

static void small_rolls(void)
{
    bool ok = true;
    for(int n = LZ_BALL_STEP_V; n < 2 * LZ_BALL_STEP_V; n++) {
        start(); roll(n, 0, 1, 0, 0); ok &= g_rows == 1;
        start(); roll(n, 1, 0, 0, 0); ok &= g_rows == -1;
        start(); pass(5, 0, n, 0, 0); rest(50); ok &= g_rows == 1;
    }
    check(ok, "a small roll moves one row, up as well as down");

    start();
    for(int i = 0; i < 5; i++) { roll(2 * LZ_BALL_STEP_V - 1, 0, 1, 0, 0); rest(LZ_BALL_REST_MS + 50); }
    check(g_rows == 5, "five small rolls move five rows");

    start(); roll(2 * LZ_BALL_STEP_V, 0, 1, 0, 0); roll(2 * LZ_BALL_STEP_V, 1, 0, 0, 0);
    check(g_rows == 0, "down and back up ends where it began");
}

static void jitter(void)
{
    start();
    for(int i = 0; i < 200; i++) { roll(1, 0, 1, 0, 0); roll(1, 1, 0, 0, 0); }
    for(int i = 0; i < 200; i++) pass(5, 3, 3, 0, 0);
    check(g_rows == 0 && g_most == 0, "a ball that trembles moves nothing");
}

static void remainder_expires(void)
{
    start(); roll(LZ_BALL_STEP_V - 1, 0, 1, 0, 0); rest(LZ_BALL_REST_MS + 50); roll(1, 0, 1, 0, 0);
    check(g_rows == 0, "an old remainder does not count for the next roll");
    start(); roll(LZ_BALL_STEP_V - 1, 0, 1, 0, 0); rest(LZ_BALL_REST_MS - 50); roll(1, 0, 1, 0, 0);
    check(g_rows == 1, "a slow roll still adds up");
}

static void long_rolls(void)
{
    start(); roll(90, 0, 1, 0, 0);
    check(g_rows == 90 / LZ_BALL_STEP_V && g_most == 1, "a long roll moves many rows, one by one");
}

static void slow_loop(void)
{
    start(); pass(500, 0, 40, 0, 0);
    check(g_rows == LZ_BALL_MAX_V, "a roll during a slow pass counts, but is no jump");
    for(int i = 0; i < 20; i++) pass(5, 0, 0, 0, 0);
    pass(5, 0, LZ_BALL_STEP_V - 1, 0, 0);
    check(g_rows == LZ_BALL_MAX_V, "...and nothing of it comes later");
    start(); for(int i = 0; i < 10; i++) pass(500, 0, LZ_BALL_STEP_V, 0, 0);
    check(g_rows == 10, "slow passes one after the other lose no small roll");
}

/* how left and right were counted before this file, one counter each */
static int old_side(int *n)
{
    int steps = *n / 3;
    if(steps > 1) { steps = 1; *n = 0; }
    else *n -= steps * 3;
    return steps;
}

static void sideways(void)
{
    bool same = true;
    int l = 0, r = 0, ol = 0, or = 0;
    uint32_t seed = 7;
    start();
    for(int i = 0; i < 20000; i++) {
        seed = seed * 1103515245u + 12345u;
        const int pl = (seed >> 16) % 4 ? 0 : (seed >> 20) % 9, pr = (seed >> 18) % 4 ? 0 : (seed >> 24) % 9;
        l += pl; r += pr;
        ol += old_side(&l); or += old_side(&r);
        pass(5 + (seed >> 28) * 60, 0, 0, pl, pr);
        same &= g_left == ol && g_right == or;
    }
    check(same && ol > 100 && or > 100 && g_rows == 0, "left and right: the same steps as before");

    start(); pass(5, 0, 0, 30, 0); rest(50);
    check(g_left == 1, "a flick to the left goes back once");
}

static void drift(void)
{
    start();
    for(int i = 0; i < 100; i++) { roll(LZ_BALL_STEP_V, 0, 1, 0, 0); roll(1, 0, 0, 1, 0); }
    check(g_rows == 100 && g_left == 0, "a long roll down that drifts to the left never goes back");
    start(); pass(500, 0, 20, 5, 0); rest(50);
    check(g_rows == LZ_BALL_MAX_V && g_left == 0, "...nor in a slow pass");
    start();
    for(int i = 0; i < 100; i++) { roll(LZ_BALL_STEP_H, 0, 0, 0, 1); roll(1, 0, 1, 0, 0); }
    check(g_right == 100 && g_rows == 0, "a roll to the right that drifts down stays in its row");
    start(); pass(500, 0, 5, 20, 0); rest(50);
    check(g_left == 1 && g_rows == 0, "...also in a slow pass");
}

int trackball_selftest(void)
{
    g_fails = 0;
    small_rolls();
    jitter();
    remainder_expires();
    long_rolls();
    slow_loop();
    sideways();
    drift();
    return g_fails;
}
