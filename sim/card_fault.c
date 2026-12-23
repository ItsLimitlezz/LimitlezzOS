/* see card_fault.h */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE               /* fopencookie */
#endif
#include "card_fault.h"
#include "services/mesh.h"
#include <SDL.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

int cf_state, cf_restarts, cf_heal_after, cf_rename_fails;
unsigned cf_flash;
bool cf_flash_on, cf_full;
unsigned lz_on_card_flash_load(void) { return cf_flash_on ? cf_flash : 0; }
void lz_on_card_flash_save(unsigned files) { cf_flash = files; }
static char g_name[40];
static long g_at;
static int  g_left;               /* opens still to hit */
static bool g_on;

int  cf_broken, cf_restart_ms;
char cf_broken_why[120];
void (*cf_hook)(void);

#define SECTOR 512

typedef struct {
    bool used, bad;               /* bad: an error stays with the file, as in FatFs */
    int  fd;                      /* -1 = a folder */
    DIR *dir;
    int  mount, plug;             /* the card was started and put in so often when it was opened */
    long left;                    /* cf_set(): bytes until it fails, -1 = never */
    long sector;                  /* the one FatFs has in memory */
    bool writes;
    char name[32];
} open_t;
static open_t g_files[64];
static int  g_mount, g_plug;
static bool g_out;                /* pulled */
static int  g_gone;               /* what a failed restart left */
static int  g_inside;             /* calls that run, or wait for their turn */
static bool g_starting;           /* the card is being started again */

static int  g_plan, g_plan_at, g_n;
static bool g_hit;
static SDL_threadID g_planner;
static int  g_held;               /* 1 = a thread waits at its access */

#ifndef _WIN32
/* Second names of folders (CF_HALF). On FAT both lead to the folder itself; here one is a
 * link, which has to follow when the folder is moved. */
static struct { char link[PATH_MAX], to[PATH_MAX]; } g_twin[4];
static int g_twins;
#endif

/* The lock is our own: the thread sanitizer does not know SDL's. Waiting for it must not
 * change errno, or a file that is not there looks like a card that fails. */
static bool g_locked;
static void lock(void)
{
    int e = errno;
    while(__atomic_test_and_set(&g_locked, __ATOMIC_ACQUIRE)) SDL_Delay(0);
    errno = e;
}
static void unlock(void) { __atomic_clear(&g_locked, __ATOMIC_RELEASE); }

void cf_set(const char *name, long at, int times)
{
    lock();
    snprintf(g_name, sizeof g_name, "%s", name ? name : "");
    g_at = at;
    g_left = times > 0 ? times : 1 << 30;
    g_on = true;
    unlock();
}

void cf_clear(void)
{
    lock();
    if(g_out) g_plug++;
    g_on = g_out = cf_full = false;
    cf_state = cf_restarts = cf_heal_after = cf_rename_fails = g_gone = 0;
    g_plan = CF_NONE;
    unlock();
    cf_release();
}

void cf_plan(int what, int at)
{
    lock();
#ifndef _WIN32
    g_twins = 0;
#endif
    g_plan = what;
    g_plan_at = at;
    g_n = 0;
    g_hit = false;
    g_planner = SDL_ThreadID();
    unlock();
}
bool cf_plan_hit(void)   { lock(); bool h = g_hit; unlock(); return h; }
int  cf_accesses(void)   { lock(); int n = g_n; unlock(); return n; }
bool cf_holding(void)    { return __atomic_load_n(&g_held, __ATOMIC_ACQUIRE) == 1; }
void cf_release(void)    { __atomic_store_n(&g_held, 0, __ATOMIC_RELEASE); }
void cf_insert(void)     { lock(); if(g_out) g_plug++; g_out = false; g_plan = CF_NONE; unlock(); }

int cf_open_files(void)
{
    lock();
    int n = 0;
    for(size_t i = 0; i < sizeof g_files / sizeof g_files[0]; i++) n += g_files[i].used;
    unlock();
    return n;
}

static void broken(const char *what, const char *name)
{
    if(!cf_broken++) snprintf(cf_broken_why, sizeof cf_broken_why, "%s: %s", what, name);
}

