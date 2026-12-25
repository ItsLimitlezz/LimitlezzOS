/* Home: pages of 4x2 cells (apps and widgets) above a dock, and the edit mode
 * that rearranges them. What is where lives in home_layout.c, widgets in widgets.c.
 *
 * Focus indices: 0..7 = cells of the page on screen, 8..11 = dock,
 * 12 / 13 = "Add" and "Done" while editing. A widget has the index of its left cell.
 *
 * Nothing here rebuilds the screen for a focus step, a page flip or a move: the
 * neighbour pages are built while nothing else happens, then only shift. */
#include "../ui.h"
#include "../lq/lq.h"
#include "../home_layout.h"
#include "../widgets.h"
#include "../scroller.h"
#include "../../services/appstore.h"
#include "../../services/debug_trace.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef LZ_TARGET_TDECK
#include "esp_heap_caps.h"
#endif

#define F_DOCK LZ_HOME_FOCUS         /* 8 */
#define F_ADD  12
#define F_DONE 13

/* the pages live in this strip; everything else on Home stands still */
#define VIEW_Y 26
#define VIEW_H 140
#define BAR_H  27                    /* edit bar: also where a thing is dropped to remove it */
#define DOCK_Y 179

#define TO_NONE   (-1)
#define TO_REMOVE (-2)
#define ROW_BAR   (-1)               /* rows: bar, 0, 1, dock */
#define ROW_DOCK  2

typedef struct {
    lv_obj_t *box;                   /* NULL = free slot */
    int       page;
    lv_obj_t *cell[HL_CELLS];
    uint32_t  ver[HL_CELLS];         /* version() when it was drawn */
} page_t;

static struct {
    hl_t *l;
    bool  loaded;                    /* the saved layout was read, or there is none */
    bool  dirty;                     /* changed since then */
    bool  save_failed;               /* told the user once; the next Done leaves */
    int   local_n;                   /* apps in lz_app_lists()->apps */
    unsigned visit;

    bool  edit, picker, picker_full;
    int   carry;                     /* place of the item being moved, -1 = none */
    int   to;                        /* where it would land, TO_REMOVE or TO_NONE */
    int   grab;                      /* long press: carry this one when the finger is seen again */
    uint32_t grab_ms;

    /* objects of the screen on the panel; all gone when `view` is NULL */
    lv_obj_t *root, *view, *dots, *dock, *dock_cell[HL_DOCK], *bar, *btn[2], *ghost, *mark;
    uint32_t  dock_ver[HL_DOCK];
    page_t    pg[4];                 /* this page, its neighbours, and the one under the finger */
    int       off;                   /* px the pages are shifted, 0 = at rest */
    int       turn;                  /* the glide after a swipe ends with this page flip: -1, 0, 1 */
    uint32_t  built_ms;
    bool      no_follow;             /* dragging pages turned out too slow here: flip at once */
    lq_look_t follow_look;
} H = { .carry = -1, .grab = -1 };

/* the finger on Home */
static struct {
    bool down, swipe, dead, carry;
    int  at, page;                   /* what is under it */
    lv_point_t p0;
    int  last_x, steps, slow;
    uint32_t last_ms, edge_ms;
    float v;                         /* px per ms */
} T;

bool lz_home_editing(void) { return H.edit; }

/* ===== items ===== */

static lz_view_t app_view(const char *id)
{
    if(strcmp(id, "messages") == 0) return LZ_V_MESSAGES;
    if(strcmp(id, "meshtastic") == 0) return LZ_V_MESHTASTIC;
    if(strcmp(id, "meshcore") == 0) return LZ_V_MESHCORE;
    if(strcmp(id, "contacts") == 0) return LZ_V_CONTACTS;
    if(strcmp(id, "appstore") == 0) return LZ_V_APPSTORE;
    if(strcmp(id, "terminal") == 0) return LZ_V_TERMINAL;
    if(strcmp(id, "files") == 0) return LZ_V_FILES;
    return LZ_V_SETTINGS;
}

static const lz_app_t *builtin(const char *id)
{
    for(int i = 0; i < HL_BUILTIN; i++) if(strcmp(LZ_APPS[i].id, id) == 0) return &LZ_APPS[i];
    return &LZ_APPS[HL_BUILTIN - 1];
}

static const lz_local_app_t *local_app(const char *id)
{
    const lz_local_app_t *a = lz_app_lists()->apps;
    for(int i = 0; i < H.local_n; i++) if(strcmp(a[i].id, id) == 0) return &a[i];
    return NULL;                     /* its storage is not there (yet) */
}

/* apps not usable in this beta are grayed out and inert */
static bool enabled(const hl_item_t *it)
{
    if(it->kind == HL_APP && strcmp(it->id, "meshcore") == 0) return LZ_MESHCORE_ENABLED;
    if(it->kind == HL_LOCAL) return local_app(it->id) != NULL;
    return it->kind != HL_EMPTY && it->kind != HL_SPAN;
}

typedef struct { const char *name, *glyph; lq_tile_color_t color; int badge; bool soon, away; } face_t;

static face_t face(const hl_item_t *it)
{
    face_t f = { it->id, lz_app_icon_glyph(NULL), LQ_TILE_SLATE, 0, false, false };
    if(it->kind == HL_APP) {
        const lz_app_t *a = builtin(it->id);
        f = (face_t){ a->name, a->icon, lq_tile_for_hue(a->hue), 0, !enabled(it), false };
        if(strcmp(it->id, "appstore") == 0) f.soon = lz_as_coming_soon(S.settings.app_source);     /* it opens: the apps on the card are in there */
        if(strcmp(a->id, "messages") == 0) f.badge = lz_svc_unread_total();
    } else if(it->kind == HL_LOCAL) {
        const lz_local_app_t *a = local_app(it->id);
        if(a) f = (face_t){ a->name, lz_app_icon_glyph(a->icon), lq_tile_for_hue(a->hue), 0, false, false };
        else  f = (face_t){ it->id, lz_app_icon_glyph(NULL), LQ_TILE_SLATE, 0, false, true };
    } else if(it->kind == HL_WIDGET) {
        const lz_widget_t *w = lz_widget_find(it->id);
        if(w) f = (face_t){ w->name, w->icon, lq_tile_for_hue(w->hue), 0, false, false };
    }
    return f;
}

/* another number: this item no longer looks as it was drawn */
static uint32_t version(const hl_item_t *it)
{
    const lz_widget_t *w = it->kind == HL_WIDGET ? lz_widget_find(it->id) : NULL;
    if(w) return w->version ? w->version() : 0;
    if(it->kind != HL_APP) return 0;
    face_t f = face(it);
    return (uint32_t)f.badge * 2 + f.soon;
}

static int  at_of(int focus)  { return focus < HL_CELLS ? hl_at(S.home_page, focus) : focus < F_ADD ? focus - F_DOCK : -1; }
static int  focus_of(int at)  { return at < HL_DOCK ? F_DOCK + at : hl_slot(at); }
static int  row_of(int at)    { return at < HL_DOCK ? ROW_DOCK : hl_slot(at) / HL_COLS; }
static int  col_of(int at)    { return hl_slot(at) % HL_COLS; }

