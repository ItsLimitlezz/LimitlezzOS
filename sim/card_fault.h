/* A failing SD card for the simulator: store.c is built against these instead of
 * the plain file functions. Without a fault set they only pass through. */
#pragma once
#include <stdbool.h>
#include <stdio.h>
#include <sys/stat.h>

/* Reading a file whose name ends in `name` (NULL = every file) fails after `at`
 * bytes; -1 = it cannot even be opened. `times` opens are hit, 0 = all of them. */
void cf_set(const char *name, long at, int times);
void cf_clear(void);
extern int cf_state;          /* what lz_store_card_state() answers */
extern int cf_restarts;       /* how often the store asked for a card restart */
extern int cf_heal_after;     /* restarts until the fault goes away, 0 = never */

extern int cf_rename_fails;   /* so many renames fail, but the card is fine otherwise */
extern unsigned cf_flash;     /* what the device keeps in flash, see lz_on_card_flash_load() */
extern bool cf_flash_on;      /* off: as if nothing was ever kept there */

FILE *cf_fopen(const char *path, const char *mode);
int   cf_stat(const char *path, struct stat *st);
int   cf_rename(const char *from, const char *to);

#ifdef CF_REPLACE
#define fopen(p, m)  cf_fopen(p, m)
#define stat(p, b)   cf_stat(p, b)
#define rename(a, b) cf_rename(a, b)
#endif
