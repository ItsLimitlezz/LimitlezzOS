/* Settings -> My position: where the device thinks it is, who told it, typing a place in,
 * and forgetting it. The coordinates are on the screen only: their labels carry
 * LZ_FLAG_SECRET. Who may know it is set on the page of each channel (scr_channels.c). */
#include "../ui.h"
#include "../lq/lq.h"
#include "../../services/gps.h"
#include "../../services/mt_channels.h"
#include "../../services/mt_position.h"
#include <stdio.h>
#include <string.h>

enum { AT_PAGE, AT_TYPE };
enum { ROW_TYPE, ROW_FORGET };
#define COORDS "%.5f, %.5f"
static struct {
    int  at;
    char buf[48];                       /* what is typed */
    const char *note, *error;
    uint32_t shown;
    lv_obj_t *box, *label, *err, *from, *coords;
} P;

static lv_obj_t *text(lv_obj_t *parent, const char *t, lq_ink_t ink)
{
    lv_obj_t *l = lq_label(parent, t, LQ_F_BODY, ink);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    return l;
}

const char *lz_position_from(void)
{
    static const char *const FROM[] = { "Not known", "GPS", "Phone", "Typed in" };
    lz_pos_t p;
    return FROM[lz_pos_get(&p) ? p.src : LZ_POS_NONE];
}

/* "From the GPS, 12 min ago" */
static void from_text(const lz_pos_t *p, char *out, size_t cap)
{
    static const char *const FROM[] = { "", "From the GPS", "From the phone", "Typed in" };
    char age[32];
    lz_pos_age(p, age, sizeof age);
    if(age[0] >= 'A' && age[0] <= 'Z') age[0] += 32;
    snprintf(out, cap, "%s, %s", FROM[p->src], age);
}

static int shared_channels(void)
{
    int n = lz_pos_share(0) > 0;
    const mt_channel_t *c;
    for(int i = 0; (c = lz_chan_at(i)) != NULL; i++) n += lz_pos_share(c->id) > 0;
    return n;
}

/* what needs a rebuild when it changes */
static uint32_t look(void)
{
    lz_pos_t p;
    int v[4] = { lz_pos_get(&p) ? p.src : 0, 0, lz_pos_ready(), shared_channels() };
    v[1] = v[0] && p.old;
    char gps[32] = "";
    if(!v[0]) lz_gps_text(gps, sizeof gps);
    return lz_hash(lz_hash(0, v, sizeof v), gps, strlen(gps));
}

static void show(lv_obj_t *l, const char *t)
{
    if(l && strcmp(t, lv_label_get_text(l))) lv_label_set_text(l, t);
}

bool lz_position_live(void)
{
    if(P.at == AT_TYPE) return true;
    if(look() != P.shown) return false;
    lz_pos_t p;
    char t[64];
    if(!lz_pos_get(&p)) return true;
    from_text(&p, t, sizeof t);
    show(P.from, t);
    snprintf(t, sizeof t, COORDS, (double)p.lat_i * 1e-7, (double)p.lon_i * 1e-7);
    show(P.coords, t);
    return true;
}

bool lz_position_typing(void) { return S.view == LZ_V_POSITION && P.at == AT_TYPE; }

/* Called at each screen build: what was typed does not outlive the screen */
void lz_position_tidy(void)
{
    static unsigned visit;
    if(S.view == LZ_V_POSITION && visit == lz_nav_visit()) return;
    visit = lz_nav_visit();
    memset(&P, 0, sizeof P);
}

static void go(int at, const char *note)
{
    P.at = at;
    P.note = note;
    P.error = NULL;
    memset(P.buf, 0, sizeof P.buf);
    lz_nav_forget_place();
    S.focus = 0;
    lz_rebuild();
}

static void submit(void)
{
    if(!P.buf[0]) return;
    lz_pos_result_t r = lz_pos_type(P.buf);
    if(r == LZ_POS_OK || r == LZ_POS_CARD_LATER) { go(AT_PAGE, r == LZ_POS_OK ? NULL : lz_pos_result_text(r)); return; }
    P.error = lz_pos_result_text(r);
    lz_rebuild();
}

/* Back from typing. False: leave the screen */
bool lz_position_back(void)
{
    if(!lz_position_typing()) return false;
    go(AT_PAGE, NULL);
    return true;
}
static void cancel(void) { lz_position_back(); }

void lz_position_key(lz_key_t k, char c)
{
    size_t n = strlen(P.buf);
    if(k == LZ_K_ENTER) { submit(); return; }
    if(k == LZ_K_BACK || (k == LZ_K_DEL && !n)) { lz_position_back(); return; }
    if(k == LZ_K_DEL) P.buf[n - 1] = 0;
    else if(k == LZ_K_CHAR && c >= 32 && c < 127 && n + 1 < sizeof P.buf) P.buf[n] = c;
    else return;
    if(!n || !P.buf[0]) { lz_rebuild(); return; }       /* the example has another ink */
    lv_label_set_text(P.label, P.buf);
    if(P.error) { P.error = NULL; lv_label_set_text(P.err, ""); }
}