static bool can_focus(int at)
{
    int h = hl_head(H.l, at);
    return h >= 0 && (H.edit || enabled(&H.l->cell[h]));
}

/* the item of this row nearest to a column, -1 = nothing there */
static int nearest(int row, int col)
{
    int best = -1, bd = 99;
    for(int c = 0; c < HL_COLS; c++) {
        int at = row == ROW_DOCK ? c : hl_at(S.home_page, row * HL_COLS + c);
        int d = c < col ? col - c : c - col;
        if(d < bd && can_focus(at)) { bd = d; best = hl_head(H.l, at); }
    }
    return best;
}

/* ===== layout: load, follow the installed apps, save ===== */

static void load(void)
{
    if(!H.l) {
#ifdef LZ_TARGET_TDECK
        H.l = heap_caps_calloc(1, sizeof *H.l, MALLOC_CAP_SPIRAM);
#endif
        if(!H.l) H.l = calloc(1, sizeof *H.l);
        H.l->pages = 1;
    }
    if(!H.loaded && !H.edit) {
        hl_load_t r = hl_load(H.l);
        if(r == HL_DAMAGED) lz_dbg_log(LZ_DBG_ERR, NULL, "home: saved layout damaged, using the default");
        if(r == HL_LOADED) lz_dbg_log(LZ_DBG_SYS, NULL, "home: layout loaded, %d pages", H.l->pages);
        H.loaded = r != HL_NO_STORAGE;
    }
    /* the list comes from memory; while editing it is not even asked for, unless
     * another screen was open in between */
    if(H.edit && H.visit == lz_nav_visit()) return;
    H.visit = lz_nav_visit();
    H.local_n = lz_svc_scan_apps(lz_app_lists()->apps, LZ_MAX_LOCAL_APPS);
    if(H.carry >= 0) return;
    hl_env_t env = { lz_app_lists()->apps, H.local_n, lz_store_apps_known(false), lz_store_apps_known(true),
                     lz_store_appfs_root(), S.settings.developer };
    hl_reconcile(H.l, &env);
}

/* storage came up (or changed): what was read before does not count */
void lz_home_storage_ready(void)
{
    H.loaded = H.dirty = H.edit = H.picker = false;
    H.carry = H.grab = -1;
    if(H.l) H.l->custom = false;
}

/* a card that failed may answer again. A layout cannot be merged: the saved one wins */
void lz_home_storage_again(void) { if(H.l && !H.loaded && !H.edit) load(); }

/* the saved one was given up: this one is saved instead */
void lz_home_storage_fresh(void)
{
    if(!H.l || H.loaded) return;
    if(H.dirty) { H.loaded = true; hl_save(H.l); }
    else if(!H.edit) load();
}

static void changed(void) { H.l->custom = H.dirty = true; H.save_failed = false; }

/* ===== drawing ===== */

/* for touch, every part of an item is the item */
static void inert(lv_obj_t *o)
{
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) inert(lv_obj_get_child(o, (int32_t)i));
}

static void touchable(lv_obj_t *o, int at)
{
    inert(o);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_user_data(o, (void *)(intptr_t)(at + 1));
}

/* no pill with "type to search" on a page with widgets, nor while editing */
static bool has_pill(int page)
{
    if(H.edit) return false;
    for(int s = 0; s < HL_CELLS; s++) if(H.l->cell[hl_at(page, s)].kind == HL_WIDGET) return false;
    return true;
}

static int tile_y(int row, bool pill) { return pill ? 59 + 55 * row : 36 + 63 * row; }

/* where the tile or the card is on the screen (while editing) */
static lv_area_t spot(int at, const hl_item_t *it)
{
    int c = col_of(at), x = 28 + 75 * c, y = tile_y(row_of(at), false), w = LQ_TILE_GRID, h = LQ_TILE_GRID;
    if(at < HL_DOCK) {
        x += 2; w = h = LQ_TILE_DOCK;
        y = DOCK_Y + 6;
    } else if(it->kind == HL_WIDGET) {
        x = 9 + 77 * c; y = 30 + 67 * row_of(at);
        w = hl_width(it) == 1 ? 71 : 148; h = LZ_WIDGET_H;
    }
    return (lv_area_t){ (lv_coord_t)x, (lv_coord_t)y, (lv_coord_t)(x + w - 1), (lv_coord_t)(y + h - 1) };
}

static void ring(lv_obj_t *o, bool on)          /* cards and buttons; an outline moves nothing inside */
{
    lv_obj_set_style_outline_width(o, on ? 2 : 0, 0);
    lv_obj_set_style_outline_color(o, lq_ink(LQ_INK_PRIMARY), 0);
    lv_obj_set_style_outline_opa(o, LV_OPA_COVER, 0);
}

static lv_obj_t *tile(lv_obj_t *parent, const hl_item_t *it, lv_coord_t size)
{
    face_t f = face(it);
    lv_obj_t *cell = lq_tile(parent, size, f.glyph, f.color, f.name, false, f.badge, f.soon);
    lv_obj_set_width(cell, 75);                  /* the whole column takes the tap */
    lv_obj_t *lab = lv_obj_get_child(cell, 1);
    const lv_font_t *font = lv_obj_get_style_text_font(lab, 0);
    if(lv_txt_get_width(f.name, (uint32_t)strlen(f.name), font, 0, 0) > 72) {
        lv_obj_set_size(lab, 72, lv_font_get_line_height(font));
        lv_label_set_long_mode(lab, LV_LABEL_LONG_DOT);
    }
    if(f.away) lv_obj_set_style_opa(cell, 115, 0);
    return cell;
}

static page_t *page_find(int page)
{
    for(int i = 0; i < 4; i++) if(H.pg[i].box && H.pg[i].page == page) return &H.pg[i];
    return NULL;
}

static void page_drop(page_t *p) { lv_obj_del(p->box); memset(p, 0, sizeof *p); }

/* the widget or the app in place s of a page */
static void put(page_t *p, int s)
{
    int at = hl_at(p->page, s);
    const hl_item_t *it = &H.l->cell[at];
    p->ver[s] = version(it);
    if(it->kind == HL_WIDGET) {
        p->cell[s] = lz_widget_create(p->box, lz_widget_find(it->id));
        lv_obj_set_pos(p->cell[s], 9 + 77 * (s % HL_COLS), 30 - VIEW_Y + 67 * (s / HL_COLS));
    } else {
        p->cell[s] = tile(p->box, it, LQ_TILE_GRID);
        lv_obj_set_pos(p->cell[s], 9 + 75 * (s % HL_COLS), tile_y(s / HL_COLS, has_pill(p->page)) - VIEW_Y);
    }
    touchable(p->cell[s], at);
}

