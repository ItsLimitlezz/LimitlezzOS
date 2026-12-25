/* Settings -> Meshtastic preset: the preset and the frequency slot. Each change asks once:
 * with the wrong one the device is deaf for Meshtastic. */
#include "../ui.h"
#include "../lq/lq.h"
#include "../../services/mt_preset.h"
#include <stdio.h>
#include <string.h>

typedef enum { M_LIST, M_ASK, M_SLOT } at_t;
static struct {
    unsigned visit;
    at_t at;
    bool offered;                       /* began with the question: back leaves the page */
    const mt_preset_t *p;               /* what is asked about */
    int slot;
    bool typed;                         /* the next digit belongs to it */
    uint32_t shown;                     /* of lz_mt_preset_live() */
} M;

static bool both(void) { return S.net_mt && S.net_mc && LZ_MESHCORE_ENABLED; }

static uint32_t look(void)
{
    int v[4] = { mt_radio().p->num, mt_radio().slot, both(), S.settings.airtime };
    return lz_hash(0, v, sizeof v);
}
bool lz_mt_preset_live(void) { return M.shown == look(); }

static void to(at_t at, int focus)
{
    M.at = at;
    lz_nav_forget_place();
    S.focus = focus;
    lz_rebuild();
}

static int place_of(const mt_preset_t *p)
{
    for(int i = 0; i < MT_PRESETS; i++) if(mt_preset_at(i) == p) return i;
    return 0;
}

static void ask(const mt_preset_t *p, int slot)
{
    M.p = p;
    M.slot = slot;
    to(M_ASK, 0);                       /* on the one that changes nothing */
}

void lz_open_mt_preset(void)
{
    lz_go_focus(LZ_V_MTPRESET, place_of(mt_radio().p));
}

void lz_ask_mt_preset(int preset, int slot)
{
    if(!lz_mt_radio_ok(preset, slot)) return;
    lz_go(LZ_V_MTPRESET);
    M.offered = true;
    ask(mt_preset_by(preset), slot);
}

/* within the page. False: leave it */
bool lz_mt_preset_back(void)
{
    if(S.view != LZ_V_MTPRESET || M.at == M_LIST || M.offered) return false;
    to(M_LIST, M.at == M_SLOT ? MT_PRESETS : place_of(M.p));
    return true;
}

/* it is decided: back to where one came from */
static void leave(int preset, int slot)
{
    M.at = M_LIST;
    lz_mt_radio_set(preset, slot);
    lz_back();
}

static lv_obj_t *text(lv_obj_t *parent, const char *t, lq_ink_t ink)
{
    lv_obj_t *l = lq_label(parent, t, LQ_F_BODY, ink);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    return l;
}

static lv_obj_t *row(lv_obj_t *g, int idx, const char *title, const char *sub)
{
    lv_obj_t *r = lq_row(g, title, sub, S.focus == idx, false);
    lz_nav_track_lens(r, idx, LQ_R_ROW);
    return r;
}

static void warn(lv_obj_t *body, const mt_preset_t *p)
{
    char w[80];
    if(both() && mt_preset_warn(p, S.settings.airtime, w, sizeof w)) text(body, w, LQ_INK_DANGER);
}

/* ===== the list ===== */

static void list_activate(int idx)
{
    if(idx == MT_PRESETS) { M.slot = mt_radio_slot(); M.typed = false; to(M_SLOT, 0); return; }
    const mt_preset_t *p = mt_preset_at(idx);
    if(p == mt_radio().p) lz_back();
    else ask(p, 0);                     /* a slot chosen by hand was for the preset before */
}

static void list(lv_obj_t *body)
{
    text(body, "Use the one the people around you use. With another one you hear nobody, and nobody hears you.", LQ_INK_PRIMARY);
    warn(body, mt_radio().p);
    lv_obj_t *g = lq_group(body);
    for(int i = 0; i < MT_PRESETS; i++) {
        const mt_preset_t *p = mt_preset_at(i);
        lv_obj_t *r = row(g, i, p->name, p->say);
        if(p == mt_radio().p) lq_label(r, LQ_G_CHECK, LQ_I_ROW, LQ_INK_MESH);
    }
    g = lq_group(body);
    char v[24];
    snprintf(v, sizeof v, mt_radio().slot ? "%d" : "Automatic (%d)", mt_radio_slot());
    lv_obj_t *r = row(g, MT_PRESETS, "Frequency slot", NULL);
    lq_row_value(r, v);
    lq_row_chevron(r);
    lz_nav_set(1, MT_PRESETS + 1, list_activate);
}

/* ===== the question ===== */

static void ask_activate(int idx)
{
    if(idx == 1) leave(M.p->num, M.slot);
    else lz_back();
}

