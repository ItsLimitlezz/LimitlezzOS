/* App runtime port for the simulator: a real thread, like on the device, so the
 * tests cover the hand-over between the two sides as well. */
#include "services/app_rt.h"
#include <SDL.h>
#include <stdlib.h>

static SDL_Thread *g_thread;
static SDL_sem *g_sem;
static void (*g_fn)(void);
static int g_done;
int lz_rt_sim_blocks;                /* memory blocks not given back, for the tests */

static int thread_main(void *arg)
{
    (void)arg;
    g_fn();
    __atomic_store_n(&g_done, 1, __ATOMIC_RELEASE);
    return 0;
}

void *lz_rt_port_alloc(size_t n)
{
    void *p = malloc(n);
    if(p) lz_rt_sim_blocks++;
    return p;
}
void lz_rt_port_free(void *p) { if(p) lz_rt_sim_blocks--; free(p); }

bool lz_rt_sim_installing;
uint32_t lz_rt_sim_internal = 117 * 1024;
uint32_t lz_rt_port_internal(uint32_t *largest) { return *largest = lz_rt_sim_internal; }

bool lz_rt_port_run(void (*fn)(void), size_t stack)
{
    (void)stack;                     /* the script's own limit is LZ_RT_STACK_BYTES all the same */
    if(!g_sem) g_sem = SDL_CreateSemaphore(0);
    g_fn = fn;
    g_done = 0;
    g_thread = SDL_CreateThreadWithStackSize(thread_main, "app", 512 * 1024, NULL);
    return g_thread != NULL;
}

void lz_rt_port_wait(void)    { SDL_SemWaitTimeout(g_sem, 100); }
void lz_rt_port_wake(void)    { SDL_SemPost(g_sem); }
void lz_rt_port_breathe(void) { SDL_Delay(0); }

bool lz_rt_port_join(uint32_t *stack_free)
{
    *stack_free = 0;
    if(!g_thread) return true;
    if(!__atomic_load_n(&g_done, __ATOMIC_ACQUIRE)) return false;
    SDL_WaitThread(g_thread, NULL);
    g_thread = NULL;
    return true;
}

uint32_t lz_rt_port_us(void)
{
    return (uint32_t)(SDL_GetPerformanceCounter() * 1000000u / SDL_GetPerformanceFrequency());
}
uint32_t lz_rt_port_random(void) { return (uint32_t)SDL_GetPerformanceCounter() * 2654435761u; }
