/* Touch reports between the task that collects them and the UI.
 *
 * A press and a release are always kept and come out in order. Of the moves in
 * between only the newest matters, so they may be merged. No locking here. */
#ifndef LZ_TOUCH_QUEUE_H
#define LZ_TOUCH_QUEUE_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define LZ_TOUCHQ_LEN 32
typedef enum { LZ_TOUCH_PRESS, LZ_TOUCH_MOVE, LZ_TOUCH_RELEASE } lz_touch_kind_t;
typedef struct {
    int16_t  x, y;                 /* as the panel reports them; a release has the last position */
    uint32_t ms;                   /* when it was measured */
    uint8_t  kind;
} lz_touch_t;
typedef struct {
    lz_touch_t q[LZ_TOUCHQ_LEN];
    uint8_t    head, n;
    bool       down;               /* the last report had a finger */
    bool       skip;               /* no room for this touch: ignore it to its end */
    int16_t    x, y;
    uint32_t   lost;               /* touches ignored that way */
} lz_touchq_t;

void lz_touchq_put(lz_touchq_t *q, bool down, int x, int y, uint32_t ms);
bool lz_touchq_get(lz_touchq_t *q, lz_touch_t *out);   /* false = empty */
void lz_touchq_clear(lz_touchq_t *q);                  /* forget what was not handed out */

#ifdef __cplusplus
}
#endif
#endif
