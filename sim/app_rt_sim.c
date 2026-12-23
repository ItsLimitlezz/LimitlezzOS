/* App runtime port for the simulator: a real thread, like on the device, so the
 * tests cover the hand-over between the two sides as well. */
#include "services/app_rt.h"
#include <SDL.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#endif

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
int lz_rt_sim_shared;
void lz_rt_port_share(void)   { lz_rt_sim_shared++; }

/* A thread cannot be deleted from outside, but it can be made to sleep for ever; its
 * own stack stays behind. */
#ifdef _WIN32
uint32_t lz_rt_sim_cpu_us(void)
{
    FILETIME a, b, k, u;
    GetThreadTimes(GetCurrentThread(), &a, &b, &k, &u);
    return u.dwLowDateTime / 10;
}
void lz_rt_port_halt(void)
{
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME, FALSE, (DWORD)SDL_GetThreadID(g_thread));
    if(h) { SuspendThread(h); CloseHandle(h); }
}
#else
uint32_t lz_rt_sim_cpu_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (uint32_t)(t.tv_sec * 1000000 + t.tv_nsec / 1000);
}
static void sleep_for_ever(int sig) { (void)sig; for(;;) pause(); }
void lz_rt_port_halt(void)
{
    signal(SIGUSR2, sleep_for_ever);
    pthread_kill((pthread_t)SDL_GetThreadID(g_thread), SIGUSR2);
}
#endif
void lz_rt_port_remove(uint32_t *stack_free)
{
    *stack_free = 0;
    SDL_DetachThread(g_thread);
    g_thread = NULL;
}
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