static void question(lv_obj_t *body)
{
    char t[200], stay[40], change[40];
    const char *now = mt_radio_name();
    if(M.p == mt_radio().p) {
        snprintf(t, sizeof t, "You then only hear people who use frequency slot %d.", M.slot ? M.slot : mt_preset_auto_slot(M.p, ""));
        snprintf(stay, sizeof stay, "Keep slot %d", mt_radio_slot());
        snprintf(change, sizeof change, "Change the slot");
    } else {
        int n = snprintf(t, sizeof t, "You then hear people who use %s, and no longer those who use %s. "
                                      "Meshtastic messages still waiting are not sent.", M.p->name, now);
        if(M.slot) snprintf(t + n, sizeof t - (size_t)n, " Frequency slot: %d.", M.slot);
        snprintf(stay, sizeof stay, "Stay on %s", now);
        snprintf(change, sizeof change, "Change to %s", M.p->name);
    }
    text(body, t, LQ_INK_PRIMARY);
    warn(body, M.p);
    lv_obj_t *g = lq_group(body);
    row(g, 0, stay, NULL);
    row(g, 1, change, NULL);
    lz_nav_set(1, 2, ask_activate);
}

/* ===== the frequency slot: + and -, or typed ===== */

enum { S_USE, S_MORE, S_LESS, S_MORE10, S_LESS10, S_AUTO, S_ROWS };

static void slot_activate(int idx)
{
    static const int STEP[S_ROWS] = { [S_MORE] = 1, [S_LESS] = -1, [S_MORE10] = 10, [S_LESS10] = -10 };
    int n = mt_preset_slots(mt_radio().p);
    if(idx == S_USE || idx == S_AUTO) {
        if(idx == S_USE && !M.slot) lz_back();             /* nothing typed */
        else leave(mt_radio().p->num, idx == S_USE ? M.slot : 0);
        return;
    }
    M.slot += STEP[idx];
    M.typed = false;
    if(M.slot < 1) M.slot = 1;
    if(M.slot > n) M.slot = n;
    lz_rebuild();
}

bool lz_mt_preset_key(lz_key_t k, char c)
{
    if(S.view != LZ_V_MTPRESET || M.at != M_SLOT) return false;
    if(k == LZ_K_DEL && M.slot) { M.slot /= 10; M.typed = true; }
    else if(k == LZ_K_CHAR && c >= '0' && c <= '9') {
        int v = M.typed ? M.slot * 10 + c - '0' : c - '0';
        if(v > mt_preset_slots(mt_radio().p)) return true;
        M.slot = v;
        M.typed = true;
        S.focus = S_USE;
    } else return false;
    lz_rebuild();
    return true;
}

static void slot(lv_obj_t *body)
{
    const mt_preset_t *p = mt_radio().p;
    char t[120], use[40], automatic[40];
    text(body, "You only hear people who use the same slot. Leave it on automatic, unless your group has agreed on a number.", LQ_INK_PRIMARY);
    if(M.slot) {
        snprintf(t, sizeof t, "%.3f MHz", (double)mt_preset_mhz(p, M.slot));
        snprintf(use, sizeof use, "Use slot %d", M.slot);
    } else {
        snprintf(t, sizeof t, "Type a number from 1 to %d", mt_preset_slots(p));
        snprintf(use, sizeof use, "Change nothing");
    }
    snprintf(automatic, sizeof automatic, "Automatic (%d)", mt_preset_auto_slot(p, ""));
    lv_obj_t *g = lq_group(body);
    row(g, S_USE, use, t);
    static const char *const SAY[] = { [S_MORE] = "One higher", [S_LESS] = "One lower", [S_MORE10] = "Ten higher", [S_LESS10] = "Ten lower" };
    for(int i = S_MORE; i <= S_LESS10; i++) row(g, i, SAY[i], NULL);
    row(g, S_AUTO, automatic, NULL);
    lz_nav_set(1, S_ROWS, slot_activate);
}

void lz_scr_mt_preset(lv_obj_t *root)
{
    if(M.visit != lz_nav_visit()) { M.visit = lz_nav_visit(); M.at = M_LIST; M.offered = false; }
    M.shown = look();
    lv_obj_t *body = lq_body(root, false);
    char sub[40];
    snprintf(sub, sizeof sub, mt_radio().slot ? "%s, slot %d" : "%s", mt_radio_name(), mt_radio().slot);
    if(M.at == M_ASK) question(body);
    else if(M.at == M_SLOT) slot(body);
    else list(body);
    lq_header(root, M.at == M_SLOT ? "Frequency slot" : M.at == M_ASK && M.p == mt_radio().p ? "Change the slot?"
                    : M.at == M_ASK ? "Change the preset?" : "Meshtastic preset", sub, true);
}