static void dock_put(int i)
{
    H.dock_ver[i] = version(&H.l->cell[i]);
    H.dock_cell[i] = tile(H.dock, &H.l->cell[i], LQ_TILE_DOCK);
    lv_obj_align(H.dock_cell[i], LV_ALIGN_LEFT_MID,
                 (lv_coord_t)(75 * i - lv_obj_get_style_border_width(H.dock, 0)), 0);
    touchable(H.dock_cell[i], i);
}

static void search_pill(lv_obj_t *box)
{
    lv_obj_t *p = lq_glass(box, LQ_GLASS_DARK, LQ_R_CAPSULE);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(p, 302, 22);
    lv_obj_set_pos(p, 9, 30 - VIEW_Y);
    lv_obj_set_style_pad_hor(p, 9, 0);
    lv_obj_set_flex_flow(p, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(p, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(p, 6, 0);
    lq_icon(p, LQ_G_SEARCH, LQ_I_ROW, LQ_INK_MUTED);
    lv_obj_t *ph = lq_label(p, "Just start typing to search", LQ_F_BODY, LQ_INK_MUTED);
    lv_obj_set_flex_grow(ph, 1);
    lq_label(p, "apps \xC2\xB7 people \xC2\xB7 channels", LQ_F_META, LQ_INK_MUTED);
}

static page_t *page_get(int page)
{
    page_t *p = page_find(page);
    if(p || page < 0 || page >= H.l->pages) return p;
    for(int i = 0; i < 4 && !p; i++) if(!H.pg[i].box) p = &H.pg[i];
    for(int i = 0; i < 4 && !p; i++) {           /* never the one the finger holds on to */
        int d = H.pg[i].page - S.home_page;
        if((d < -1 || d > 1) && !(T.down && H.pg[i].page == T.page)) page_drop(p = &H.pg[i]);
    }
    if(!p) return NULL;
    bool mine = lq_part_begin();
    p->page = page;
    p->box = lz_box(H.view);
    lv_obj_add_flag(p->box, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_size(p->box, LZ_W, VIEW_H);
    lv_obj_set_pos(p->box, (lv_coord_t)((page - S.home_page) * LZ_W + H.off), 0);
    bool pill = has_pill(page);
    if(pill) search_pill(p->box);
    for(int s = 0; s < HL_CELLS; s++) {
        int at = hl_at(page, s);
        const hl_item_t *it = &H.l->cell[at];
        if(it->kind == HL_WIDGET || hl_is_app(it)) put(p, s);
        else if(H.edit && it->kind == HL_EMPTY) {           /* a free place to drop something */
            lv_obj_t *o = lz_box(p->box);
            lv_obj_set_size(o, LQ_TILE_GRID, LQ_TILE_GRID);
            lv_obj_set_pos(o, 28 + 75 * (s % HL_COLS), tile_y(s / HL_COLS, pill) - VIEW_Y);
            lv_obj_set_style_radius(o, LQ_R_TILE_GRID, 0);
            lv_obj_set_style_border_width(o, 1, 0);
            lv_obj_set_style_border_color(o, lq_ink(LQ_INK_PRIMARY), 0);
            lv_obj_set_style_border_opa(o, lq_look() == LQ_LOOK_OUTDOOR ? 130 : 80, 0);
        }
        if(at == H.carry && p->cell[s]) lv_obj_add_flag(p->cell[s], LV_OBJ_FLAG_HIDDEN);
    }
    lv_disp_enable_invalidation(NULL, false);    /* beside the screen, or it is drawn whole anyway */
    lq_part_end(mine, p->box);
    lv_disp_enable_invalidation(NULL, true);
    lz_sc_dirty(p->box);
    return p;
}

/* all pages move as one, which the scroll compositor can do without LVGL */
static void pages_shift(void)
{
    lv_obj_update_layout(H.view);                /* what else has changed is drawn as ever */
    lv_disp_enable_invalidation(NULL, false);
    for(int i = 0; i < 4; i++)
        if(H.pg[i].box) lv_obj_set_x(H.pg[i].box, (lv_coord_t)((H.pg[i].page - S.home_page) * LZ_W + H.off));
    lv_obj_update_layout(H.view);
    lv_disp_enable_invalidation(NULL, true);
    lz_sc_pages(H.view, H.off - S.home_page * LZ_W);
}

static void build_dots(void)
{
    if(!H.dots) {
        H.dots = lz_box(H.root);
        lv_obj_set_size(H.dots, 160, 22);
        lv_obj_set_pos(H.dots, 80, 157);
    }
    lv_obj_clean(H.dots);
    int n = H.l->pages;
    if(n <= 1) { lv_obj_add_flag(H.dots, LV_OBJ_FLAG_HIDDEN); return; }
    lv_obj_clear_flag(H.dots, LV_OBJ_FLAG_HIDDEN);
    const int dot = 4, wide = 9, gap = 4;
    int x = (160 - ((n - 1) * (dot + gap) + wide)) / 2;
    for(int p = 0; p < n; p++) {
        bool on = p == S.home_page;
        lv_obj_t *d = lz_box(H.dots);
        lv_obj_set_size(d, on ? wide : dot, dot);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(d, lq_ink(LQ_INK_PRIMARY), 0);
        lv_obj_set_style_bg_opa(d, on ? LV_OPA_COVER : 110, 0);
        lv_obj_set_pos(d, x, 7);
        x += (on ? wide : dot) + gap;
    }
}

static void build_dock(void)
{
    if(!H.dock) {
        H.dock = lq_dock(H.root);
        lv_obj_set_layout(H.dock, 0);            /* fixed slots under the columns of the grid */
    }
    lv_obj_clean(H.dock);
    bool mine = lq_part_begin();
    for(int i = 0; i < HL_DOCK; i++) {
        H.dock_cell[i] = NULL;
        if(!hl_is_app(&H.l->cell[i])) continue;
        dock_put(i);
        if(i == H.carry) lv_obj_add_flag(H.dock_cell[i], LV_OBJ_FLAG_HIDDEN);
    }
    lq_part_end(mine, H.dock);
}

static void open_picker(void);
static void done(void);

/* edit bar: what the keys do, Add and Done; while something is carried it is the
 * place to drop it to take it off Home */
static void build_bar(void)
{
    if(!H.bar) {
        H.bar = lz_box(H.root);
        lv_obj_set_size(H.bar, LZ_W, BAR_H);
    }
    lv_obj_clean(H.bar);
    bool mine = lq_part_begin();
    H.btn[0] = H.btn[1] = NULL;
    if(H.carry >= 0) {
        const hl_item_t *it = &H.l->cell[H.carry];
        bool can = hl_can_remove(it), hot = H.to == TO_REMOVE;
        lv_obj_t *z = lq_glass(H.bar, LQ_GLASS_DARKER, LQ_R_CAPSULE);
        lv_obj_clear_flag(z, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(z, LZ_W - 2 * LQ_MARGIN_CHROME, 22);
        lv_obj_set_pos(z, LQ_MARGIN_CHROME, 3);
        if(can) lv_obj_set_style_border_color(z, lq_ink(LQ_INK_DANGER), 0);
        if(hot) {
            lv_obj_set_style_bg_color(z, lv_color_hex(0xB3263A), 0);
            lv_obj_set_style_bg_opa(z, LV_OPA_COVER, 0);
        }
        lv_obj_t *t = lq_label(z, !can ? "Settings always stays on Home"
                                  : it->kind == HL_WIDGET ? "Drop here to remove the widget"
                                  : "Drop here to hide it from Home (it stays installed)",
                               LQ_F_ROW, can ? LQ_INK_DANGER : LQ_INK_MUTED);
        if(hot) lv_obj_set_style_text_color(t, lv_color_white(), 0);
        lv_obj_center(t);
        lq_part_end(mine, H.bar);
        return;
    }
    const char *title = "Edit Home", *sub = "Drag, or Enter to pick up \xC2\xB7 X removes";
    if(H.save_failed)   { title = "Not saved"; sub = "The SD card failed. Done leaves anyway"; }
    else if(!H.loaded)  sub = lz_store_held() & LZ_FILE_HOME ? "SD card trouble: kept until it can be read" : "No SD card: kept until you restart";
    lv_obj_t *t = lq_label(H.bar, title, LQ_F_HEAD, H.save_failed ? LQ_INK_DANGER : LQ_INK_PRIMARY);
    lv_obj_set_pos(t, 10, 1);
    t = lq_label(H.bar, sub, LQ_F_META, LQ_INK_MUTED);
    lv_obj_set_pos(t, 10, 14);
    H.btn[1] = lq_button(H.bar, "Done", true, NULL, NULL);
    H.btn[0] = lq_button(H.bar, "Add", false, LQ_G_ADD, NULL);
    for(int i = 0; i < 2; i++) {
        inert(H.btn[i]);
        lv_obj_set_height(H.btn[i], 22);
        lz_on_click(H.btn[i], i ? done : open_picker);
        lv_obj_set_ext_click_area(H.btn[i], 4);
    }
    lv_obj_align(H.btn[1], LV_ALIGN_TOP_RIGHT, -8, 3);
    lv_obj_set_style_translate_y(lv_obj_get_child(H.btn[0], 0), -1, 0);     /* this + is low in its line */
    lq_build_lay(H.btn[1]);                      /* its width is needed now */
    lv_obj_align(H.btn[0], LV_ALIGN_TOP_RIGHT, (lv_coord_t)(-16 - lv_obj_get_width(H.btn[1])), 3);
    lq_part_end(mine, H.bar);
}

static lv_obj_t *focus_obj(int f)
{
    if(f >= F_ADD) return f <= F_DONE ? H.btn[f - F_ADD] : NULL;
    if(f >= F_DOCK) return H.dock_cell[f - F_DOCK];
    page_t *p = page_find(S.home_page);
    return p && f >= 0 ? p->cell[f] : NULL;
}

static void paint_focus(int f, bool on)
{
    lv_obj_t *o = focus_obj(f);
    if(!o) return;
    if(f >= F_ADD || (f < F_DOCK && H.l->cell[at_of(f)].kind == HL_WIDGET)) ring(o, on);
    else lq_tile_set_focus(o, on);
    if(on) lz_nav_focus_is(o);
}

/* ===== carrying an item ===== */

static void carry_paint(void)
{
    const hl_item_t *it = &H.l->cell[H.carry];
    if(!H.ghost) {
        if(it->kind == HL_WIDGET) {
            H.ghost = lz_widget_create(H.root, lz_widget_find(it->id));
            ring(H.ghost, true);
        } else {
            face_t f = face(it);
            H.ghost = lq_tile(H.root, LQ_TILE_GRID, f.glyph, f.color, NULL, true, 0, false);
        }
        inert(H.ghost);
    }
    if(!H.mark) {
        H.mark = lz_box(H.root);
        lv_obj_move_to_index(H.mark, (int32_t)lv_obj_get_index(H.ghost));
        lv_obj_set_style_border_width(H.mark, 2, 0);
        lv_obj_set_style_border_color(H.mark, lq_ink(LQ_INK_MESH), 0);
        lv_obj_set_style_border_opa(H.mark, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(H.mark, 14, 0);
    }
    if(H.to < 0) lv_obj_add_flag(H.mark, LV_OBJ_FLAG_HIDDEN);
    else {
        lv_area_t a = spot(H.to, it);
        lv_obj_set_pos(H.mark, a.x1 - 3, a.y1 - 3);
        lv_obj_set_size(H.mark, lv_area_get_width(&a) + 6, lv_area_get_height(&a) + 6);
        lv_obj_clear_flag(H.mark, LV_OBJ_FLAG_HIDDEN);
        if(!T.carry) lv_obj_set_pos(H.ghost, a.x1 + (a.x2 - a.x1 + 1 - LQ_TILE_GRID) / 2 * (it->kind != HL_WIDGET),
                                    a.y1 - 4);
    }
    if(H.to == TO_REMOVE && !T.carry) lv_obj_set_pos(H.ghost, 142, BAR_H - 1);
}

static void carry_to(int to)
{
    if(to == H.to) return;
    bool bar = to == TO_REMOVE || H.to == TO_REMOVE;
    H.to = to;
    if(to >= 0) S.focus = focus_of(to);
    if(bar) build_bar();
    carry_paint();
}

static void carry_start(int at)
{
    if(at < 0 || H.carry >= 0 || H.l->cell[at].kind == HL_EMPTY) return;
    paint_focus(S.focus, false);
    H.carry = H.to = at;
    S.focus = focus_of(at);
    lv_obj_t *o = focus_obj(S.focus);
    if(o) lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    lz_dbg_log(LZ_DBG_UI, NULL, "home: pick up %s", H.l->cell[at].id);
    build_bar();
    carry_paint();
}

/* draw everything that can have changed after an edit */
static void redraw(void)
{
    if(H.ghost) lv_obj_del(H.ghost);
    if(H.mark)  lv_obj_del(H.mark);
    H.ghost = H.mark = NULL;
    for(int i = 0; i < 4; i++) if(H.pg[i].box) page_drop(&H.pg[i]);
    if(S.home_page >= H.l->pages) S.home_page = H.l->pages - 1;
    page_get(S.home_page);
    build_dots();
    build_dock();
    build_bar();
    if(S.focus < F_ADD) {
        int at = hl_head(H.l, at_of(S.focus)), row = row_of(at_of(S.focus)), col = col_of(at_of(S.focus));
        if(at < 0) at = nearest(row, col);       /* what was here is gone: the next one to it */
        for(int r = 0; r <= ROW_DOCK && at < 0; r++) at = nearest(r, col);
        S.focus = at >= 0 ? focus_of(at) : F_DONE;
    }
    paint_focus(S.focus, true);
    H.built_ms = lz_tick_ms();
}

static void carry_end(bool drop)
{
    if(H.carry < 0) return;
    int at = H.carry;
    if(drop && H.to == TO_REMOVE) {
        lz_dbg_log(LZ_DBG_UI, NULL, "home: remove %s", H.l->cell[at].id);
        if(hl_remove(H.l, at)) changed();
        S.focus = focus_of(at);
    } else {
        if(drop && H.to >= 0 && H.to != at) {
            int now = hl_move(H.l, at, H.to);
            if(now >= 0) { at = now; changed(); }
        } else {
            hl_prune(H.l);                       /* a new page nothing was put on */
        }
        if(at >= HL_DOCK) S.home_page = hl_page(at);
        S.focus = focus_of(at);
    }
    H.carry = -1;
    T.carry = false;
    redraw();
}

/* ===== flipping pages ===== */

/* LVGL only sees what is on the screen, and here a page may still be beside it */
static void focus_in_passing(bool on)
{
    paint_focus(S.focus, on);
    if(H.off && S.focus < F_DOCK) lz_sc_dirty(page_get(S.home_page)->box);
}

/* show page `np`; the focus lands in `row`, on the side it comes from */
static void flip(int np, int row)
{
    int dir = np > S.home_page ? 1 : -1;
    if(np < 0 || np >= H.l->pages || np == S.home_page) return;
    lz_dbg_log(LZ_DBG_UI, NULL, "home: page %d -> %d", S.home_page, np);
    if(H.carry < 0) focus_in_passing(false);
    H.off += dir * LZ_W;
    S.home_page = np;
    page_get(np);
    pages_shift();
    build_dots();
    H.built_ms = lz_tick_ms();
    if(H.carry >= 0) return;
    int col = dir > 0 ? 0 : HL_COLS - 1, at = -1;
    if(row >= 0 && row < ROW_DOCK) {
        at = nearest(row, col);
        if(at < 0) at = nearest(1 - row, col);
    }
    if(at < 0) at = nearest(ROW_DOCK, row == ROW_DOCK ? S.focus - F_DOCK : col);
    if(at >= 0) S.focus = focus_of(at);
    focus_in_passing(true);
}

static void swipe_flip(int dir)
{
    int row = S.focus < F_DOCK ? S.focus / HL_COLS : ROW_DOCK;
    flip(S.home_page + dir, row);
}

static void off_anim(void *var, int32_t v) { (void)var; H.off = v; if(H.view) pages_shift(); }

static void settle_now(void)
{
    int turn = H.turn;
    H.turn = 0;
    bool glides = lv_anim_del(&H.off, off_anim);
    if(turn && H.view) { swipe_flip(turn); H.built_ms -= 150; }  /* all is drawn already: the next page may be prepared */
    if(glides || H.off) { H.off = 0; if(H.view) pages_shift(); }
}
static void settled(lv_anim_t *a) { (void)a; settle_now(); }

/* Let the pages glide on by one, or back. The rest of the flip, the dots and the focus,
 * waits until they are there: while they move, nothing else has to be drawn */
static void settle(int turn)
{
    H.turn = turn;
    if(lq_reduce_motion() || H.off == -turn * LZ_W) { settle_now(); return; }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, &H.off);
    lv_anim_set_exec_cb(&a, off_anim);
    lv_anim_set_values(&a, H.off, -turn * LZ_W);
    lv_anim_set_time(&a, LQ_MOTION_FAST);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_ready_cb(&a, settled);
    lv_anim_start(&a);
}

/* carrying past the last page opens a new one */
static bool carry_flip(int dir)
{
    int np = S.home_page + dir;
    if(np < 0) return false;
    if(np == H.l->pages) {
        bool lonely = true;                      /* only the carried item is on this page */
        for(int s = 0; s < HL_CELLS; s++) {
            int h = hl_head(H.l, hl_at(S.home_page, s));
            if(h >= 0 && h != H.carry) lonely = false;
        }
        if(lonely || H.l->pages >= HL_PAGES) return false;
        memset(&H.l->cell[hl_at(np, 0)], 0, HL_CELLS * sizeof H.l->cell[0]);
        H.l->pages++;
    }
    flip(np, 0);
    settle_now();
    return true;
}

/* ===== trackball and keyboard ===== */

static void focus_to(int at_or_btn)
{
    int nf = at_or_btn;
    if(nf == S.focus) return;
    lz_dbg_log(LZ_DBG_UI, NULL, "focus %d -> %d", S.focus, nf);
    paint_focus(S.focus, false);
    S.focus = nf;
    paint_focus(nf, true);
}

static void step_vertical(int row, int col, int d)
{
    for(int r = row + d; r >= (H.edit ? ROW_BAR : 0) && r <= ROW_DOCK; r += d) {
        if(r == ROW_BAR) { focus_to(col == HL_COLS - 1 ? F_DONE : F_ADD); return; }
        int at = nearest(r, col);
        if(at >= 0) { focus_to(focus_of(at)); return; }
    }
}

static void step(lz_key_t k)
{
    int d = k == LZ_K_LEFT || k == LZ_K_UP ? -1 : 1;
    if(S.focus >= F_ADD) {
        if(k == LZ_K_LEFT || k == LZ_K_RIGHT) focus_to(d < 0 ? F_ADD : F_DONE);
        else if(d > 0) step_vertical(ROW_BAR, S.focus == F_ADD ? 2 : 3, 1);
        return;
    }
    int at = at_of(S.focus), row = row_of(at), col = col_of(at);
    if(k == LZ_K_UP || k == LZ_K_DOWN) { step_vertical(row, col, d); return; }
    int base = at - col, h = hl_head(H.l, at);
    for(int c = col + d; c >= 0 && c < HL_COLS; c += d) {
        int n = hl_head(H.l, base + c);
        if(n >= 0 && n != h && can_focus(n)) { focus_to(focus_of(n)); return; }
    }
    /* the dock does not flip pages, unless this page has nothing to stand on */
    if(row == ROW_DOCK && (nearest(0, 0) >= 0 || nearest(1, 0) >= 0)) return;
    int np = S.home_page + d;
    if(np < 0 || np >= H.l->pages) return;
    flip(np, row == ROW_DOCK ? 0 : row);
    settle_now();
}

static void carry_step(lz_key_t k)
{
    const hl_item_t *it = &H.l->cell[H.carry];
    int w = hl_width(it), d = k == LZ_K_LEFT || k == LZ_K_UP ? -1 : 1;
    int row = H.to == TO_REMOVE ? ROW_BAR : row_of(H.to), col = H.to == TO_REMOVE ? 3 : col_of(H.to);
    if(k == LZ_K_UP || k == LZ_K_DOWN) {
        row += d;
        if(row > (hl_is_app(it) ? ROW_DOCK : 1) || row < (hl_can_remove(it) ? ROW_BAR : 0)) return;
    } else {
        if(row == ROW_BAR) return;
        col += d;
        if(col < 0 || col + w > HL_COLS) {
            if(row == ROW_DOCK || !carry_flip(d)) return;
            col = d > 0 ? 0 : HL_COLS - w;
        }
    }
    if(row == ROW_BAR) { carry_to(TO_REMOVE); return; }
    if(col + w > HL_COLS) col = HL_COLS - w;
    carry_to(row == ROW_DOCK ? col : hl_at(S.home_page, row * HL_COLS + col));
}

static void remove_focused(void)
{
    int at = hl_head(H.l, S.focus < F_ADD ? at_of(S.focus) : 0);
    if(S.focus >= F_ADD || at < 0 || !hl_can_remove(&H.l->cell[at])) return;
    lz_dbg_log(LZ_DBG_UI, NULL, "home: remove %s", H.l->cell[at].id);
    hl_remove(H.l, at);
    changed();
    redraw();
}

static void enter_edit(void)
{
    if(S.view != LZ_V_HOME || H.edit) return;
    lz_dbg_log(LZ_DBG_UI, NULL, "home: edit");
    H.edit = true;
    H.save_failed = false;
    H.visit = lz_nav_visit();
    H.grab_ms = lz_tick_ms();
    lz_rebuild();
}

static void done(void)
{
    if(!H.edit) return;
    carry_end(false);
    if(H.dirty && H.loaded && !H.save_failed && !hl_save(H.l)) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "home: layout not saved");
        H.save_failed = true;
        build_bar();
        paint_focus(S.focus, true);
        return;
    }
    if(H.dirty) lz_dbg_log(LZ_DBG_SYS, NULL, "home: layout %s", H.loaded && !H.save_failed ? "saved" : "kept in memory only");
    H.edit = H.dirty = false;
    if(S.focus >= F_ADD) S.focus = F_DOCK;
    lz_rebuild();
}

static void close_picker(void)
{
    H.picker = false;
    lz_nav_forget_place();
    lz_rebuild();
}

/* the back key, or the back button of the picker */
bool lz_home_back(void)
{
    if(H.picker) { S.focus = F_ADD; close_picker(); }
    else if(H.carry >= 0) carry_end(false);
    else if(H.edit) done();
    else return false;
    return true;
}

bool lz_home_key(lz_key_t k, char c)
{
    bool arrow = k == LZ_K_UP || k == LZ_K_DOWN || k == LZ_K_LEFT || k == LZ_K_RIGHT;
    if(k == LZ_K_BACK || k == LZ_K_DEL) return false;            /* lz_back() asks lz_home_back() */
    if(H.picker) return k == LZ_K_LEFT || k == LZ_K_RIGHT || k == LZ_K_CHAR;
    if(!H.view) return false;
    settle_now();                                                /* a key never waits for a glide */
    if(arrow) {
        if(H.carry >= 0) carry_step(k); else step(k);
    } else if(!H.edit) {
        if(k != LZ_K_CHAR || c != '2') return false;             /* sym+E */
        enter_edit();
    } else if(k == LZ_K_ENTER) {
        if(H.carry >= 0) carry_end(true);
        else if(S.focus == F_ADD) open_picker();
        else if(S.focus == F_DONE) done();
        else carry_start(hl_head(H.l, at_of(S.focus)));
    } else if(H.carry < 0) {
        if(c == 'x' || c == 'X') remove_focused();
        else if(c == 'a' || c == 'A' || c == '+') open_picker();
    }
#ifdef LZ_TARGET_SIM
    if(!lz_nav_fast() && S.view == LZ_V_HOME) lz_rebuild();      /* tests: the reference picture */
#endif
    return true;
}

static void activate(int f)
{
    int at = f < F_ADD ? hl_head(H.l, at_of(f)) : -1;
    if(at < 0 || H.edit || !enabled(&H.l->cell[at])) return;
    const hl_item_t *it = &H.l->cell[at];
    switch(it->kind) {
        case HL_APP: lz_go(app_view(it->id)); break;
        case HL_LOCAL: {
            const lz_local_app_t *a = local_app(it->id);
            if(a) lz_open_local_app(a);
            break;
        }
        case HL_WIDGET: {
            const lz_widget_t *w = lz_widget_find(it->id);
            if(w && (w->open != LZ_V_MESHCORE || LZ_MESHCORE_ENABLED)) lz_go(w->open);
            break;
        }
        default: break;
    }
}

/* ===== touch ===== */

/* Taps, drops and the edit mode delete the object the finger is on, which is not
 * safe inside its own event: they run right after it. */
static void tap_async(void *p)
{
    int at = (int)(intptr_t)p;
    if(S.view != LZ_V_HOME || !H.view || at >= hl_at(H.l->pages, 0)) return;
    int f = focus_of(at);
    lz_dbg_log(LZ_DBG_UI, NULL, "tap item %d on Home", f);
    if(H.edit) { if(H.carry < 0) focus_to(f); return; }
    if(!enabled(&H.l->cell[at])) return;
    focus_to(f);
    activate(f);
}
static void drop_async(void *p) { if(S.view == LZ_V_HOME && H.view) carry_end(p != NULL); }
static void edit_async(void *p) { (void)p; if(H.view) enter_edit(); }

static void swipe_move(int dx)
{
    int dir = dx < 0 ? 1 : -1;
    bool there = S.home_page + dir >= 0 && S.home_page + dir < H.l->pages;
    if(H.no_follow) {
        if((dx > 30 || dx < -30) && there) { swipe_flip(dir); settle_now(); T.dead = true; T.swipe = false; }
        return;
    }
    if(there) page_get(S.home_page + dir);
    int off = there ? dx : dx / 4;               /* nothing beyond the last page */
    if(off == H.off) return;
    H.off = off;
    pages_shift();
}

/* The finger is read every 16 ms, or later when a frame took longer. If most
 * steps of a drag come late, following the finger is not worth it here. */
static void swipe_pace(uint32_t dt)
{
    T.steps++;
    if(dt > 40) T.slow++;
    if(T.steps < 8 || T.slow * 2 <= T.steps || H.no_follow) return;
    lz_dbg_log(LZ_DBG_PERF, NULL, "home: pages too slow to follow the finger (%d of %d)", T.slow, T.steps);
    H.no_follow = true;
    settle_now();
}

static void swipe_end(int dx)
{
    int dir = dx < 0 ? 1 : -1, np = S.home_page + dir;
    float v = dx < 0 ? -T.v : T.v;               /* towards it, as last seen: a long frame can hide the end of a flick */
    bool turn = !H.no_follow && np >= 0 && np < H.l->pages && (dx > 110 || dx < -110 || v > 0.25f) && v > -0.25f;
    settle(turn ? dir : 0);
}

static void drag(const lv_point_t *p)
{
    lv_area_t a;
    lv_obj_update_layout(H.ghost);
    lv_obj_get_coords(H.ghost, &a);
    lv_obj_set_pos(H.ghost, p->x - lv_area_get_width(&a) / 2, p->y - lv_area_get_height(&a) / 2 - 6);

    const hl_item_t *it = &H.l->cell[H.carry];
    int w = hl_width(it), to, col = (p->x - 9 - (w - 1) * 37) / 75;
    if(col < 0) col = 0;
    if(col + w > HL_COLS) col = HL_COLS - w;
    if(p->y < BAR_H) to = hl_can_remove(it) ? TO_REMOVE : TO_NONE;
    else if(p->y >= DOCK_Y - 6) to = hl_is_app(it) ? col : TO_NONE;
    else to = hl_at(S.home_page, (p->y >= 95 ? HL_COLS : 0) + col);

    int edge = p->x < 14 ? -1 : p->x > LZ_W - 15 ? 1 : 0;       /* holding it at the side flips */
    if(!edge || p->y < BAR_H) T.edge_ms = lz_tick_ms();
    else if(lz_tick_ms() - T.edge_ms > 550) {
        T.edge_ms = lz_tick_ms();
        if(carry_flip(edge)) to = hl_at(S.home_page, hl_slot(H.to >= HL_DOCK ? H.to : HL_DOCK) / HL_COLS * HL_COLS + col);
    }
    carry_to(to);
}

static void touch_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if(!indev || S.view != LZ_V_HOME) return;
    lv_obj_t *target = lv_event_get_target(e);
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    int dx = p.x - T.p0.x, dy = p.y - T.p0.y;
    uint32_t now = lz_tick_ms();

    if(code == LV_EVENT_PRESSED) {
        settle_now();
        memset(&T, 0, sizeof T);
        T.down = true;
        T.at = (int)(intptr_t)lv_obj_get_user_data(target) - 1;
        T.page = T.at >= HL_DOCK ? hl_page(T.at) : -1;
        T.p0 = p;
        T.last_x = p.x;
        T.last_ms = T.edge_ms = now;
        if(H.grab >= 0 && H.edit && now - H.grab_ms < 500) carry_start(H.grab);
        H.grab = -1;
        if(H.carry >= 0) {                       /* also: a tap says where to put it */
            T.carry = true;
            indev->proc.long_pr_sent = 1;
            drag(&p);
        }
    } else if(code == LV_EVENT_PRESSING && T.down) {
        if(T.carry) { drag(&p); return; }
        if(T.dead) return;
        if(!T.swipe) {
            int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
            if(ax < 7 && ay < 7) return;
            indev->proc.long_pr_sent = 1;        /* moved: neither a tap nor a long press */
            if(H.edit && T.at >= 0) {
                carry_start(T.at);
                T.carry = H.carry >= 0;
                if(T.carry) drag(&p);
                return;
            }
            if(ax < ay) { T.dead = true; return; }
            T.swipe = true;
            T.v = (float)dx / (float)LV_MAX(now - T.last_ms, 16) * 0.5f;
            T.last_ms = now;
        } else {
            uint32_t dt = now - T.last_ms;
            if(!dt) return;
            T.v += ((float)(p.x - T.last_x) / (float)dt - T.v) * 0.5f;
            if(p.x != T.last_x) swipe_pace(dt);
            T.last_ms = now;
        }
        T.last_x = p.x;
        swipe_move(dx);
    } else if(code == LV_EVENT_RELEASED && T.down) {
        T.down = false;
        if(T.carry) lv_async_call(drop_async, H.to == TO_NONE ? NULL : (void *)1);
        else if(T.swipe) swipe_end(dx);
    } else if(code == LV_EVENT_PRESS_LOST && T.down) {
        T.down = false;
        if(T.carry) lv_async_call(drop_async, NULL);
        else if(T.swipe) settle(0);
    } else if(code == LV_EVENT_LONG_PRESSED && T.down && !H.edit) {
        H.grab = T.at;
        lv_async_call(edit_async, NULL);
    } else if(code == LV_EVENT_SHORT_CLICKED && !lz_press_slid()) {     /* a fast slide can end without a PRESSING on its way */
        if(T.at >= 0) lv_async_call(tap_async, (void *)(intptr_t)T.at);
        else if(target == H.dots) {              /* beside the current dot: one page that way */
            lv_area_t a;
            lv_obj_get_coords(lv_obj_get_child(H.dots, S.home_page), &a);
            int dir = p.x > a.x2 ? 1 : p.x < a.x1 ? -1 : 0;
            if(dir) { swipe_flip(dir); settle_now(); }
        }
    }
}

static void listen(lv_obj_t *o)
{
    static const lv_event_code_t EV[] = { LV_EVENT_PRESSED, LV_EVENT_PRESSING, LV_EVENT_RELEASED,
                                          LV_EVENT_PRESS_LOST, LV_EVENT_LONG_PRESSED, LV_EVENT_SHORT_CLICKED };
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    for(unsigned i = 0; i < sizeof EV / sizeof EV[0]; i++) lv_obj_add_event_cb(o, touch_cb, EV[i], NULL);
}

/* ===== while nothing else happens ===== */

static bool finger_down(void)
{
    for(lv_indev_t *i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i))
        if(i->proc.state == LV_INDEV_STATE_PRESSED) return true;
    return false;
}

