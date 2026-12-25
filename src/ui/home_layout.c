/* See home_layout.h */
#include "home_layout.h"
#include "data.h"
#include "widgets.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HL_FILE "home.cfg"
#define HL_HEAD "LZHOME 1\n"

static const char *const DOCK_IDS[HL_DOCK] = { "messages", "meshtastic", "contacts", "settings" };

static hl_item_t item(int kind, const char *id)
{
    hl_item_t it;
    memset(&it, 0, sizeof it);
    it.kind = (uint8_t)kind;
    snprintf(it.id, sizeof it.id, "%s", id);
    return it;
}

static bool same(const hl_item_t *it, int kind, const char *id)
{
    return it->kind == kind && strcmp(it->id, id) == 0;
}

int hl_width(const hl_item_t *it)
{
    if(it->kind != HL_WIDGET) return 1;
    const lz_widget_t *w = lz_widget_find(it->id);
    return w ? w->cols : 1;
}

int hl_head(const hl_t *l, int at)
{
    while(at >= HL_DOCK && l->cell[at].kind == HL_SPAN && hl_slot(at) % HL_COLS) at--;
    return l->cell[at].kind == HL_EMPTY || l->cell[at].kind == HL_SPAN ? -1 : at;
}

int hl_find(const hl_t *l, int kind, const char *id)
{
    for(int i = 0; i < hl_at(l->pages, 0); i++) if(same(&l->cell[i], kind, id)) return i;
    return -1;
}

static int hidden_find(const hl_t *l, int kind, const char *id)
{
    for(int i = 0; i < l->hidden_n; i++) if(same(&l->hidden[i], kind, id)) return i;
    return -1;
}

static void hidden_drop(hl_t *l, int i)
{
    if(i < 0) return;
    l->hidden_n--;
    memmove(&l->hidden[i], &l->hidden[i + 1], (size_t)(l->hidden_n - i) * sizeof l->hidden[0]);
}

bool hl_page_empty(const hl_t *l, int page)
{
    for(int s = 0; s < HL_CELLS; s++) if(l->cell[hl_at(page, s)].kind != HL_EMPTY) return false;
    return true;
}

static void clear(hl_t *l, int at)
{
    int w = hl_width(&l->cell[at]);
    memset(&l->cell[at], 0, (size_t)w * sizeof l->cell[0]);
}

static void put(hl_t *l, int at, const hl_item_t *it)
{
    int w = hl_width(it);
    l->cell[at] = *it;
    for(int i = 1; i < w; i++) l->cell[at + i] = item(HL_SPAN, "");
}

static bool fits(const hl_t *l, int at, int w)
{
    if(at < HL_DOCK) return w == 1 && l->cell[at].kind == HL_EMPTY;
    if(hl_slot(at) % HL_COLS + w > HL_COLS) return false;
    for(int i = 0; i < w; i++) if(l->cell[at + i].kind != HL_EMPTY) return false;
    return true;
}

/* first free spot from `page` to the last page, then from the first page, then
 * on a new page */
static int place(hl_t *l, const hl_item_t *it, int page)
{
    int w = hl_width(it);
    if(page < 0 || page >= l->pages) page = 0;
    for(int n = 0; n < l->pages; n++) {
        int p = (page + n) % l->pages;
        for(int s = 0; s < HL_CELLS; s++)
            if(fits(l, hl_at(p, s), w)) { put(l, hl_at(p, s), it); return hl_at(p, s); }
    }
    if(l->pages >= HL_PAGES) return -1;
    memset(&l->cell[hl_at(l->pages, 0)], 0, HL_CELLS * sizeof l->cell[0]);
    put(l, hl_at(l->pages++, 0), it);
    return hl_at(l->pages - 1, 0);
}

void hl_prune(hl_t *l)
{
    for(int p = l->pages - 1; p >= 0 && l->pages > 1; p--) {
        if(!hl_page_empty(l, p)) continue;
        l->pages--;
        memmove(&l->cell[hl_at(p, 0)], &l->cell[hl_at(p + 1, 0)],
                (size_t)(l->pages - p) * HL_CELLS * sizeof l->cell[0]);
    }
}

/* ---- what exists ---- */

