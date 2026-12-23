#include "touch_queue.h"

static void add(lz_touchq_t *q, lz_touch_kind_t kind, uint32_t ms)
{
    lz_touch_t *t = &q->q[(q->head + q->n++) % LZ_TOUCHQ_LEN];
    t->x = q->x; t->y = q->y; t->ms = ms; t->kind = (uint8_t)kind;
}

void lz_touchq_put(lz_touchq_t *q, bool down, int x, int y, uint32_t ms)
{
    if(!down) {
        if(q->down && !q->skip) add(q, LZ_TOUCH_RELEASE, ms);   /* the slot below was kept for it */
        q->down = q->skip = false;
        return;
    }
    q->x = (int16_t)x; q->y = (int16_t)y;
    if(!q->down) {
        q->down = true;
        if(q->n > LZ_TOUCHQ_LEN - 3) { q->skip = true; q->lost++; return; }  /* room for a press, a move, a release */
        add(q, LZ_TOUCH_PRESS, ms);
        return;
    }
    if(q->skip) return;
    lz_touch_t *tail = q->n ? &q->q[(q->head + q->n - 1) % LZ_TOUCHQ_LEN] : 0;
    if(tail && tail->kind == LZ_TOUCH_MOVE && q->n >= LZ_TOUCHQ_LEN / 2) { tail->x = q->x; tail->y = q->y; tail->ms = ms; }
    else if(q->n < LZ_TOUCHQ_LEN - 1) add(q, LZ_TOUCH_MOVE, ms);
}

bool lz_touchq_get(lz_touchq_t *q, lz_touch_t *out)
{
    if(!q->n) return false;
    do {
        *out = q->q[q->head];
        q->head = (q->head + 1) % LZ_TOUCHQ_LEN;
        q->n--;
    } while(out->kind == LZ_TOUCH_MOVE && q->n && q->q[q->head].kind == LZ_TOUCH_MOVE);
    return true;
}

void lz_touchq_clear(lz_touchq_t *q) { q->n = 0; }
