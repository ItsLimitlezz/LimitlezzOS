/* Vertical placement check: --vcheck <dir> [look]
 *
 * Takes the --shots pictures plus some more states, and in each one measures
 * how far the visible content of every bar, pill, button, keycap, badge, tile,
 * chip, field, toggle and list row is from the top and the bottom edge.
 *
 * "Visible" means pixels, not line boxes: a text counts from the top of its
 * capitals to the baseline (descenders hang below, as in any typeface), an icon
 * from its first to its last inked row. An odd spare pixel is allowed on either
 * side, but not on different sides for things next to each other: those would be
 * a whole pixel out of line.
 *
 * Reported: content that is off centre, out of line or cut off, and list ends
 * hidden by the bar at the bottom. VCHECK_DUMP=1 prints every measured object. */
#include "lvgl.h"
#include "ui/ui.h"
#include "ui/theme.h"
#include "ui/data.h"
#include "ui/lq/lq.h"
#include "services/wifi.h"
#include "services/mt_admin.h"
#include "services/mt_channels.h"
#include "services/mt_position.h"
#include "services/mt_preset.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { int y1, y2; bool any; } span_t;      /* rows of the screen, inclusive */

#define BAR_MAX 64            /* higher boxes are cards: their content starts at the top */
#define KEEP    400

static struct { char what[160], where[40]; int n; } g_found[KEEP];
static int g_found_n, g_measured;
static bool g_dump;
static const char *g_shot = "";

/* looked at and left as they are */
static const char *const FINE[] = {
    "25x12 box of icon EA0B",                       /* the bolt sits in the battery: 11 of these 12 rows */
    "cut off: box 7x7 loses 2 rows at the top",     /* the circle that cuts the mute moon out of a disc */
};

static void found(const char *what)
{
    for(size_t i = 0; i < sizeof FINE / sizeof FINE[0]; i++) if(strstr(what, FINE[i])) return;
    for(int i = 0; i < g_found_n; i++)
        if(strcmp(g_found[i].what, what) == 0) { g_found[i].n++; return; }
    if(g_found_n == KEEP) return;
    snprintf(g_found[g_found_n].what, sizeof g_found[0].what, "%s", what);
    snprintf(g_found[g_found_n].where, sizeof g_found[0].where, "%s", g_shot);
    g_found[g_found_n++].n = 1;
}

static void grow(span_t *s, int y1, int y2)
{
    if(!s->any) { s->y1 = y1; s->y2 = y2; s->any = true; return; }
    if(y1 < s->y1) s->y1 = y1;
    if(y2 > s->y2) s->y2 = y2;
}

static bool is_label(const lv_obj_t *o) { return lv_obj_has_class(o, &lv_label_class); }

/* inked rows of a glyph, counted from the top of its line */
static bool glyph_rows(const lv_font_t *f, uint32_t cp, int *top, int *bottom)
{
    lv_font_glyph_dsc_t g;
    if(!lv_font_get_glyph_dsc(f, &g, cp, 0) || !g.box_h || !g.box_w) return false;
    const lv_font_t *rf = g.resolved_font ? g.resolved_font : f;
    const uint8_t *b = lv_font_get_glyph_bitmap(rf, cp);
    if(!b || g.bpp > 8) return false;
    int first = -1, last = -1;
    for(int y = 0; y < g.box_h; y++)
        for(int x = 0; x < g.box_w; x++) {
            int bit = (y * g.box_w + x) * g.bpp;
            int v = (b[bit >> 3] >> (8 - g.bpp - (bit & 7))) & ((1 << g.bpp) - 1);
            if(v * 3 < (1 << g.bpp) - 1) continue;           /* fainter than a third: not seen */
            if(first < 0) first = y;
            last = y;
        }
    if(first < 0) return false;
    int box = f->line_height - f->base_line - g.box_h - g.ofs_y;
    *top = box + first;
    *bottom = box + last;
    return true;
}

/* optical = capitals to baseline where the text has letters or digits; else all ink */
static span_t text_span(const lv_obj_t *l, bool optical)
{
    span_t s = { 0 };
    const char *t = lv_label_get_text(l);
    const lv_font_t *f = lv_obj_get_style_text_font(l, 0);
    int ls = lv_obj_get_style_text_line_space(l, 0), lh = lv_font_get_line_height(f);
    lv_area_t c;
    lv_obj_get_content_coords(l, &c);
    int lines = (lv_area_get_height(&c) + ls + lh / 2) / (lh + ls);
    if(lines < 1) lines = 1;
    int top = 999, bottom = -999;
    /* a lone + or : is drawn as a sign; - * ... keep their usual place in the line */
    bool sign = strcmp(t, "+") == 0 || strcmp(t, ":") == 0;
    for(uint32_t i = 0; t[i]; ) {
        uint32_t cp = _lv_txt_encoded_next(t, &i);
        int a, b;
        if(cp >= 0xE000 && cp < 0xF900) sign = true;                       /* icons */
        if(cp > ' ' && glyph_rows(f, cp, &a, &b)) { if(a < top) top = a; if(b > bottom) bottom = b; }
    }
    if(top > bottom) return s;
    int a, b;
    if(optical && !sign && (glyph_rows(f, 'H', &a, &b) || glyph_rows(f, '0', &a, &b))) { top = a; bottom = b; }
    grow(&s, c.y1 + top, c.y1 + (lines - 1) * (lh + ls) + bottom);
    return s;
}