/* one neighbour page per call, so that flipping only has to shift */
static void prepare_pages(void)
{
    for(int i = 0; i < 4; i++) {
        int d = H.pg[i].page - S.home_page;
        if(H.pg[i].box && (d < -1 || d > 1)) { page_drop(&H.pg[i]); return; }
    }
    for(int d = 1; d >= -1; d -= 2) {
        int p = S.home_page + d;
        if(p < 0 || p >= H.l->pages || page_find(p)) continue;
        lv_mem_monitor_t m;
        lv_mem_monitor(&m);
        if(m.free_biggest_size > 24 * 1024) page_get(p);         /* else: when it is flipped to */
        return;
    }
}

/* everything that no longer looks as it was drawn, on the prepared pages as well */
bool lz_home_live(void)
{
    if(!H.view) return true;                     /* the picker shows nothing that changes */
    lq_status_live();
    for(int i = 0; i <= 4; i++) for(int s = 0; s < (i < 4 ? HL_CELLS : HL_DOCK); s++) {
        page_t *p = i < 4 ? &H.pg[i] : NULL;     /* NULL: the dock */
        if(p && !p->box) break;
        int at = p ? hl_at(p->page, s) : s;
        lv_obj_t **cell = p ? &p->cell[s] : &H.dock_cell[s];
        const hl_item_t *it = &H.l->cell[at];
        if(!*cell || !(it->kind == HL_WIDGET || hl_is_app(it)) || version(it) == (p ? p->ver[s] : H.dock_ver[s])) continue;
        lv_obj_del(*cell);
        bool mine = lq_part_begin();
        if(p) put(p, s); else dock_put(s);
        lq_part_end(mine, *cell);
        if(p) lz_sc_dirty(p->box);
        if(at == H.carry) lv_obj_add_flag(*cell, LV_OBJ_FLAG_HIDDEN);
        else if(H.carry < 0 && (!p || p->page == S.home_page) && S.focus == focus_of(at)) paint_focus(S.focus, true);
    }
    return true;
}