static bool builtin_visible(const char *id, const hl_env_t *env)
{
    if(strcmp(id, "terminal") == 0 && !env->developer) return false;
    for(int i = 0; i < HL_BUILTIN; i++) if(strcmp(LZ_APPS[i].id, id) == 0) return true;
    return false;
}

static hl_item_t local_item(const lz_local_app_t *a, const hl_env_t *env)
{
    hl_item_t it = item(HL_LOCAL, a->id);
    size_t n = env->appfs_root ? strlen(env->appfs_root) : 0;
    it.appfs = n && strncmp(a->path, env->appfs_root, n) == 0 && a->path[n] == '/';
    return it;
}

static const lz_local_app_t *local_find(const hl_env_t *env, const char *id)
{
    for(int i = 0; i < env->n; i++) if(strcmp(env->apps[i].id, id) == 0) return &env->apps[i];
    return NULL;
}

/* false only when it is certain that the item does not exist any more */
static bool exists(hl_item_t *it, const hl_env_t *env)
{
    switch(it->kind) {
        case HL_APP:    return builtin_visible(it->id, env);
        case HL_WIDGET: return lz_widget_find(it->id) != NULL;
        case HL_LOCAL: {
            const lz_local_app_t *a = local_find(env, it->id);
            if(a) { *it = local_item(a, env); return true; }
            if(env->n >= LZ_MAX_LOCAL_APPS) return true;       /* the list was cut short */
            return !(it->appfs ? env->appfs_ok : env->sd_ok);
        }
        default: return true;
    }
}

static bool known(const hl_t *l, int kind, const char *id)
{
    return hl_find(l, kind, id) >= 0 || hidden_find(l, kind, id) >= 0;
}

/* everything that exists and is neither on Home nor hidden */
static bool append_new(hl_t *l, const hl_env_t *env)
{
    bool changed = false;
    for(int i = 0; i < HL_BUILTIN; i++) {
        const char *id = LZ_APPS[i].id;
        if(!builtin_visible(id, env) || known(l, HL_APP, id)) continue;
        hl_item_t it = item(HL_APP, id);
        if(place(l, &it, 0) >= 0) changed = true;
    }
    for(int i = 0; i < env->n; i++) {
        if(known(l, HL_LOCAL, env->apps[i].id)) continue;
        hl_item_t it = local_item(&env->apps[i], env);
        if(place(l, &it, 0) >= 0) changed = true;
    }
    return changed;
}

void hl_default(hl_t *l, const hl_env_t *env)
{
    memset(l, 0, sizeof *l);
    l->pages = 1;
    for(int i = 0; i < HL_DOCK; i++) l->cell[i] = item(HL_APP, DOCK_IDS[i]);
    hl_item_t w = item(HL_WIDGET, "meshtastic");
    put(l, hl_at(0, 0), &w);
    w = item(HL_WIDGET, "messages");
    put(l, hl_at(0, 2), &w);
    append_new(l, env);
}

bool hl_reconcile(hl_t *l, const hl_env_t *env)
{
    if(!l->custom) {
        hl_t *old = malloc(sizeof *old);
        if(old) *old = *l;
        hl_default(l, env);
        bool changed = !old || memcmp(old, l, sizeof *l) != 0;
        free(old);
        return changed;
    }
    bool changed = false;
    for(int i = 0; i < hl_at(l->pages, 0); i++) {
        if(l->cell[i].kind == HL_EMPTY || l->cell[i].kind == HL_SPAN || exists(&l->cell[i], env)) continue;
        clear(l, i);
        changed = true;
    }
    for(int i = l->hidden_n - 1; i >= 0; i--)
        if(l->hidden[i].kind == HL_LOCAL && !exists(&l->hidden[i], env)) { hidden_drop(l, i); changed = true; }
    if(append_new(l, env)) changed = true;

    if(hl_find(l, HL_APP, "settings") < 0) {        /* there must always be a way into Settings */
        hidden_drop(l, hidden_find(l, HL_APP, "settings"));
        hl_item_t it = item(HL_APP, "settings");
        int at = -1;
        for(int i = 0; i < HL_DOCK && at < 0; i++) if(l->cell[i].kind == HL_EMPTY) at = i;
        if(at >= 0) l->cell[at] = it;
        else if(place(l, &it, 0) < 0) l->cell[HL_DOCK - 1] = it;
        changed = true;
    }
    if(changed) hl_prune(l);
    return changed;
}