int lz_store_card_state(void)
{
    lock();
    int s = cf_state ? cf_state : g_gone;
    unlock();
    return s;
}

/* As on the device, this frees everything FatFs has: also what is still open. */
bool lz_store_card_restart(void)
{
    lock();
    cf_restarts++;
    for(size_t i = 0; i < sizeof g_files / sizeof g_files[0]; i++)
        if(g_files[i].used && g_files[i].mount == g_mount) broken("card started again with a file open", g_files[i].name);
    if(__atomic_load_n(&g_inside, __ATOMIC_ACQUIRE)) broken("card started again during a call", "");
    g_mount++;
    g_starting = true;
    unlock();
    if(cf_restart_ms) SDL_Delay((Uint32)cf_restart_ms);
    lock();
    g_starting = false;
    if(cf_heal_after && cf_restarts >= cf_heal_after) { g_on = false; cf_state = 0; }
    g_gone = g_out ? LZ_CARD_GONE : 0;
    bool ok = !cf_state && !g_gone;
    unlock();
    return ok;
}

static bool hit(const char *path)
{
    size_t p = strlen(path), n = strlen(g_name);
    return g_on && g_left > 0 && p >= n && strcmp(path + p - n, g_name) == 0;
}

/* ---- one access ---- */

enum { READS = 0, WRITES = 1, HALVES = 2 };
enum { HALF = -1, LATE = -2 };              /* not an error yet: do it half, or do it and report one */

static int plan_step(int how)               /* locked; 0, the error, or one of these */
{
    bool can = g_plan == CF_READ || g_plan == CF_READS ? how == READS :
               g_plan == CF_WRITE || g_plan == CF_LATE ? how != READS : g_plan == CF_HALF ? how == HALVES :
               g_plan == CF_HOLD ? SDL_ThreadID() != g_planner : g_plan != CF_NONE;
    if(!can) return 0;
    g_n++;
    if(g_plan == CF_COUNT || g_n < g_plan_at || (g_n > g_plan_at && g_plan != CF_READS)) return 0;
    g_hit = true;
    switch(g_plan) {
        case CF_READ: case CF_READS: case CF_WRITE: return EIO;
        case CF_PULL: g_out = true; return 0;
        case CF_HALF: return HALF;
        case CF_LATE: return LATE;
        case CF_CALL: {
            int n = g_n;
            g_plan = CF_NONE;               /* not again from inside */
            unlock();
            if(cf_hook) cf_hook();
            lock();
            g_plan = CF_CALL;
            g_n = n;
            return 0; }
        case CF_HOLD:
            __atomic_store_n(&g_held, 1, __ATOMIC_RELEASE);
            unlock();
            while(cf_holding()) SDL_Delay(1);
            lock();
            return 0;
    }
    return 0;
}

/* Before the call. 0 = go on, with the lock (and HALF or LATE); else the error, without
 * it. `f` = NULL: a path. */
static int enter(int how, open_t *f, const char *name)
{
    lock();
    int e = plan_step(how), odd = e < 0 ? e : 0;
    if(odd) e = 0;
    if(g_starting) broken("card used while it is started", name);
    unlock();
    __atomic_add_fetch(&g_inside, 1, __ATOMIC_ACQ_REL);
    lock();
    if(!e && (cf_state || g_gone)) e = f ? EBADF : ENOENT;         /* nothing is mounted */
    if(f && f->mount != g_mount) { broken("file from before the restart used", f->name); e = EBADF; }
    if(!e && g_out) e = f ? EIO : ENODEV;
    if(!e && f && f->plug != g_plug) e = EBADF;
    if(!e && f && f->bad) e = EIO;
    if(e > 0) {
        if(f) f->bad = true;
        unlock();
        __atomic_sub_fetch(&g_inside, 1, __ATOMIC_ACQ_REL);
    }
    return e ? e : odd;
}

static void leave(void)
{
    int e = errno;
    unlock();
    __atomic_sub_fetch(&g_inside, 1, __ATOMIC_ACQ_REL);
    errno = e;
}

/* after a change: what it returns */
static int done(int e, int r)
{
    if(!r && e == LATE) { r = -1; errno = EIO; }
    leave();
    return r;
}