static void tick_cb(lv_timer_t *t)
{
    static uint32_t last;
    (void)t;
    if(S.view != LZ_V_HOME || !H.view || finger_down() || H.off || lz_is_dimmed()) return;
    uint32_t now = lz_tick_ms();
    if(now - H.built_ms < 150) return;           /* it is still being drawn */
    prepare_pages();
    if(now - last < 1000) return;
    last = now;
    lz_home_live();
}

/* ===== the picker: widgets, and apps that are not on Home ===== */

static hl_item_t g_pick[16 + HL_BUILTIN + 1 + LZ_MAX_LOCAL_APPS];
static int g_pick_n;

static void pick(int kind, const char *id)
{
    if(hl_find(H.l, kind, id) >= 0 || g_pick_n >= (int)(sizeof g_pick / sizeof g_pick[0])) return;
    hl_item_t *it = &g_pick[g_pick_n++];
    memset(it, 0, sizeof *it);
    it->kind = (uint8_t)kind;
    snprintf(it->id, sizeof it->id, "%s", id);
    const lz_local_app_t *a = kind == HL_LOCAL ? local_app(id) : NULL;
    const char *root = lz_store_appfs_root();
    it->appfs = a && root && strncmp(a->path, root, strlen(root)) == 0;
}

static void pick_activate(int i)
{
    if(i < 0 || i >= g_pick_n) return;
    hl_item_t it = g_pick[i];
    int at = hl_add(H.l, &it, S.home_page);
    if(at < 0) { H.picker_full = true; lz_rebuild(); return; }
    lz_dbg_log(LZ_DBG_UI, NULL, "home: add %s", it.id);
    changed();
    S.home_page = hl_page(at);
    S.focus = focus_of(at);
    close_picker();
}