/* ---- editing ---- */

bool hl_can_remove(const hl_item_t *it)
{
    return it->kind != HL_EMPTY && it->kind != HL_SPAN && !same(it, HL_APP, "settings");
}

int hl_target(const hl_t *l, int from, int to)
{
    if(from < 0 || to < 0 || to >= hl_at(l->pages, 0)) return -1;
    int w = hl_width(&l->cell[from]);
    if(to < HL_DOCK) return hl_is_app(&l->cell[from]) ? to : -1;
    int col = hl_slot(to) % HL_COLS;
    if(col + w > HL_COLS) to -= col + w - HL_COLS;
    return to;
}

int hl_move(hl_t *l, int from, int to)
{
    to = hl_target(l, from, to);
    if(to < 0) return -1;
    if(to != from) {
        hl_t *undo = malloc(sizeof *undo);
        if(!undo) return -1;
        *undo = *l;
        hl_item_t it = l->cell[from], out[HL_COLS];
        int w = hl_width(&it), n = 0;
        clear(l, from);
        for(int i = 0; i < w; i++) {
            int h = hl_head(l, to + i);
            if(h < 0) continue;
            out[n++] = l->cell[h];
            clear(l, h);
        }
        put(l, to, &it);
        for(int i = 0; i < n; i++) {
            int spot = -1, ow = hl_width(&out[i]);
            for(int k = 0; k < w && spot < 0; k++)          /* swap places if it fits there */
                if((from >= HL_DOCK || hl_is_app(&out[i])) && fits(l, from + k, ow)) spot = from + k;
            if(spot >= 0) put(l, spot, &out[i]);
            else if(place(l, &out[i], hl_page(to) >= 0 ? hl_page(to) : hl_page(from)) < 0) {
                *l = *undo;
                free(undo);
                return -1;
            }
        }
        free(undo);
    }
    hl_item_t me = l->cell[to];
    hl_prune(l);
    return hl_find(l, me.kind, me.id);
}

bool hl_remove(hl_t *l, int at)
{
    hl_item_t it = l->cell[at];
    if(!hl_can_remove(&it)) return false;
    clear(l, at);
    if(it.kind != HL_WIDGET) {
        if(l->hidden_n >= HL_HIDDEN) hidden_drop(l, 0);
        l->hidden[l->hidden_n++] = it;
    }
    hl_prune(l);
    return true;
}

int hl_add(hl_t *l, const hl_item_t *it, int page)
{
    int at = place(l, it, page);
    if(at >= 0) hidden_drop(l, hidden_find(l, it->kind, it->id));
    return at;
}

/* ---- file ---- */

static uint32_t hl_crc(const char *p, int n)
{
    uint32_t c = 0xFFFFFFFFu;
    while(n-- > 0) {
        c ^= (uint8_t)*p++;
        for(int k = 0; k < 8; k++) c = (c >> 1) ^ (c & 1 ? 0xEDB88320u : 0);
    }
    return ~c;
}

static char kind_char(const hl_item_t *it)
{
    switch(it->kind) {
        case HL_APP:    return 'b';
        case HL_LOCAL:  return it->appfs ? 'f' : 'p';
        case HL_WIDGET: return 'w';
        default:        return 0;
    }
}

int hl_format(const hl_t *l, char *out, int cap)
{
    int n = snprintf(out, (size_t)cap, HL_HEAD);
    for(int i = 0; i < hl_at(l->pages, 0) + l->hidden_n; i++) {
        bool hid = i >= hl_at(l->pages, 0);
        const hl_item_t *it = hid ? &l->hidden[i - hl_at(l->pages, 0)] : &l->cell[i];
        char k = kind_char(it), where[8];
        if(!k) continue;
        if(hid) snprintf(where, sizeof where, "h 0");
        else if(i < HL_DOCK) snprintf(where, sizeof where, "d %d", i);
        else snprintf(where, sizeof where, "%d %d", hl_page(i), hl_slot(i));
        if(n < cap) n += snprintf(out + n, (size_t)(cap - n), "%s %c %s\n", where, k, it->id);
    }
    if(n >= cap) return -1;
    n += snprintf(out + n, (size_t)(cap - n), "end %08lx\n", (unsigned long)hl_crc(out, n));
    return n < cap ? n : -1;
}