static bool painted(const lv_obj_t *o)
{
    if(is_label(o)) return false;
    if(lv_obj_has_class(o, &lv_arc_class)) return true;
    return lv_obj_get_style_bg_opa(o, 0) > 8 ||
           (lv_obj_get_style_border_width(o, 0) > 0 && lv_obj_get_style_border_opa(o, 0) > 8
            && lv_obj_get_style_border_side(o, 0) == LV_BORDER_SIDE_FULL);
}

static bool in_flow(const lv_obj_t *o)
{
    return !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) && !lv_obj_has_flag(o, LV_OBJ_FLAG_IGNORE_LAYOUT)
        && !lv_obj_has_flag(o, LV_OBJ_FLAG_FLOATING);
}

static span_t ink(const lv_obj_t *o)
{
    span_t s = { 0 };
    if(is_label(o)) return text_span(o, true);
    if(painted(o)) {
        if(lv_obj_get_height(o) > 1) grow(&s, o->coords.y1, o->coords.y2);   /* 1 px = highlight line */
        return s;
    }
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) {
        const lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        lv_align_t a = lv_obj_get_style_align(c, 0);       /* badges and dots in a corner do not count */
        if(!in_flow(c) || a == LV_ALIGN_TOP_RIGHT || a == LV_ALIGN_BOTTOM_RIGHT) continue;
        span_t k = ink(c);
        if(k.any) grow(&s, k.y1, k.y2);
    }
    return s;
}

/* the first text in it, to say which one it is; icons as their code point */
static bool name_of(const lv_obj_t *o, char *out, size_t cap)
{
    if(is_label(o)) {
        const char *t = lv_label_get_text(o);
        uint32_t i = 0, cp = t[0] ? _lv_txt_encoded_next(t, &i) : 0;
        if(cp >= 0xE000) snprintf(out, cap, "icon %X", (unsigned)cp);
        else snprintf(out, cap, "'%.18s'", t);
        for(char *p = out; *p; p++) if(*p == '\n') *p = ' ';
        return cp != 0;
    }
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++)
        if(name_of(lv_obj_get_child(o, (int32_t)i), out, cap)) return true;
    snprintf(out, cap, "box %dx%d", (int)lv_obj_get_width(o), (int)lv_obj_get_height(o));
    return false;
}

/* returns above - below; 0 if there is nothing to see */
static int measure(const lv_obj_t *box, const lv_obj_t *item, span_t s)
{
    if(!s.any) return 0;
    g_measured++;
    lv_area_t e = box->coords;
    if(!painted(box)) {                                /* no edges to see: inside its padding */
        lv_obj_get_content_coords(box, &e);
        if(lv_obj_get_style_height(box, 0) == LV_SIZE_CONTENT && box == item) return 0;
    }
    int above = s.y1 - e.y1, below = e.y2 - s.y2;
    char in[40], it[40], line[120];
    name_of(box, in, sizeof in);
    name_of(item, it, sizeof it);
    snprintf(line, sizeof line, "off centre: %dx%d box of %s: %s %d above, %d below",
             (int)lv_obj_get_width(box), (int)lv_obj_get_height(box), in, it, above, below);
    if(g_dump) printf("%s: %s\n", g_shot, line + 12);
    if(abs(above - below) > 1) found(line);
    return above - below;
}