static lv_obj_t *pick_row(lv_obj_t *g, int i, const char *sub, const char *value)
{
    face_t f = face(&g_pick[i]);
    lv_obj_t *row = lq_row(g, f.name, sub, S.focus == i, false);
    lq_row_lead_tile(row, f.glyph, f.color);
    lq_row_value(row, value);
    lz_nav_track_lens(row, i, LQ_R_ROW);
    return row;
}

static void build_picker(lv_obj_t *root)
{
    g_pick_n = 0;
    for(int i = 0; i < LZ_WIDGET_COUNT; i++)
        if(LZ_WIDGETS[i].open != LZ_V_MESHCORE || LZ_MESHCORE_ENABLED) pick(HL_WIDGET, LZ_WIDGETS[i].id);
    int widgets = g_pick_n;
    for(int i = 0; i < HL_BUILTIN; i++)
        if(strcmp(LZ_APPS[i].id, "terminal") != 0 || S.settings.developer) pick(HL_APP, LZ_APPS[i].id);
    for(int i = 0; i < H.local_n; i++) pick(HL_LOCAL, lz_app_lists()->apps[i].id);
    if(S.focus >= g_pick_n) S.focus = g_pick_n ? g_pick_n - 1 : 0;

    lv_obj_t *body = lq_body(root, false);
    lq_header(root, "Add to Home", H.picker_full ? "Home is full: remove something first" : NULL, true);
    H.picker_full = false;
    lq_section(body, "WIDGETS", NULL, LQ_INK_MUTED);
    if(widgets) {
        lv_obj_t *g = lq_group(body);
        for(int i = 0; i < widgets; i++)
            pick_row(g, i, lz_widget_find(g_pick[i].id)->info, hl_width(&g_pick[i]) == 1 ? "small" : "wide");
    } else lq_label(body, "  All widgets are on Home", LQ_F_BODY, LQ_INK_MUTED);
    lq_section(body, "APPS NOT ON HOME", NULL, LQ_INK_MUTED);
    if(g_pick_n > widgets) {
        lv_obj_t *g = lq_group(body);
        for(int i = widgets; i < g_pick_n; i++)
            pick_row(g, i, NULL, g_pick[i].kind == HL_LOCAL ? "installed" : "built in");
    } else lq_label(body, "  Every app is on Home", LQ_F_BODY, LQ_INK_MUTED);
    lz_nav_set(1, g_pick_n, pick_activate);
}

