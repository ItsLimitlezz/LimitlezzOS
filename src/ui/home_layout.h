/**
 * What is where on Home: pages of 4x2 cells, the 4 dock slots, and what the
 * user hid. Pure data, no LVGL, so --selftest covers it (sim/home_test.c).
 *
 * A place on Home is one number ("at"): 0..3 = dock, then 8 cells per page.
 * A widget sits on its left cell; the other cells it covers are HL_SPAN.
 *
 * Saved in home.cfg, only when editing ends:
 *   LZHOME 1
 *   <page|d|h> <slot> <kind> <id>      h = hidden from Home
 *   end <crc32 of everything above>
 */
#ifndef LZ_HOME_LAYOUT_H
#define LZ_HOME_LAYOUT_H

#include "../services/mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HL_COLS    4
#define HL_CELLS   8                 /* per page */
#define HL_DOCK    4
#define HL_BUILTIN 8                 /* LZ_APPS */
/* every app that can exist, plus room for gaps and widgets. Saved files rely on
 * these limits: do not make them smaller */
#define HL_PAGES   ((HL_BUILTIN + 1 + LZ_MAX_LOCAL_APPS + HL_CELLS - 1) / HL_CELLS + 5)
#define HL_HIDDEN  (HL_BUILTIN + 1 + LZ_MAX_LOCAL_APPS + 4)
#define HL_PLACES  (HL_DOCK + HL_PAGES * HL_CELLS)
#define HL_TEXT_MAX ((HL_PLACES + HL_HIDDEN) * 34 + 32)

typedef enum { HL_EMPTY = 0, HL_APP, HL_LOCAL, HL_WIDGET, HL_SPAN } hl_kind_t;

typedef struct {
    uint8_t kind;                    /* hl_kind_t */
    uint8_t appfs;                   /* HL_LOCAL: lives on /appfs, not on the SD card */
    char    id[24];
} hl_item_t;

typedef struct {
    bool      custom;                /* arranged by the user; false = the built-in layout */
    int       pages;
    hl_item_t cell[HL_PLACES];
    hl_item_t hidden[HL_HIDDEN];
    int       hidden_n;
} hl_t;

/* which apps exist right now */
typedef struct {
    const lz_local_app_t *apps;
    int  n;
    bool sd_ok, appfs_ok;            /* this storage was read: an app missing there is gone.
                                      * false = not mounted (yet), keep its place */
    const char *appfs_root;          /* NULL = none */
    bool developer;                  /* Terminal is only there in developer mode */
} hl_env_t;

static inline int hl_at(int page, int slot) { return HL_DOCK + page * HL_CELLS + slot; }
static inline int hl_page(int at) { return at < HL_DOCK ? -1 : (at - HL_DOCK) / HL_CELLS; }
static inline int hl_slot(int at) { return at < HL_DOCK ? at : (at - HL_DOCK) % HL_CELLS; }
static inline bool hl_is_app(const hl_item_t *it) { return it->kind == HL_APP || it->kind == HL_LOCAL; }

int  hl_width(const hl_item_t *it);                    /* columns it covers */
int  hl_head(const hl_t *l, int at);                   /* the item covering this cell, -1 = empty */
int  hl_find(const hl_t *l, int kind, const char *id); /* -1 = not on Home */
bool hl_page_empty(const hl_t *l, int page);

void hl_default(hl_t *l, const hl_env_t *env);
/* Bring the layout in line with the apps that exist. true = something changed. */
bool hl_reconcile(hl_t *l, const hl_env_t *env);

bool hl_can_remove(const hl_item_t *it);               /* Settings always stays */
/* Where an item lands when dropped at `to` (a widget needs its columns), or -1. */
int  hl_target(const hl_t *l, int from, int to);
/* What was there moves to the freed place or the nearest free one.
 * Returns where the item is now (empty pages go away), -1 = did not fit. */
int  hl_move(hl_t *l, int from, int to);
bool hl_remove(hl_t *l, int at);                       /* apps are only hidden */
int  hl_add(hl_t *l, const hl_item_t *it, int page);   /* first free spot from this page on; -1 = full */
void hl_prune(hl_t *l);                                /* drop empty pages */

int  hl_format(const hl_t *l, char *out, int cap);     /* length, -1 = does not fit */
bool hl_parse(hl_t *l, const char *text, int len);     /* false = damaged, `l` untouched */

typedef enum { HL_LOADED, HL_NO_FILE, HL_DAMAGED, HL_NO_STORAGE } hl_load_t;
hl_load_t hl_load(hl_t *l);                            /* `l` is only changed when HL_LOADED */
bool      hl_save(const hl_t *l);

#ifdef __cplusplus
}
#endif
#endif
