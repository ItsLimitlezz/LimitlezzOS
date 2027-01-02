/**
 * App Store on the desktop: a thread and plain sockets. No TLS, so it can only
 * talk to `scripts/appstore.py serve`.
 *
 * For tests (tests/test_appstore.py):
 *   LZ_STORE_CUT=n    the power goes at the n-th step on the card (exit code 77)
 *   LZ_STORE_FREE=n   pretend that many bytes are free; -1 = not known
 *   LZ_STORE_SLOW=n   n ms per step
 *   LZ_STORE_FAST=1   do not wait between tries
 */
#include "services/appstore_port.h"
#include "services/appstore_store.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>
#endif

const sim_net_t *sim_net;

static void (*g_fn)(void *);
static SDL_threadID g_task;
static long g_steps, g_cut, g_slow;

static long env(const char *name) { const char *v = getenv(name); return v ? atol(v) : 0; }

/* from here on this thread is the one that counts steps */
void sim_store_begin(void)
{
    g_task = SDL_ThreadID();
    g_steps = 0;
    g_cut = env("LZ_STORE_CUT");
    g_slow = env("LZ_STORE_SLOW");
    lz_store_set_breathe(lz_port_breathe);
}

static int task_main(void *arg)
{
    sim_store_begin();
    g_fn(arg);
    if(getenv("LZ_STORE_CUT")) fprintf(stderr, "steps %ld\n", g_steps);
    return 0;
}

bool lz_port_run(void (*fn)(void *), void *arg)
{
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    g_fn = fn;
    SDL_Thread *t = SDL_CreateThread(task_main, "appstore", arg);
    if(t) SDL_DetachThread(t);
    return t != NULL;
}

bool lz_port_memory_ok(void) { return true; }

void lz_port_breathe(void)
{
    if(SDL_ThreadID() != g_task) return;
    if(++g_steps == g_cut) _exit(77);
    if(g_slow) SDL_Delay((Uint32)g_slow);
}

void lz_port_sleep(uint32_t ms) { SDL_Delay(getenv("LZ_STORE_FAST") ? 1 : ms); }
void lz_port_stats(uint32_t *stack_left, uint32_t *heap_min) { *stack_left = *heap_min = 0; }

int lz_port_room(uint64_t *bytes)
{
    long n = getenv("LZ_STORE_FREE") ? env("LZ_STORE_FREE") : 1L << 30;
    *bytes = (uint64_t)n;
    return n < 0 ? LZ_ROOM_UNKNOWN : LZ_ROOM_KNOWN;
}

bool lz_net_online(void) { return true; }

#ifdef _WIN32
void *lz_net_open(const char *host, uint16_t port, bool tls, int *result)
{
    if(sim_net) return sim_net->dial(host, port, tls, result);
    (void)host; (void)port; (void)tls;
    *result = LZ_NET_UNREACHABLE;
    return NULL;
}
bool lz_net_send(void *net, const char *data, int len) { return sim_net && sim_net->say(net, data, len); }
int  lz_net_recv(void *net, uint8_t *buf, int cap) { return sim_net ? sim_net->hear(net, buf, cap) : LZ_NET_LOST; }
void lz_net_close(void *net) { (void)net; }
#else
void *lz_net_open(const char *host, uint16_t port, bool tls, int *result)
{
    *result = LZ_NET_UNREACHABLE;
    if(sim_net) return sim_net->dial(host, port, tls, result);
    if(tls) return NULL;
    char service[8];
    snprintf(service, sizeof service, "%u", port);
    struct addrinfo hint = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *a;
    if(getaddrinfo(host, service, &hint, &a) != 0) return NULL;
    int fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
    bool ok = fd >= 0 && connect(fd, a->ai_addr, a->ai_addrlen) == 0;
    freeaddrinfo(a);
    if(!ok) { if(fd >= 0) close(fd); return NULL; }
    struct timeval tv = { 0, 200000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    *result = LZ_NET_OK;
    return (void *)(intptr_t)(fd + 1);
}
static int sock(void *net) { return (int)(intptr_t)net - 1; }
bool lz_net_send(void *net, const char *data, int len)
{
    return sim_net ? sim_net->say(net, data, len) : send(sock(net), data, (size_t)len, 0) == len;
}
int lz_net_recv(void *net, uint8_t *buf, int cap)
{
    if(sim_net) return sim_net->hear(net, buf, cap);
    ssize_t n = recv(sock(net), buf, (size_t)cap, 0);
    if(n >= 0) return (int)n;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? LZ_NET_WAIT : LZ_NET_LOST;
}
void lz_net_close(void *net) { if(!sim_net) close(sock(net)); }
#endif