static open_t *add(int fd, DIR *d, const char *path)           /* locked */
{
    for(size_t i = 0; i < sizeof g_files / sizeof g_files[0]; i++) {
        open_t *f = &g_files[i];
        if(f->used) continue;
        const char *s = strrchr(path, '/');
        memset(f, 0, sizeof *f);
        f->used = true;
        f->fd = fd;
        f->dir = d;
        f->mount = g_mount;
        f->plug = g_plug;
        f->left = f->sector = -1;
        snprintf(f->name, sizeof f->name, "%s", s ? s + 1 : path);
        return f;
    }
    broken("too many files open", path);
    return NULL;
}

static open_t *of_fd(int fd)
{
    lock();
    open_t *r = NULL;
    for(size_t i = 0; i < sizeof g_files / sizeof g_files[0] && !r; i++)
        if(g_files[i].used && !g_files[i].dir && g_files[i].fd == fd) r = &g_files[i];
    unlock();
    return r;
}

static open_t *of_dir(DIR *d)
{
    lock();
    open_t *r = NULL;
    for(size_t i = 0; i < sizeof g_files / sizeof g_files[0] && !r; i++)
        if(g_files[i].used && g_files[i].dir == d) r = &g_files[i];
    unlock();
    return r;
}

/* ---- paths ---- */

#define FAIL(e, r) do { errno = (e); return (r); } while(0)

int cf_stat(const char *path, struct stat *st)
{
    int e = enter(READS, NULL, path);
    if(e) FAIL(e, -1);
    int r = -1;
    if(hit(path) && g_at < 0) errno = EIO;
    else r = stat(path, st);
    leave();
    return r;
}

#ifndef _WIN32
/* of the name itself, also when it is a link */
static bool full_path(const char *path, char out[PATH_MAX])
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", path);
    char *s = strrchr(dir, '/');
    if(s) *s = 0;
    if(!realpath(s ? dir : ".", out)) return false;
    size_t n = strlen(out);
    snprintf(out + n, PATH_MAX - n, "/%s", s ? s + 1 : path);
    return true;
}

static bool below(char *path, const char *a, const char *b)      /* a folder went from a to b */
{
    size_t n = strlen(a);
    char now[2 * PATH_MAX];
    if(strncmp(path, a, n) != 0 || (path[n] && path[n] != '/')) return false;
    snprintf(now, sizeof now, "%s%s", b, path + n);
    snprintf(path, PATH_MAX, "%s", now);
    return true;
}

static void twins_follow(const char *a, const char *b)
{
    for(int i = 0; i < g_twins; i++) {
        below(g_twin[i].link, a, b);
        if(!below(g_twin[i].to, a, b)) continue;
        unlink(g_twin[i].link);
        symlink(g_twin[i].to, g_twin[i].link);
    }
}
#endif

/* FAT refuses to rename over an existing file, unlike this computer */
int cf_rename(const char *from, const char *to)
{
    struct stat st;
#ifndef _WIN32
    int e = enter(stat(from, &st) == 0 && S_ISDIR(st.st_mode) ? HALVES : WRITES, NULL, from);
#else
    int e = enter(WRITES, NULL, from);
#endif
    if(e > 0) FAIL(e, -1);
    int r = -1;
    if(cf_rename_fails > 0) { cf_rename_fails--; errno = EIO; }
    else if(stat(to, &st) == 0) errno = EEXIST;
    else {
#ifndef _WIN32
        char a[PATH_MAX], b[PATH_MAX];
        bool named = full_path(from, a) && full_path(to, b);
        r = rename(from, to);
        if(!r && named) twins_follow(a, b);
        if(!r && e == HALF) {                 /* both names lead to the same folder */
            r = -1;
            if(named && g_twins < 4) {
                snprintf(g_twin[g_twins].link, PATH_MAX, "%s", a);
                snprintf(g_twin[g_twins++].to, PATH_MAX, "%s", b);
                symlink(b, a);
            }
            errno = EIO;
        }
#else
        r = rename(from, to);
#endif
    }
    return done(e, r);
}

int cf_remove(const char *path)
{
    int e = enter(WRITES, NULL, path);
    if(e > 0) FAIL(e, -1);
    return done(e, remove(path));
}

