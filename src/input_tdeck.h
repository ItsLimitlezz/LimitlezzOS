/* Touch and keyboard of the T-Deck, collected by one small task (input_tdeck.cpp).
 * It is the only user of the I2C bus. */
#ifndef LZ_INPUT_TDECK_H
#define LZ_INPUT_TDECK_H
#include "services/touch_queue.h"
#ifdef __cplusplus
extern "C" {
#endif

void lz_input_begin(void);            /* after Wire.begin(), once the touch calibration is known */
void lz_input_loop(void);             /* once per loop(): prints the results of the test commands */
uint8_t lz_input_touch_addr(void);    /* 0 = no touch controller found (yet) */
bool lz_input_kb_present(void);

bool lz_input_touch(lz_touch_t *t);   /* next report, false = nothing new */
bool lz_input_touch_more(void);       /* another one is waiting */
void lz_input_touch_clear(void);
bool lz_input_polled(void);           /* `touch poll` is on */
char lz_input_key(void);              /* next letter typed, 0 = none */
void lz_input_kb_light(int duty);     /* 0..255 */

/* `touch age|chip|poll|queue|awake on|awake off|kbd` on the serial console; 0 = not one of ours */
int  lz_input_cmd(const char *args, char *buf, int n);

#ifdef __cplusplus
}
#endif
#endif