static void centre_check(const lv_obj_t *o)
{
    if(is_label(o) || lv_obj_get_height(o) > BAR_MAX || lv_obj_get_height(o) < 3) return;
    uint32_t n = lv_obj_get_child_cnt(o);
    if(lv_obj_get_style_layout(o, 0) == LV_LAYOUT_FLEX) {
        lv_flex_flow_t fl = lv_obj_get_style_flex_flow(o, 0);
        if(fl & _LV_FLEX_COLUMN) {
            if(painted(o)) {
                span_t all = { 0 };
                for(uint32_t i = 0; i < n; i++) {
                    const lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
                    span_t s = in_flow(c) ? ink(c) : (span_t){ 0 };
                    if(s.any) grow(&all, s.y1, s.y2);
                }
                measure(o, o, all);
            }
        } else if(lv_obj_get_style_flex_cross_place(o, 0) != LV_FLEX_ALIGN_END) {
            const lv_obj_t *high = NULL, *low = NULL;
            for(uint32_t i = 0; i < n; i++) {
                const lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
                if(!in_flow(c) || !ink(c).any) continue;
                int d = measure(o, c, ink(c));
                if(d == -1) high = c;
                if(d == 1) low = c;
            }
            /* small print in a keycap has the baseline of the text beside it */
            const lv_obj_t *plain = NULL, *cap = NULL;
            for(uint32_t i = 0; i < n; i++) {
                const lv_obj_t *c = lv_obj_get_child(o, (int32_t)i), *k = lv_obj_get_child_cnt(c) == 2 ? lv_obj_get_child(c, 1) : NULL;
                if(!in_flow(c)) continue;
                if(is_label(c) && lv_font_get_line_height(lv_obj_get_style_text_font(c, 0)) == 13) plain = c;
                if(k && is_label(k) && lv_obj_get_height(c) == LQ_KEYCAP_MIN + 2) cap = k;
            }
            if(plain && cap && ink(plain).y2 != ink(cap).y2) {
                char a[40], b[40], line[160];
                name_of(plain, a, sizeof a); name_of(cap, b, sizeof b);
                snprintf(line, sizeof line, "baseline: keycap %s is %d px lower than %s", b, ink(cap).y2 - ink(plain).y2, a);
                found(line);
            }
            if(high && low) {
                char in[40], a[40], b[40], line[160];
                name_of(o, in, sizeof in); name_of(high, a, sizeof a); name_of(low, b, sizeof b);
                snprintf(line, sizeof line, "out of line: %dx%d box of %s: %s sits 1 px higher than %s",
                         (int)lv_obj_get_width(o), (int)lv_obj_get_height(o), in, a, b);
                found(line);
            }
        }
        return;
    }
    int texts = 0;
    for(uint32_t i = 0; i < n; i++) texts += is_label(lv_obj_get_child(o, (int32_t)i));
    for(uint32_t i = 0; i < n; i++) {
        const lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if(lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) continue;
        lv_align_t a = lv_obj_get_style_align(c, 0);
        bool mid = a == LV_ALIGN_CENTER || a == LV_ALIGN_LEFT_MID || a == LV_ALIGN_RIGHT_MID;
        if(mid || (painted(o) && is_label(c) && texts == 1 && lv_obj_get_height(o) <= 40)) measure(o, c, ink(c));
    }
}

/* clip = what the parents let through; body = inside the scrolling list */
static void walk(const lv_obj_t *o, int c1, int c2)
{
    if(lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) || o->coords.y2 < 0 || o->coords.y1 >= LZ_H) return;
    if(lv_obj_get_style_opa(o, 0) < 8) return;
    span_t s = { 0 };
    if(is_label(o)) s = text_span(o, false);
    else if(painted(o)) grow(&s, o->coords.y1, o->coords.y2);
    if(is_label(o)) {                                  /* the label cuts off its own text too */
        if(o->coords.y1 > c1) c1 = o->coords.y1;
        if(o->coords.y2 < c2) c2 = o->coords.y2;
    }
    if(s.any && (s.y1 < c1 || s.y2 > c2)) {
        char nm[40], line[120];
        name_of(o, nm, sizeof nm);
        snprintf(line, sizeof line, "cut off: %s loses %d rows at the top, %d at the bottom", nm,
                 s.y1 < c1 ? c1 - s.y1 : 0, s.y2 > c2 ? s.y2 - c2 : 0);
        found(line);
    }
    const lv_obj_t *p = lv_obj_get_parent(o);           /* a box that lost its label's width */
    if(is_label(o) && p && lv_obj_get_width(o) > lv_obj_get_width(p)
       && !lv_obj_has_flag(p, LV_OBJ_FLAG_SCROLLABLE) && !lv_obj_has_flag(p, LV_OBJ_FLAG_OVERFLOW_VISIBLE)) {
        char nm[40], line[120];
        name_of(o, nm, sizeof nm);
        snprintf(line, sizeof line, "cut off sideways: %s is %d px wide in a %d px box", nm,
                 (int)lv_obj_get_width(o), (int)lv_obj_get_width(p));
        found(line);
    }
    centre_check(o);
    if(!lv_obj_has_flag(o, LV_OBJ_FLAG_OVERFLOW_VISIBLE)) {
        if(lv_obj_has_flag(o, LV_OBJ_FLAG_SCROLLABLE)) { c1 = -9999; c2 = 9999; }
        else { if(o->coords.y1 > c1) c1 = o->coords.y1; if(o->coords.y2 < c2) c2 = o->coords.y2; }
    }
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) walk(lv_obj_get_child(o, (int32_t)i), c1, c2);
}

