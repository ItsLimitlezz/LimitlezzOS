/* A failing SD card for the simulator: the store, the App Store and the app runtime
 * are built against these instead of the plain file functions. Without a fault set
 * they only pass through. */
#pragma once
#include <dirent.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

/* Reading a file whose name ends in `name` (NULL = every file) fails after `at`
 * bytes; -1 = it cannot even be opened. `times` opens are hit, 0 = all of them. */
void cf_set(const char *name, long at, int times);
void cf_clear(void);          /* the card is in and works */
extern int cf_state;          /* what lz_store_card_state() answers */
extern int cf_restarts;       /* how often the store asked for a card restart */
extern int cf_heal_after;     /* restarts until the fault goes away, 0 = never */

extern int cf_rename_fails;   /* so many renames fail, but the card is fine otherwise */
extern bool cf_full;          /* no room: half of what is written still fits */
extern unsigned cf_flash;     /* what the device keeps in flash, see lz_on_card_flash_load() */
extern bool cf_flash_on;      /* off: as if nothing was ever kept there */

/* ---- something happens at the n-th access from here on ----
 * One call is one access; reading or writing a file is one per sector. A plan only
 * counts what it can hit, so n = 1, 2, 3... until cf_plan_hit() says false tries all. */
enum {
    CF_NONE,
    CF_COUNT,       /* nothing: count all of them */
    CF_READ,        /* one that only reads fails, once */
    CF_READS,       /* and so do all later ones, while writing works */
    CF_WRITE,       /* one that changes something fails, once */
    CF_LATE,        /* one is done, but reports an error */
    CF_PULL,        /* the card is out. cf_insert(), or cf_clear() */
    CF_HALF,        /* a rename of a folder fails half way: it has both names (Unix only) */
    CF_CALL,        /* cf_hook() is called before it */
    CF_HOLD,        /* not on this thread: it waits until cf_release() */
};
void cf_plan(int what, int at);
bool cf_plan_hit(void);
int  cf_accesses(void);
extern void (*cf_hook)(void);
bool cf_holding(void);
void cf_release(void);
void cf_insert(void);         /* the card is back: works again, but files from before are lost */

/* What would crash the device or write to a wrong file: the card started again with a
 * file or folder open or in use, or a file used that was open then. */
extern int  cf_broken;
extern char cf_broken_why[120];
extern int  cf_restart_ms;    /* how long a restart takes */
int  cf_open_files(void);

FILE *cf_fopen(const char *path, const char *mode);
int   cf_stat(const char *path, struct stat *st);
int   cf_rename(const char *from, const char *to);
int   cf_remove(const char *path);
int   cf_open(const char *path, int flags, ...);
int   cf_close(int fd);
int   cf_read(int fd, void *buf, unsigned n);
int   cf_write(int fd, const void *buf, unsigned n);
long  cf_lseek(int fd, long off, int whence);
int   cf_fsync(int fd);
DIR  *cf_opendir(const char *path);
struct dirent *cf_readdir(DIR *d);
int   cf_closedir(DIR *d);
int   cf_mkdir(const char *path, int mode);
int   cf_rmdir(const char *path);
int   cf_truncate(const char *path, long size);

#ifdef CF_REPLACE
#define fopen(p, m)     cf_fopen(p, m)
#define stat(p, b)      cf_stat(p, b)
#define rename(a, b)    cf_rename(a, b)
#define remove(p)       cf_remove(p)
#define open(...)       cf_open(__VA_ARGS__)
#define close(f)        cf_close(f)
#define read(f, b, n)   cf_read(f, b, n)
#define write(f, b, n)  cf_write(f, b, n)
#define lseek(f, o, w)  cf_lseek(f, o, w)
#define opendir(p)      cf_opendir(p)
#define readdir(d)      cf_readdir(d)
#define closedir(d)     cf_closedir(d)
#ifndef _WIN32
#define fsync(f)        cf_fsync(f)
#define mkdir(p, m)     cf_mkdir(p, m)
#define rmdir(p)        cf_rmdir(p)
#define truncate(p, n)  cf_truncate(p, n)
#endif
#endif
