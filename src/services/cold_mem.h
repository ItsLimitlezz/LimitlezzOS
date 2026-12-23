/* Memory for large buffers that are rarely used: PSRAM on the T-Deck, because
 * internal RAM is what Wi-Fi, Bluetooth and the display need. Allocate once and
 * keep. Not for DMA, interrupts, or anything used while flash is written. */
#pragma once
#include <stdlib.h>
#ifdef LZ_TARGET_TDECK
#include "esp_heap_caps.h"
#endif

static inline void *lz_cold_calloc(size_t n, size_t size)
{
#ifdef LZ_TARGET_TDECK
    void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if(p) return p;
#endif
    return calloc(n, size);
}