static void activate(int idx)
{
    if(idx == ROW_TYPE) { go(AT_TYPE, NULL); return; }
    lz_pos_result_t r = lz_pos_forget();
    go(AT_PAGE, r == LZ_POS_OK ? NULL : lz_pos_result_text(r));
}

static void row(lv_obj_t *g, int idx, const char *icon, lq_tile_color_t color, const char *title, const char *sub, bool chevron)
{
    lv_obj_t *r = lq_row(g, title, sub, S.focus == idx, false);
    lq_row_lead_tile(r, icon, color);
    if(chevron) lq_row_chevron(r);
    lz_nav_track_lens(r, idx, LQ_R_ROW);
}

static void type_page(lv_obj_t *root, lv_obj_t *body)
{
    text(body, "Latitude, then longitude, as map apps show them.", LQ_INK_MUTED);
    P.box = lq_glass(body, LQ_GLASS_DARKER, LQ_R_ROW);
    lv_obj_set_size(P.box, lv_pct(100), 42);
    lv_obj_set_style_border_width(P.box, 2, 0);
    lv_obj_set_style_border_color(P.box, lq_ink(LQ_INK_MESH), 0);
    lv_obj_set_style_border_opa(P.box, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(P.box, 8, 0);
    lv_obj_set_style_pad_ver(P.box, 5, 0);
    P.label = text(P.box, P.buf[0] ? P.buf : "47.3769, 8.5417", P.buf[0] ? LQ_INK_PRIMARY : LQ_INK_MUTED);
    lv_obj_add_flag(P.label, LZ_FLAG_SECRET);
    P.err = text(body, P.error ? P.error : "", LQ_INK_DANGER);

    lv_obj_t *btns = lq_obj(body);
    lv_obj_set_size(btns, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btns, 8, 0);
    lz_on_click(lq_button(btns, "Back", false, NULL, NULL), cancel);
    lz_on_click(lq_button(btns, "Save", true, NULL, "Enter"), submit);
    lq_header(root, "Type a place", NULL, true);
    lz_nav_set(1, 0, NULL);             /* keys: lz_position_key() */
}

void lz_scr_position(lv_obj_t *root)
{
    lv_obj_t *body = lq_body(root, false);
    P.box = P.label = P.err = P.from = P.coords = NULL;
    if(P.at == AT_TYPE) { type_page(root, body); return; }

    lz_pos_t p;
    char t[96], gps[32];
    bool have = lz_pos_get(&p);
    P.shown = look();
    if(P.note) text(body, P.note, LQ_INK_PRIMARY);

    lv_obj_t *box = lq_group(body);
    lv_obj_set_style_pad_all(box, 10, 0);
    if(have) {
        from_text(&p, t, sizeof t);
        P.from = text(box, t, LQ_INK_MUTED);
        snprintf(t, sizeof t, COORDS, (double)p.lat_i * 1e-7, (double)p.lon_i * 1e-7);
        P.coords = text(box, t, LQ_INK_PRIMARY);
        lv_obj_add_flag(P.coords, LZ_FLAG_SECRET);
    } else {
        text(box, "This device does not know where it is.", LQ_INK_PRIMARY);
        if(lz_gps_state() == LZ_GPS_OFF) snprintf(t, sizeof t, "Turn on GPS, use the phone app, or type a place.");
        else snprintf(t, sizeof t, "GPS: %s", lz_gps_text(gps, sizeof gps));
        text(box, t, LQ_INK_MUTED);
    }

    lv_obj_t *g = lq_group(body);
    row(g, ROW_TYPE, LZ_I_EDIT, LQ_TILE_BLUE, "Type a place", "It is used until you forget it", true);
    if(have) row(g, ROW_FORGET, LZ_I_LOCATION, LQ_TILE_RED, "Forget my position", NULL, false);

    if(have && p.old && p.src != LZ_POS_TYPED) text(body, "It is from before the last restart, so it is not sent.", LQ_INK_MUTED);
    int n = shared_channels();
    if(!lz_pos_ready()) snprintf(t, sizeof t, "%s", lz_pos_result_text(LZ_POS_HELD));
    else if(!n) snprintf(t, sizeof t, "Nobody sees it. You can share it on the page of a Meshtastic channel.");
    else snprintf(t, sizeof t, "Shared in %d channel%s. You can change that on the page of the channel.", n, n == 1 ? "" : "s");
    text(body, t, LQ_INK_MUTED);

    lq_header(root, "My position", NULL, true);
    lz_nav_set(1, have ? 2 : 1, activate);
}
