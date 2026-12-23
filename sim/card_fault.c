/* see card_fault.h */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE               /* fopencookie */
#endif
#include "card_fault.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

int cf_state, cf_restarts, cf_heal_after, cf_rename_fails;
unsigned cf_flash;
bool cf_flash_on;
unsigned lz_on_card_flash_load(void) { return cf_flash_on ? cf_flash : 0; }
void lz_on_card_flash_save(unsigned files) { cf_flash = files; }
static char g_name[40];
static long g_at;
static int  g_left;               /* opens still to hit */
static bool g_on;

void cf_set(const char *name, long at, int times)
{
    snprintf(g_name, sizeof g_name, "%s", name ? name : "");
    g_at = at;
    g_left = times > 0 ? times : 1 << 30;
    g_on = true;
}

void cf_clear(void) { g_on = false; cf_state = cf_restarts = cf_heal_after = cf_rename_fails = 0; }

int lz_store_card_state(void) { return cf_state; }

bool lz_store_card_restart(void)
{
    cf_restarts++;
    if(cf_heal_after && cf_restarts >= cf_heal_after) { g_on = false; cf_state = 0; }
    return cf_state == 0;
}

static bool hit(const char *path)
{
    size_t p = strlen(path), n = strlen(g_name);
    return g_on && g_left > 0 && p >= n && strcmp(path + p - n, g_name) == 0;
}

int cf_stat(const char *path, struct stat *st)
{
    if(cf_state) { errno = ENOENT; return -1; }          /* no card: nothing is mounted */
    if(hit(path) && g_at < 0) { errno = EIO; return -1; }
    return stat(path, st);
}

/* FAT refuses to rename over an existing file, unlike this computer */
int cf_rename(const char *from, const char *to)
{
    struct stat st;
    if(cf_state) { errno = ENOENT; return -1; }
    if(cf_rename_fails > 0) { cf_rename_fails--; errno = EIO; return -1; }
    if(stat(to, &st) == 0) { errno = EEXIST; return -1; }
    return rename(from, to);
}

#ifndef _WIN32
typedef struct { FILE *f; long left; } cut_t;

static int cut_close(void *c)
{
    int r = fclose(((cut_t *)c)->f);
    free(c);
    return r;
}

static int cut_get(cut_t *c, char *buf, int n)
{
    if(c->left <= 0) { errno = EIO; return -1; }
    int got = (int)fread(buf, 1, (size_t)(n < c->left ? n : c->left), c->f);
    c->left -= got;
    return got;
}
#ifdef __APPLE__
static int cut_read(void *c, char *buf, int n) { return cut_get((cut_t *)c, buf, n); }
#else
static ssize_t cut_read(void *c, char *buf, size_t n) { return cut_get((cut_t *)c, buf, (int)n); }
#endif
#endif

FILE *cf_fopen(const char *path, const char *mode)
{
    if(cf_state) { errno = ENOENT; return NULL; }
    FILE *f;
    if(mode[0] != 'r' || !hit(path)) return fopen(path, mode);
    if(!(f = fopen(path, mode))) return NULL;             /* not there: no fault to show */
    g_left--;
    if(g_at < 0) { fclose(f); errno = EIO; return NULL; }
#ifdef _WIN32
    return f;
#else
    cut_t *c = malloc(sizeof *c);
    c->f = f;
    c->left = g_at;
#ifdef __APPLE__
    return funopen(c, cut_read, NULL, NULL, cut_close);
#else
    return fopencookie(c, "r", (cookie_io_functions_t){ .read = cut_read, .close = cut_close });
#endif
#endif
}