/* characters that the font of their label does not have: drawn as empty boxes */
static int g_boxes;
static void glyph_walk(const lv_obj_t *o, const char *shot)
{
    if(lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    if(is_label(o)) {
        const char *t = lv_label_get_text(o);
        const lv_font_t *f = lv_obj_get_style_text_font(o, 0);
        lv_font_glyph_dsc_t g;
        for(uint32_t i = 0; t[i]; ) {
            uint32_t cp = _lv_txt_encoded_next(t, &i);
            if(cp < ' ' || (lv_font_get_glyph_dsc(f, &g, cp, 0) && !g.is_placeholder)) continue;
            printf("FAIL: %s: no U+%04X in the %d px font of '%s'\n", shot, (unsigned)cp, (int)lv_font_get_line_height(f), t);
            g_boxes++;
            break;
        }
    }
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) glyph_walk(lv_obj_get_child(o, (int32_t)i), shot);
}
int glyph_check(const char *shot)                       /* how many labels so far */
{
    glyph_walk(lz_ui_root(), shot);
    glyph_walk(lv_layer_top(), shot);
    glyph_walk(lv_layer_sys(), shot);
    return g_boxes;
}

void vcheck_scan(const char *shot)
{
    g_shot = shot;
    lv_obj_update_layout(lz_ui_root());
    walk(lz_ui_root(), 0, LZ_H - 1);
    walk(lv_layer_top(), 0, LZ_H - 1);
    walk(lv_layer_sys(), 0, LZ_H - 1);
}

/* scroll the list to its end: is the last thing in it free of the bar at the bottom? */
static void end_check(void (*pump)(int), void (*shot)(const char *), const char *name)
{
    lv_obj_t *root = lz_ui_root(), *body = NULL;
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(root) && !body; i++)
        if(lv_obj_has_flag(lv_obj_get_child(root, (int32_t)i), LV_OBJ_FLAG_SCROLLABLE)) body = lv_obj_get_child(root, (int32_t)i);
    if(!body) return;
    for(int k = 0; k < 6; k++) { lv_obj_scroll_to_y(body, LV_COORD_MAX, LV_ANIM_OFF); pump(30); }
    pump(400);                                   /* at rest: LVGL has drawn the whole list again */
    lv_obj_update_layout(root);
    span_t s = { 0 };
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(body); i++) {
        const lv_obj_t *c = lv_obj_get_child(body, (int32_t)i);
        if(!lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) grow(&s, c->coords.y1, c->coords.y2);
    }
    int bar = LZ_H;
    for(uint32_t i = lv_obj_get_index(body) + 1; i < lv_obj_get_child_cnt(root); i++) {
        const lv_obj_t *c = lv_obj_get_child(root, (int32_t)i);
        if(c->coords.y1 > LZ_H / 2 && c->coords.y1 < bar) bar = c->coords.y1;
    }
    if(!s.any) return;
    int gap = bar - 1 - s.y2;
    if(g_dump) printf("%s: list ends %d px above %s\n", name, gap, bar == LZ_H ? "the screen edge" : "the bar");
    if(gap < 4) {
        char line[120];
        snprintf(line, sizeof line, "list end: %s ends %d px above %s", name, gap, bar == LZ_H ? "the screen edge" : "the bar");
        g_shot = name;
        found(line);
    }
    shot(name);
}

static void at(lz_view_t v, int focus) { S.view = v; S.focus = focus; lz_nav_forget_place(); lz_rebuild(); }