static void open_picker(void)
{
    if(!H.edit || H.carry >= 0) return;
    H.picker = true;
    S.focus = 0;
    lz_nav_forget_place();
    lz_rebuild();
}

/* ===== the screen ===== */

static void gone_cb(lv_event_t *e)
{
    if(lv_event_get_target(e) != H.view) return;
    lv_anim_del(&H.off, off_anim);
    S.home_page += H.turn;                       /* the page that was gliding in */
    H.turn = 0;
    H.view = NULL;
}

void lz_scr_home(lv_obj_t *root)
{
    static lv_timer_t *timer;
    if(!timer) timer = lv_timer_create(tick_cb, 50, NULL);
    load();
    H.view = H.dots = H.dock = H.bar = H.btn[0] = H.btn[1] = H.ghost = H.mark = NULL;
    memset(H.dock_cell, 0, sizeof H.dock_cell);
    memset(H.pg, 0, sizeof H.pg);
    memset(&T, 0, sizeof T);
    H.root = root;
    H.off = H.turn = 0;
    H.built_ms = lz_tick_ms();
    if(H.follow_look != lq_look()) { H.follow_look = lq_look(); H.no_follow = false; }
    if(H.picker) { build_picker(root); return; }

    lq_paint_root(root, LQ_WP_HOME);
    if(!H.edit) lq_status_row(root);
    if(S.home_page < 0) S.home_page = 0;
    if(S.home_page >= H.l->pages) S.home_page = H.l->pages - 1;

    H.view = lz_box(root);
    lv_obj_set_size(H.view, LZ_W, VIEW_H);
    lv_obj_set_pos(H.view, 0, VIEW_Y);
    lv_obj_add_event_cb(H.view, gone_cb, LV_EVENT_DELETE, NULL);
    listen(H.view);
    page_get(S.home_page);
    lz_sc_pages(H.view, -S.home_page * LZ_W);
    build_dots();
    listen(H.dots);
    build_dock();
    listen(H.dock);
    if(H.edit) build_bar();
    if(S.hints && !H.edit) {
        static const lq_hint_t HINTS[] = { { "sym E", "Edit Home" }, { "space", "Controls" }, { "a-z", "Search" } };
        lv_obj_align(lq_hintbar(root, HINTS, 3), LV_ALIGN_BOTTOM_MID, 0, -63);
    }

    lz_nav_set(HL_COLS, H.edit ? F_DONE + 1 : F_ADD, activate);
    if(H.carry >= 0) { carry_paint(); return; }
    int at = S.focus < F_ADD ? hl_head(H.l, at_of(S.focus)) : -1;
    if(at >= 0 && !can_focus(at)) at = -1;
    if(at >= 0) S.focus = focus_of(at);
    else if(!H.edit || S.focus < F_ADD) {
        for(int r = ROW_DOCK; r >= 0 && at < 0; r--) at = nearest(r, 0);
        S.focus = at >= 0 ? focus_of(at) : F_DOCK;
    }
    paint_focus(S.focus, true);
}
