/* ui_mirror: what the USB mirror needs to know from the UI (debug_mirror.h). */
#include "ui_debug.h"
#include "../services/card_copy.h"
#include "../services/debug_mirror.h"
#include "../services/debug_trace.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void lz_mirror_ui_invalidate(void) { lz_ui_watched(); lv_obj_invalidate(lv_scr_act()); }

void lz_mirror_ui_key(const char *name, int ch)
{
    for(int k = 0; k <= LZ_K_DEL; k++)
        if(!strcmp(name, lz_key_name((lz_key_t)k))) {
            lz_dbg_set_input_src("mirror");
            lz_ui_key((lz_key_t)k, (char)ch);
            return;
        }
}

bool lz_card_ui_locked(bool again)
{
    static bool pin;
    if(again) {
        lz_security_status_t st;
        lz_svc_security_status(&st);
        pin = st.configured;                   /* a damaged one counts as well */
    }
    return pin && S.view == LZ_V_LOCK;
}

int lz_mirror_ui_texts(void (*fn)(void *, int, int, int, int, const char *), void *ctx)
{
    return lz_dbg_walk_texts(fn, ctx);
}

void lz_mirror_ui_perf(int *fps, int *heap_kb, int *battery)
{
    lz_sysinfo_t si;
    lz_svc_sysinfo(&si);
    *fps = lz_dbg_fps();
    *heap_kb = lz_dbg_free_heap_kb();
    *battery = si.battery_pct;
}

/* ---- state as JSON ---- */
typedef struct { char *p; size_t cap, n; } buf_t;

static void add(buf_t *b, const char *fmt, ...)
{
    va_list ap;
    if(b->n + 1 >= b->cap) return;
    va_start(ap, fmt);
    int k = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
    va_end(ap);
    if(k > 0) b->n = b->n + (size_t)k < b->cap ? b->n + (size_t)k : b->cap - 1;
}

/* names come from the air: escape them */
static void add_str(buf_t *b, const char *key, const char *s)
{
    char e[96]; size_t n = 0;
    for(; *s && n < sizeof e - 3; s++) {
        if(*s == '"' || *s == '\\') e[n++] = '\\';
        e[n++] = (unsigned char)*s < 32 ? ' ' : *s;
    }
    e[n] = 0;
    add(b, ",\"%s\":\"%s\"", key, e);
}

/* first label that is words, not an icon (icons are private-use U+E000..F8FF) */
static const char *first_text(lv_obj_t *o)
{
    if(lv_obj_has_class(o, &lv_label_class)) {
        const char *t = lv_label_get_text(o);
        if(t[0] && (unsigned char)t[0] != 0xEE && (unsigned char)t[0] != 0xEF) return t;
    }
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) {
        const char *t = first_text(lv_obj_get_child(o, (int32_t)i));
        if(t) return t;
    }
    return NULL;
}

int lz_mirror_ui_state(char *out, size_t cap)
{
    buf_t b = { out, cap - 1, 0 };             /* keep room for the closing brace */
    lv_obj_t *f = lz_nav_focus_obj();
    const char *ft = f ? first_text(f) : NULL;
    add(&b, "{\"view\":\"%s\",\"focus\":%d,\"count\":%d,\"cols\":%d,\"asleep\":%s,\"typing\":%s,\"hints\":%s",
        lz_view_name(S.view), S.focus, lz_nav_count(), lz_nav_cols(),
        lz_is_dimmed() ? "true" : "false", lz_dbg_typing() ? "true" : "false", S.hints ? "true" : "false");
    add(&b, ",\"back\":[");
    for(int i = 0; i < S.nav_depth; i++) add(&b, "%s\"%s\"", i ? "," : "", lz_view_name(S.nav_stack[i]));
    add(&b, "],\"mt\":%s,\"mc\":%s,\"bright\":%d", S.net_mt ? "true" : "false", S.net_mc ? "true" : "false", S.settings.bright);
    if(ft) add_str(&b, "focus_text", ft);
    switch(S.view) {
        case LZ_V_HOME:       add(&b, ",\"page\":%d,\"edit\":%s", S.home_page, lz_home_editing() ? "true" : "false"); break;
        case LZ_V_MESSAGES:   add(&b, ",\"tab\":%d,\"filter\":%d", (int)S.msg_tab, (int)S.msg_filter); break;
        case LZ_V_MESHTASTIC: add(&b, ",\"tab\":%d", S.mt_tab); break;
        case LZ_V_MESHCORE:   add(&b, ",\"tab\":%d", S.mc_tab); break;
        case LZ_V_ONBOARD:    add(&b, ",\"step\":%d", S.ob_step); break;
        case LZ_V_CONVO:
            if(S.convo) add_str(&b, "convo", S.convo->name);
            add(&b, ",\"draft_len\":%d", (int)strlen(S.draft));
            break;
        default: break;
    }
    out[b.n++] = '}';
    out[b.n] = 0;
    return (int)b.n;
}