#ifndef _WIN32
int cf_mkdir(const char *path, int mode)
{
    int e = enter(WRITES, NULL, path);
    if(e > 0) FAIL(e, -1);
    return done(e, mkdir(path, (mode_t)mode));
}
int cf_rmdir(const char *path)
{
    int e = enter(WRITES, NULL, path), n = 0;
    if(e > 0) FAIL(e, -1);
    struct stat st;
    if(lstat(path, &st) != 0 || !S_ISLNK(st.st_mode)) return done(e, rmdir(path));
    DIR *d = opendir(path);                   /* the second name of a folder: an empty one can go */
    while(d && readdir(d)) n++;
    if(d) closedir(d);
    if(n > 2) errno = ENOTEMPTY;
    return done(e, n > 2 ? -1 : unlink(path));
}
int cf_truncate(const char *path, long size)
{
    int e = enter(WRITES, NULL, path);
    if(e > 0) FAIL(e, -1);
    return done(e, truncate(path, (off_t)size));
}
#endif

/* ---- folders ---- */

DIR *cf_opendir(const char *path)
{
    int e = enter(READS, NULL, path);
    if(e) FAIL(e, NULL);
    DIR *d = opendir(path);
    if(d) add(-1, d, path);
    leave();
    return d;
}

struct dirent *cf_readdir(DIR *d)
{
    open_t *f = of_dir(d);
    if(!f) return readdir(d);
    int was = errno, e = enter(READS, f, f->name);
    if(e) FAIL(e, NULL);
    struct dirent *r = readdir(d);
    if(!r) errno = was;                       /* the end is no error, and does not touch errno */
    leave();
    return r;
}

int cf_closedir(DIR *d)
{
    open_t *f = of_dir(d);
    lock();
    if(f) {
        if(f->mount != g_mount) broken("folder from before the restart closed", f->name);
        f->used = false;
    }
    unlock();
    return closedir(d);
}

/* ---- files ---- */

int cf_open(const char *path, int flags, ...)
{
    int mode = 0644;
    if(flags & O_CREAT) {
        va_list a;
        va_start(a, flags);
        mode = va_arg(a, int);
        va_end(a);
    }
#ifndef _WIN32
    bool writes = (flags & O_ACCMODE) != O_RDONLY, reads = (flags & O_ACCMODE) != O_WRONLY;
#else
    bool writes = (flags & (O_WRONLY | O_RDWR)) != 0, reads = !(flags & O_WRONLY);
#endif
    int e = enter(writes ? WRITES : READS, NULL, path);
    if(e > 0) FAIL(e, -1);
    int fd = open(path, flags, mode);
    bool cut = fd >= 0 && reads && !(flags & O_CREAT) && hit(path);
    if(cut) g_left--;
    if((cut && g_at < 0) || (fd >= 0 && e == LATE)) { close(fd); fd = -1; errno = EIO; }
    open_t *f = fd >= 0 ? add(fd, NULL, path) : NULL;
    if(f) f->writes = writes;
    if(f && cut) f->left = g_at;
    leave();
    return fd;
}

/* does this go past the sector that is in memory? */
static bool other_sector(open_t *f, int fd, unsigned n)
{
    long at = (long)lseek(fd, 0, SEEK_CUR), last = (at + (long)n - (n > 0)) / SECTOR;
    bool r = at / SECTOR != f->sector || last != f->sector;
    f->sector = last;
    return r;
}

int cf_read(int fd, void *buf, unsigned n)
{
    open_t *f = of_fd(fd);
    if(!f) return (int)read(fd, buf, n);
    lock();
    bool card = other_sector(f, fd, n) || g_out || f->bad || f->mount != g_mount || f->plug != g_plug;
    unlock();
    if(card) {
        int e = enter(READS, f, f->name);
        if(e) FAIL(e, -1);
    } else lock();
    int r;
    if(f->left == 0) { errno = EIO; r = -1; }
    else {
        if(f->left > 0 && (long)n > f->left) n = (unsigned)f->left;
        r = (int)read(fd, buf, n);
        if(f->left > 0 && r > 0) f->left -= r;
    }
    if(card) leave(); else unlock();
    return r;
}

