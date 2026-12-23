/* App runtime port for the T-Deck: a FreeRTOS task on core 0. The Arduino loop,
 * with the UI and the radio, runs on core 1. */
#ifdef LZ_TARGET_TDECK
#include <Arduino.h>
#include <esp_heap_caps.h>
#include "services/app_rt.h"

static TaskHandle_t g_task;
static void (*g_fn)(void);
static volatile bool g_done;

static void task_main(void *)
{
    g_fn();
    g_done = true;
    vTaskSuspend(NULL);              /* the main loop deletes it: then its stack is really free */
}

extern "C" {
void *lz_rt_port_alloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
void  lz_rt_port_free(void *p)   { heap_caps_free(p); }

uint32_t lz_rt_port_internal(uint32_t *largest)
{
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    *largest = heap_caps_get_largest_free_block(caps);
    return heap_caps_get_free_size(caps);
}

bool lz_rt_port_run(void (*fn)(void), size_t stack)
{
    g_fn = fn;
    g_done = false;
    /* same priority as the loop task, below Wi-Fi and Bluetooth */
    return xTaskCreatePinnedToCore(task_main, "app", stack, NULL, 1, &g_task, 0) == pdPASS;
}

void lz_rt_port_wait(void)    { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)); }
void lz_rt_port_wake(void)    { if(g_task) xTaskNotifyGive(g_task); }
void lz_rt_port_breathe(void) { vTaskDelay(1); }     /* the idle task feeds the watchdog */

bool lz_rt_port_join(uint32_t *stack_free)
{
    if(!g_task) return true;
    if(!g_done || eTaskGetState(g_task) != eSuspended) return false;
    *stack_free = uxTaskGetStackHighWaterMark(g_task);
    vTaskDelete(g_task);
    g_task = NULL;
    return true;
}

uint32_t lz_rt_port_us(void)     { return micros(); }
uint32_t lz_rt_port_random(void) { return esp_random(); }
}
#endif