static bool parse_item(hl_t *l, const char *line)
{
    char where[4], k, id[25];
    int slot, used = 0;
    if(sscanf(line, "%3s %d %c %24s%n", where, &slot, &k, id, &used) != 4 || line[used]) return false;
    if(strlen(id) >= sizeof l->cell[0].id) return false;
    if(k == 'g') return true;                    /* "Get apps", a second App Store tile: gone since */
    hl_item_t it = item(k == 'b' ? HL_APP : k == 'p' || k == 'f' ? HL_LOCAL
                        : k == 'w' ? HL_WIDGET : HL_EMPTY, id);
    if(it.kind == HL_EMPTY || known(l, it.kind, id)) return false;
    it.appfs = k == 'f';
    if(strcmp(where, "h") == 0) {
        if(l->hidden_n >= HL_HIDDEN || it.kind == HL_WIDGET) return false;
        l->hidden[l->hidden_n++] = it;
        return true;
    }
    int at;
    if(strcmp(where, "d") == 0) {
        if(slot < 0 || slot >= HL_DOCK || it.kind == HL_WIDGET) return false;
        at = slot;
    } else {
        int page = where[0] - '0';
        for(const char *p = where + 1; *p; p++) page = page * 10 + (*p - '0');
        if(strspn(where, "0123456789") != strlen(where) || page >= HL_PAGES) return false;
        if(slot < 0 || slot >= HL_CELLS) return false;
        if(page >= l->pages) l->pages = page + 1;
        at = hl_at(page, slot);
    }
    if(it.kind == HL_WIDGET && !lz_widget_find(id)) return true;      /* from another version */
    if(!fits(l, at, hl_width(&it))) {
        if(it.kind != HL_WIDGET) return false;
        place(l, &it, hl_page(at));                                   /* it has another size now */
        return true;
    }
    put(l, at, &it);
    return true;
}

bool hl_parse(hl_t *l, const char *text, int len)
{
    const int head = (int)strlen(HL_HEAD);
    if(len <= head || len > HL_TEXT_MAX || memcmp(text, HL_HEAD, (size_t)head) != 0) return false;
    hl_t *t = calloc(1, sizeof *t);
    if(!t) return false;
    t->pages = 1;
    t->custom = true;
    bool ok = false;
    for(int at = head; at < len; ) {
        const char *nl = memchr(text + at, '\n', (size_t)(len - at));
        char line[48];
        int n = nl ? (int)(nl - (text + at)) : 0;
        if(!nl || n >= (int)sizeof line) break;
        memcpy(line, text + at, (size_t)n);
        line[n] = 0;
        if(strlen(line) != (size_t)n) break;
        if(strncmp(line, "end ", 4) == 0) {
            char want[16];
            snprintf(want, sizeof want, "%08lx", (unsigned long)hl_crc(text, at));
            ok = strcmp(line + 4, want) == 0 && at + n + 1 == len;
            break;
        }
        if(!parse_item(t, line)) break;
        at += n + 1;
    }
    if(ok) { hl_prune(t); *l = *t; }             /* something dropped above may leave a page empty */
    free(t);
    return ok;
}

hl_load_t hl_load(hl_t *l)
{
    char *buf = malloc(HL_TEXT_MAX + 1);
    if(!buf) return HL_NO_STORAGE;
    int n = lz_store_load_file(HL_FILE, buf, HL_TEXT_MAX + 1);
    hl_load_t r = n == LZ_STORE_NO_FILE ? HL_NO_FILE : n < 0 ? HL_NO_STORAGE
                : hl_parse(l, buf, n) ? HL_LOADED : HL_DAMAGED;
    free(buf);
    if(r == HL_DAMAGED) lz_store_damaged(LZ_FILE_HOME, HL_FILE);
    return r;
}

bool hl_save(const hl_t *l)
{
    char *buf = malloc(HL_TEXT_MAX);
    if(!buf) return false;
    int n = hl_format(l, buf, HL_TEXT_MAX);
    bool ok = n > 0 && lz_store_save_file(HL_FILE, buf, n);
    free(buf);
    return ok;
}
