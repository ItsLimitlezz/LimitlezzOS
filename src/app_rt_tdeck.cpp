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

/* Same priority as the loop task, below Wi-Fi and Bluetooth. The idle task of core 0
 * feeds the watchdog, and gets no time while this one is busy: hence the short sleeps
 * (breathe), and priority 0, shared with the idle task, when those stay away. */
#define PRIORITY 1
static void awake(void) { if(uxTaskPriorityGet(NULL) != PRIORITY) vTaskPrioritySet(NULL, PRIORITY); }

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
    return xTaskCreatePinnedToCore(task_main, "app", stack, NULL, PRIORITY, &g_task, 0) == pdPASS;
}

void lz_rt_port_wait(void)    { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)); awake(); }
void lz_rt_port_wake(void)    { if(g_task) xTaskNotifyGive(g_task); }
void lz_rt_port_breathe(void) { vTaskDelay(1); awake(); }
/* This has to stay, also for halt(). In this SDK (FreeRTOS 10.4 for two cores)
 * vTaskSuspend() on a task that runs on the other core only marks it: that core is
 * not interrupted, and the task goes on until the next switch there. While it is the
 * highest one ready, nothing asks for a switch. At the priority of the idle task it
 * takes turns, so the next tick (1 ms) takes it off. halt() waits 50 ms for that. */
void lz_rt_port_share(void)   { if(g_task && uxTaskPriorityGet(g_task) != tskIDLE_PRIORITY) vTaskPrioritySet(g_task, tskIDLE_PRIORITY); }
void lz_rt_port_halt(void)    { if(g_task) vTaskSuspend(g_task); }

bool lz_rt_port_join(uint32_t *stack_free)
{
    if(!g_task) return true;
    if(!g_done || eTaskGetState(g_task) != eSuspended) return false;
    lz_rt_port_remove(stack_free);
    return true;
}

void lz_rt_port_remove(uint32_t *stack_free)
{
    *stack_free = uxTaskGetStackHighWaterMark(g_task);
    vTaskDelete(g_task);
    g_task = NULL;
}

uint32_t lz_rt_port_us(void)     { return micros(); }
uint32_t lz_rt_port_random(void) { return esp_random(); }
}
#endif
