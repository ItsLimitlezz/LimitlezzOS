/* Restarts the T-Deck when loop() hangs, and says at the next start where. */
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_WDT_SECONDS 15

void lz_wdt_start(void);              /* from the loop task, once setup() is done */
void lz_wdt_at(const char *where);    /* loop() got here: still alive */
void lz_wdt_feed(void);               /* slow work that is getting on; any task may call it.
                                       * Another task than loop() may sleep a tick in it */
void lz_wdt_pause(bool on);           /* around work with no time limit; calls nest */
void lz_wdt_test_hang(void);          /* the next pass of loop() never ends */

#ifdef __cplusplus
}
#endif