int cf_write(int fd, const void *buf, unsigned n)
{
    open_t *f = of_fd(fd);
    if(!f) return (int)write(fd, buf, n);
    int e = enter(WRITES, f, f->name);
    if(e > 0) FAIL(e, -1);
    int r = (int)write(fd, buf, cf_full ? n / 2 : n);
    if(cf_full) { r = -1; errno = ENOSPC; }
    if(e == LATE) { r = -1; f->bad = true; errno = EIO; }
    leave();
    return r;
}

long cf_lseek(int fd, long off, int whence)
{
    open_t *f = of_fd(fd);
    if(!f) return (long)lseek(fd, off, whence);
    int e = enter(READS, f, f->name);
    if(e) FAIL(e, -1);
    long r = (long)lseek(fd, off, whence);
    leave();
    return r;
}

int cf_fsync(int fd)
{
    open_t *f = of_fd(fd);
    if(f) {
        int e = enter(WRITES, f, f->name);
        if(e > 0) FAIL(e, -1);
        return done(e, 0);                     /* nothing to wait for on this computer */
    }
    return 0;
}

/* frees the handle also when it fails */
int cf_close(int fd)
{
    open_t *f = of_fd(fd);
    if(!f) return close(fd);
    int e = 0;
    if(f->writes) {
        e = enter(WRITES, f, f->name);
        if(e <= 0) leave();
        if(e < 0) e = EIO;
    } else {
        lock();
        if(f->mount != g_mount) broken("file from before the restart closed", f->name);
        unlock();
    }
    lock();
    f->used = false;
    int r = close(fd);
    unlock();
    if(e) FAIL(e, -1);
    return r;
}

#ifdef _WIN32
FILE *cf_fopen(const char *path, const char *mode)             /* the fault is only at the opening */
{
    int e = enter(mode[0] == 'r' ? READS : WRITES, NULL, path);
    if(e) FAIL(e, NULL);
    FILE *f = fopen(path, mode);
    if(f && mode[0] == 'r' && hit(path)) {
        g_left--;
        if(g_at < 0) { fclose(f); f = NULL; errno = EIO; }
    }
    leave();
    return f;
}
#else

#define FD(c) ((int)(intptr_t)(c))
#ifdef __APPLE__
static int    c_read(void *c, char *b, int n)            { return cf_read(FD(c), b, (unsigned)n); }
static int    c_write(void *c, const char *b, int n)     { return cf_write(FD(c), b, (unsigned)n); }
static fpos_t c_seek(void *c, fpos_t o, int w)           { return cf_lseek(FD(c), (long)o, w); }
#else
static ssize_t c_read(void *c, char *b, size_t n)        { return cf_read(FD(c), b, (unsigned)n); }
static ssize_t c_write(void *c, const char *b, size_t n) { int r = cf_write(FD(c), b, (unsigned)n); return r < 0 ? 0 : r; }
static int     c_seek(void *c, off64_t *o, int w)
{
    long r = cf_lseek(FD(c), (long)*o, w);
    if(r < 0) return -1;
    *o = r;
    return 0;
}
#endif
static int c_close(void *c) { return cf_close(FD(c)); }

FILE *cf_fopen(const char *path, const char *mode)
{
    bool plus = strchr(mode, '+') != NULL;
    int flags = mode[0] == 'r' ? (plus ? O_RDWR : O_RDONLY) :
                (plus ? O_RDWR : O_WRONLY) | O_CREAT | (mode[0] == 'w' ? O_TRUNC : O_APPEND);
    int fd = cf_open(path, flags, 0666);
    if(fd < 0) return NULL;
    if(flags & O_APPEND) lseek(fd, 0, SEEK_END);           /* as fopen() does it */
    void *c = (void *)(intptr_t)fd;
#ifdef __APPLE__
    FILE *f = funopen(c, flags & O_WRONLY ? NULL : c_read, (flags & O_ACCMODE) == O_RDONLY ? NULL : c_write, c_seek, c_close);
#else
    FILE *f = fopencookie(c, mode, (cookie_io_functions_t){ .read = c_read, .write = c_write, .seek = c_seek, .close = c_close });
#endif
    if(!f) cf_close(fd);
    return f;
}
#endif