/* states --shots does not show */
void vcheck_states(void (*pump)(int), void (*shot)(const char *))
{
    static const struct { lz_view_t v; const char *name; } ENDS[] = {
        { LZ_V_MESSAGES, "v-end-messages" }, { LZ_V_CONVO, "v-end-convo" }, { LZ_V_MESHTASTIC, "v-end-meshtastic" },
        { LZ_V_MESHCORE, "v-end-meshcore" }, { LZ_V_CONTACTS, "v-end-contacts" }, { LZ_V_CONTACT, "v-end-contact" },
        { LZ_V_SETTINGS, "v-end-settings" }, { LZ_V_SYSTEM, "v-end-system" }, { LZ_V_TERMINAL, "v-end-terminal" },
        { LZ_V_FILES, "v-end-files" }, { LZ_V_WIFI, "v-end-wifi" }, { LZ_V_TZPICK, "v-end-tz" }, { LZ_V_MTPRESET, "v-end-preset" },
        { LZ_V_APPSTORE, "v-end-store" }, { LZ_V_LOCALAPP, "v-end-local-app" },
    };
    S.msg_tab = LZ_TAB_DMS; S.msg_filter = LZ_FILT_ALL; S.mt_tab = S.mc_tab = 0;
    S.convo = lz_svc_thread_at(0);
    for(size_t i = 0; i < sizeof ENDS / sizeof ENDS[0]; i++) {
        if(ENDS[i].v == LZ_V_CONVO) lz_svc_open_thread(S.convo);
        at(ENDS[i].v, 0); pump(40);
        end_check(pump, shot, ENDS[i].name);
    }
    S.hints = true;                                    /* '?' mode puts a bar over the list */
    at(LZ_V_MESSAGES, 0); pump(40); end_check(pump, shot, "v-end-messages-hints");
    at(LZ_V_MESHCORE, 0); pump(40); shot("v-meshcore-hints");
    S.hints = false;

    at(LZ_V_MESHTASTIC, 1); pump(40); shot("v-meshtastic-ble");
    S.mt_tab = 1; at(LZ_V_MESHTASTIC, 0); pump(40); shot("v-meshtastic-channels"); S.mt_tab = 0;
    S.mc_tab = 1; at(LZ_V_MESHCORE, 0); pump(40); shot("v-meshcore-rooms"); S.mc_tab = 0;
    lz_ui_key(LZ_K_ENTER, 0); pump(40); shot("v-meshcore-advert-note");
    for(int f = 0; f < 8; f++) {
        char n[24]; snprintf(n, sizeof n, "v-control-%d", f);
        at(LZ_V_CONTROL, f); pump(40); shot(n);
    }

    snprintf(S.search_q, sizeof S.search_q, "%s", ""); at(LZ_V_SEARCH, 0); pump(40); shot("v-search-empty");
    snprintf(S.search_q, sizeof S.search_q, "zzzzqy"); at(LZ_V_SEARCH, 0); pump(40); shot("v-search-none");
    snprintf(S.search_q, sizeof S.search_q, "e"); at(LZ_V_SEARCH, 0); pump(40); end_check(pump, shot, "v-end-search");

    S.wifi_pw_mode = true; S.draft[0] = 0;
    snprintf(S.wifi_pw_ssid, sizeof S.wifi_pw_ssid, "A very long network name, gjpqy");
    at(LZ_V_WIFI, 0); pump(40); shot("v-wifi-dialog-empty");
    S.wifi_pw_mode = false;
    lz_wifi_set_enabled(false); at(LZ_V_WIFI, 0); pump(40); shot("v-wifi-off");

    /* long names, many unread, muted */
    lz_node_rt *n = lz_svc_node_by_name("Ava Reyes");
    lz_thread_rt *t = n ? lz_svc_thread_for_node(n) : NULL;
    if(n && t) {
        char keep[2][64];
        snprintf(keep[0], sizeof keep[0], "%s", n->name); snprintf(keep[1], sizeof keep[1], "%s", t->name);
        snprintf(n->name, sizeof n->name, "Gipsy Joe Quayle of Upper Yelping Gap");
        snprintf(t->name, sizeof t->name, "Gipsy Joe Quayle of Upper Yelping Gap");
        S.contact_sel = n; S.convo = t; t->unread = 128;
        at(LZ_V_MESSAGES, 0); pump(40); shot("v-long-messages");
        at(LZ_V_HOME, 0); pump(40); shot("v-long-home");
        at(LZ_V_LOCK, 0); pump(40); shot("v-long-lock");
        t->unread = 5; lz_svc_toggle_mute(t);
        at(LZ_V_MESSAGES, 1); pump(40); shot("v-muted");
        lz_svc_toggle_mute(t); t->unread = 0;
        lz_svc_open_thread(t); at(LZ_V_CONVO, 0); pump(40); shot("v-long-convo");
        at(LZ_V_CONTACT, 0); pump(40); shot("v-long-contact");
        at(LZ_V_CONTACTS, 0); pump(40); shot("v-long-contacts");
        at(LZ_V_MESHTASTIC, 3); pump(40); shot("v-long-meshtastic");
        snprintf(n->name, sizeof n->name, "%s", keep[0]); snprintf(t->name, sizeof t->name, "%s", keep[1]);
    }

    /* a trace: asked, answered (or not), and what the contact page says of it */
    {
        extern void sim_pass(uint32_t ms);
        extern void sim_backend_mute(bool on);
        lz_node_rt *n = lz_svc_node_by_name("Ava Reyes"), *b = lz_svc_node_by_name("Base-01");
        S.net_mt = true; lz_apply_networks();
        S.nav_depth = 0; S.view = LZ_V_CONTACT; S.contact_sel = n;
        if(n) {
            lz_open_trace(n); pump(40); shot("v-trace-asking");
            at(LZ_V_CONTACT, 2); pump(40); shot("v-trace-contact-asking");
            for(int i = 0; i < 8; i++) sim_pass(500);
            at(LZ_V_CONTACT, 2); pump(40); shot("v-trace-contact-wait");
            lz_open_trace(n); pump(40); shot("v-trace-done");
            end_check(pump, shot, "v-trace-end");
        }
        if(b) {
            lz_open_trace(b); pump(40); shot("v-trace-never");
            for(int i = 0; i < 62; i++) sim_pass(500);
            sim_backend_mute(true);
            lz_open_trace(b);
            for(int i = 0; i < 130; i++) sim_pass(500);
            at(LZ_V_TRACE, 0); pump(40); shot("v-trace-silent");
            sim_backend_mute(false);
            S.contact_sel = b; at(LZ_V_CONTACT, 1); pump(40); shot("v-trace-contact-router");
        }
        S.contact_sel = n;
        if(n) {
            lz_node_rt was = *n;
            static const uint8_t K[2][32] = { { 0x5b, 0x91, 0x3e, 0xd7 }, { 0xc4, 0x0d, 0x77, 0xa2 } };
            if(!n->has_key) lz_core_on_pubkey(n->num, K[0]);
            lz_core_on_pubkey(n->num, K[1]);
            at(LZ_V_CONTACT, 2); pump(40); shot("v-key-contact");
            lz_open_key(n); pump(40); shot("v-key");
            end_check(pump, shot, "v-key-end");
            lz_svc_key_answer(n, K[1], false);
            at(LZ_V_CONTACT, 2); pump(40); shot("v-key-contact-kept");
            *n = was;
        }
    }

    /* onboarding, every step, both ends */
    for(int step = 0; step < 4; step++) {
        char nm[32]; snprintf(nm, sizeof nm, "v-onboard-%d", step);
        S.ob_step = step;
        snprintf(S.ob_long, sizeof S.ob_long, "Gipsy Joe Quayle");
        snprintf(S.ob_short, sizeof S.ob_short, "GJQY");
        snprintf(S.draft, LZ_DRAFT_MAX, "%s", step == 0 ? "Gipsy Joe" : step == 1 ? "GJQY" : "");
        at(LZ_V_ONBOARD, step == 2 ? 1 : 0); pump(40); shot(nm);
    }
    S.draft[0] = 0; S.cal_step = 0;
    at(LZ_V_TOUCHCAL, 0); pump(40); shot("v-touch-calibration");

    /* private channels: the tab, adding one in each way, the page of one */
    static const char *const LINK = "https://meshtastic.org/e/#CgUYASIBAQ";
    uint32_t ids[7] = { 0 }, id;
    S.mt_tab = 1; at(LZ_V_MESHTASTIC, 0); pump(40); shot("v-channels-none");
    at(LZ_V_CHANNEL_ADD, 0); pump(40); shot("v-channel-add");
    for(int way = 0; way < 3; way++) {
        char nm[40];
        S.view = LZ_V_MESHTASTIC; S.nav_depth = 0;
        lz_go(LZ_V_CHANNEL_ADD);
        S.focus = way; lz_ui_key(LZ_K_ENTER, 0); pump(40);
        snprintf(nm, sizeof nm, "v-channel-add-%d-empty", way); shot(nm);
        for(const char *k = way == 2 ? LINK : "Hike"; *k; k++) lz_ui_key(LZ_K_CHAR, *k);
        if(way == 1) {
            lz_ui_key(LZ_K_ENTER, 0);
            for(const char *k = "not a key"; *k; k++) lz_ui_key(LZ_K_CHAR, *k);
        }
        pump(40); snprintf(nm, sizeof nm, "v-channel-add-%d", way); shot(nm);
        if(!way) continue;
        lz_ui_key(LZ_K_ENTER, 0); pump(40);
        snprintf(nm, sizeof nm, "v-channel-add-%d-error", way); shot(nm);
    }
    lz_chan_new("Family", &ids[0]);
    lz_chan_join("Club", "AQ==", &ids[1]);
    for(int i = 2; i < 5; i++) { char nm[12]; snprintf(nm, sizeof nm, "Trail %d", i); lz_chan_new(nm, &ids[i]); }
    at(LZ_V_MESHTASTIC, 1); pump(40); shot("v-channels");
    for(int i = 5; i < 7; i++) { char nm[12]; snprintf(nm, sizeof nm, "Trail %d", i); lz_chan_new(nm, &ids[i]); }
    at(LZ_V_MESHTASTIC, 7); pump(40); shot("v-channels-full");
    for(int i = 0; i < 2; i++) {
        static const char *const PAGE[] = { "page", "qr", "key", "where", "leave" };
        for(int p = 0; p < 5; p++) {
            char nm[40]; snprintf(nm, sizeof nm, "v-channel-%s-%s", i ? "open" : "private", PAGE[p]);
            S.view = LZ_V_MESHTASTIC; S.nav_depth = 0;
            lz_open_channel(ids[i], !p && !i ? "The channel is ready. Share it so that others can join." : NULL);
            if(p) { S.focus = p; lz_ui_key(LZ_K_ENTER, 0); }
            pump(40); shot(nm);
        }
        lz_ui_key(LZ_K_BACK, 0);
        S.focus = 0; lz_ui_key(LZ_K_ENTER, 0); pump(40); shot(i ? "v-channel-open-chat" : "v-channel-private-chat");
    }
    S.msg_tab = LZ_TAB_CHANNELS; at(LZ_V_MESSAGES, 0); pump(40); shot("v-messages-private");
    for(int i = 0; i < 7; i++) if((id = ids[i]) != 0) lz_chan_leave(id);
    S.convo = NULL; S.mt_tab = 0;

    /* the phone app: its page, the PIN, the note */
    extern uint32_t sim_pair_pin;
    extern int sim_pair_phones;
    at(LZ_V_MESHTASTIC, 2); pump(40); shot("v-phone-row");
    for(int k = 0; k < 3; k++) {
        static const char *const PAGE[] = { "v-phone-none", "v-phone-two", "v-phone-full" };
        sim_pair_phones = k * 2 + (k == 2) * 2;
        lz_mtc_ble_set_enabled(k > 0);
        at(LZ_V_COMPANION, k); pump(40); shot(PAGE[k]);
        if(k == 2) end_check(pump, shot, "v-end-phone");
    }
    lz_ui_key(LZ_K_ENTER, 0); pump(40); shot("v-phone-forget");
    S.focus = 1; lz_ui_key(LZ_K_ENTER, 0); pump(40); shot("v-phone-forgotten");
    lz_mtc_ble_set_enabled(false);
    sim_pair_pin = 407218; pump(400); shot("v-phone-pin");
    at(LZ_V_LOCK, 0); pump(40); shot("v-phone-pin-locked");
    sim_pair_pin = 0; pump(400);
    at(LZ_V_HOME, 0);
    lz_phone_note("name"); pump(40); shot("v-phone-note");
    lz_phone_note("name, channels, position sharing, fixed position, transmit power, clock format, GPS off, preset LongModerate, frequency slot 208, contacts, muted chats, time"); pump(40); shot("v-phone-note-long");
    pump(7000);

    /* where we are: not known, known, typing one in; who may know it; how far away someone is */
    #define TYPE(s) do { for(const char *k = s; *k; k++) lz_ui_key(LZ_K_CHAR, *k); } while(0)
    lz_pos_forget();
    lz_open_channel(0, NULL); pump(40); shot("v-longfast");
    S.focus = 1; lz_ui_key(LZ_K_ENTER, 0); pump(40); shot("v-longfast-where");
    lz_ui_key(LZ_K_BACK, 0);
    at(LZ_V_POSITION, 0); pump(40); shot("v-position-none");
    lz_ui_key(LZ_K_ENTER, 0); pump(40); shot("v-position-type-empty");
    TYPE("here"); lz_ui_key(LZ_K_ENTER, 0); pump(40); shot("v-position-type-error");
    for(int i = 0; i < 4; i++) lz_ui_key(LZ_K_DEL, 0);
    TYPE("47.36667, 8.55"); pump(40); shot("v-position-type");
    lz_ui_key(LZ_K_ENTER, 0); pump(40); shot("v-position");
    lz_pos_share_set(0, 13);
    lz_open_channel(0, NULL); pump(40); shot("v-longfast-shared");
    S.focus = 1; lz_ui_key(LZ_K_ENTER, 0); pump(40); shot("v-longfast-where-shared");
    at(LZ_V_POSITION, 1); pump(40); shot("v-position-shared");
    at(LZ_V_SETTINGS, LZ_SET_POS); pump(40); shot("v-settings-position");
    if((n = lz_svc_node_by_name("Ava Reyes")) != NULL) {
        lz_node_rt keep = *n;
        n->pos_flags = LZ_NODE_POS_VALID | LZ_NODE_POS_ALT | LZ_NODE_POS_PREC;
        n->lat_i = 474100000; n->lon_i = 85900000; n->alt_m = 512; n->precision_bits = 13; n->pos_time = lz_svc_epoch() - 720;
        S.contact_sel = n;
        at(LZ_V_CONTACT, 0); pump(40); shot("v-contact-distance");
        at(LZ_V_MESHTASTIC, 2); pump(40); shot("v-meshtastic-distance");
        *n = keep;
    }
    lz_pos_share_set(0, 0);
    lz_pos_forget();
    /* the Meshtastic preset: the list, the question, the frequency slot, a channel from elsewhere */
    {
        bool mt = S.net_mt, mc = S.net_mc;
        S.net_mt = true; S.net_mc = LZ_MESHCORE_ENABLED;
        S.view = LZ_V_SETTINGS; S.nav_depth = 0; lz_open_mt_preset(); pump(40); shot("v-preset");
        S.focus = 1; lz_ui_key(LZ_K_ENTER, 0); pump(40); shot("v-preset-ask");
        lz_ui_key(LZ_K_BACK, 0);
        S.focus = 9; lz_rebuild(); pump(40); shot("v-preset-slot-row");
        lz_ui_key(LZ_K_ENTER, 0); pump(40); shot("v-preset-slot");
        lz_ui_key(LZ_K_DEL, 0); lz_ui_key(LZ_K_DEL, 0); pump(40); shot("v-preset-slot-empty");
        lz_mt_radio_set(1, 208);
        S.view = LZ_V_SETTINGS; S.nav_depth = 0; lz_open_mt_preset(); pump(40); shot("v-preset-longslow");
        at(LZ_V_SETTINGS, LZ_SET_MT_PRESET); pump(40); shot("v-settings-preset");
        S.view = LZ_V_MESHTASTIC; S.nav_depth = 0; S.mt_tab = 1; lz_go(LZ_V_CHANNEL_ADD);
        S.focus = 2; lz_ui_key(LZ_K_ENTER, 0);
        for(const char *k = "#CgoSBQECAwQFGgFBEgoIATgBQANIAVgU"; *k; k++) lz_ui_key(LZ_K_CHAR, *k);
        lz_ui_key(LZ_K_ENTER, 0); pump(40); shot("v-preset-elsewhere");
        while(lz_chan_at(0) && lz_chan_leave(lz_chan_at(0)->id) == LZ_CHAN_OK) {}
        S.view = LZ_V_MESHTASTIC; S.nav_depth = 0; lz_go(LZ_V_CHANNEL_ADD);
        S.focus = 2; lz_ui_key(LZ_K_ENTER, 0);
        for(const char *k = "#CgMSAQESCggBOAFAA0gBWBQ"; *k; k++) lz_ui_key(LZ_K_CHAR, *k);
        lz_ui_key(LZ_K_ENTER, 0); pump(40); shot("v-preset-public-link");
        lz_mt_radio_set(0, 0);
        S.net_mt = mt; S.net_mc = mc; S.mt_tab = 0;
    }

    /* files on the card that cannot be read; no card at all */
    static const unsigned HELD[] = { LZ_FILE_SETTINGS, LZ_FILE_IDENTITY, LZ_FILE_MC_KEY, LZ_FILE_MT_KEY,
                                     LZ_FILE_THREADS, LZ_FILE_NODES, LZ_FILE_HOME, LZ_FILE_CHANNELS, LZ_FILE_CHATS, LZ_FILE_POSITION };
    enum { HELD_N = sizeof HELD / sizeof HELD[0] };
    for(int i = 0; i < HELD_N; i++) lz_store_hold(HELD[i], true, "test");
    at(LZ_V_LOCK, 0); pump(40); shot("v-storage-lock");
    at(LZ_V_SETTINGS, LZ_SET_CARD); pump(40); shot("v-storage-settings");
    for(int i = 0; i <= HELD_N; i++) {
        char nm[32]; snprintf(nm, sizeof nm, "v-storage-%d", i);
        S.view = LZ_V_SETTINGS; lz_go(LZ_V_STORAGE);
        if(i) { S.focus = i; lz_ui_key(LZ_K_ENTER, 0); }
        pump(40); shot(nm);
    }
    for(int i = 0; i < HELD_N; i++) lz_store_hold(HELD[i], false, "test");

    /* nothing saved, nothing heard */
    const lz_node_rt *ns; int nn = lz_svc_nodes(&ns);
    for(int i = 0; i < nn; i++) ((lz_node_rt *)&ns[i])->contact = false;
    at(LZ_V_CONTACTS, 0); pump(40); shot("v-contacts-empty");
    S.net_mc = false; at(LZ_V_MESHCORE, 0); pump(40); shot("v-meshcore-off");
    S.net_mt = false; at(LZ_V_SETTINGS, 0); pump(40); shot("v-settings-nets-off");
    S.msg_filter = LZ_FILT_MC; at(LZ_V_MESSAGES, 0); pump(40); shot("v-messages-filtered");
    S.msg_filter = LZ_FILT_ALL; S.net_mt = S.net_mc = true;
}

int vcheck_report(void)
{
    printf("\nVERTICAL CHECK, look %d: %d measured, %d different findings\n", (int)lq_look(), g_measured, g_found_n);
    for(int i = 0; i < g_found_n; i++) printf("  %3dx %-24s %s\n", g_found[i].n, g_found[i].where, g_found[i].what);
    return g_found_n;
}

void vcheck_init(void) { g_dump = getenv("VCHECK_DUMP") != NULL; }
