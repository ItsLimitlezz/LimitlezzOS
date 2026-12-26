/* What the phone app does to this device, on top of whatever is open: the PIN while a phone
 * is being paired, and a note about what it changed. Both are on lv_layer_sys(), so that
 * screens that are rebuilt underneath do not matter. */
#include "ui.h"
#include "lq/lq.h"
#include "../services/mt_admin.h"
#include "../services/ota.h"
#include <stdio.h>
#include <string.h>

/* ===== settings that the app changes ===== */

void lz_phone_settings(lz_phone_settings_t *out)
{
    out->tx = (uint8_t)S.settings.tx;
    out->clock24 = S.settings.clock24;
    out->gps = S.settings.gps;
}

void lz_phone_settings_set(const lz_phone_settings_t *in)
{
    S.settings.tx = in->tx;
    S.settings.clock24 = in->clock24;
    S.settings.gps = in->gps;
    lz_settings_save();                              /* corrects what is out of range, switches the GPS */
    lz_backend_set_tx_power(MT_ADMIN_TX_DBM[S.settings.tx]);
    lz_svc_set_clock24(S.settings.clock24);
    lz_svc_ui_later();                               /* not from in here: the stack is deep enough */
}

/* ===== the PIN ===== */

static struct { uint32_t pin; lv_obj_t *box; } P;

static void pin_hide(void)
{
    if(P.box) lv_obj_del(P.box);
    memset(&P, 0, sizeof P);
}

static void pin_cancel(void) { lz_mtc_pair_cancel(); }

static lv_obj_t *middle(lv_obj_t *parent, const char *text, const lv_font_t *font, lq_ink_t ink)
{
    lv_obj_t *l = lq_label(parent, text, font, ink);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    return l;
}

static void pin_show(uint32_t pin)
{
    pin_hide();
    P.pin = pin;
    bool mine = lq_part_begin();
    P.box = lq_obj(lv_layer_sys());                               /* a layer itself has no size to lay it out by */
    lv_obj_set_size(P.box, LZ_W, LZ_H);
    lv_obj_add_flag(P.box, LV_OBJ_FLAG_CLICKABLE);                /* nothing under it can be tapped */
    lv_obj_t *card = lq_sheet(P.box, 280, 186);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    middle(card, "Pair a phone", LQ_F_TITLE, LQ_INK_PRIMARY);
    char text[12];
    snprintf(text, sizeof text, "%03u %03u", (unsigned)(pin / 1000), (unsigned)(pin % 1000));
    lv_obj_add_flag(middle(card, text, LQ_F_CLOCK, LQ_INK_PRIMARY), LZ_FLAG_SECRET);
    middle(card, "Type this PIN on your phone. If you did not start this, cancel.", LQ_F_BODY, LQ_INK_MUTED);
    lz_on_click(lq_button(card, "Cancel", false, NULL, NULL), pin_cancel);
    lq_part_end(mine, P.box);
}

bool lz_phone_key(lz_key_t k)
{
    if(!P.pin) return false;
    if(k == LZ_K_BACK || k == LZ_K_DEL) pin_cancel();
    return true;                                     /* the others do nothing: what they would do is hidden */
}

/* ===== the note ===== */

#define NOTE_MS 6000
#define TICK_MS 200
static struct { char what[MT_ADMIN_NOTE]; bool phone; lv_obj_t *box; int left_ms; } N;

static void note_hide(void)
{
    if(N.box) lv_obj_del(N.box);
    memset(&N, 0, sizeof N);
}

void lz_ui_note(const char *title, const char *text)
{
    note_hide();
    snprintf(N.what, sizeof N.what, "%s", text);
    N.left_ms = NOTE_MS;
    bool mine = lq_part_begin();
    N.box = lq_glass(lv_layer_sys(), LQ_GLASS_DARKER, LQ_R_CARD);
    lv_obj_clear_flag(N.box, LV_OBJ_FLAG_CLICKABLE);              /* touches go through */
    lv_obj_set_size(N.box, 260, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(N.box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(N.box, 8, 0);
    lv_obj_set_style_pad_row(N.box, 2, 0);
    middle(N.box, title, LQ_F_META, LQ_INK_MUTED);
    middle(N.box, N.what, LQ_F_BODY, LQ_INK_PRIMARY);
    lv_obj_align(N.box, LV_ALIGN_TOP_MID, 0, 46);
    lq_part_end(mine, N.box);
}

/* what: the kinds of things that changed, "name, channels" */
void lz_phone_note(const char *what)
{
    char all[sizeof N.what] = "";
    const char *part[2] = { N.phone ? N.what : "", what };          /* apps send their changes one by one */
    for(int i = 0; i < 2; i++) for(const char *p = part[i]; *p; ) {
        int n = (int)strcspn(p, ","), kind = (int)strcspn(p, ", ");
        bool again = false;                          /* "preset LongSlow", then "preset ShortFast": only the last counts */
        for(const char *q = i ? "" : what; *q; q += strcspn(q, ","), q += strspn(q, ", "))
            again = again || ((int)strcspn(q, ", ") == kind && !strncmp(q, p, (size_t)kind));
        size_t at = strlen(all);
        if(!again) snprintf(all + at, sizeof all - at, "%s%.*s", at ? ", " : "", n, p);
        p += n;
        p += strspn(p, ", ");
    }
    lz_ui_note("Changed from the phone", all);
    N.phone = true;
}

/* ===== */

static void tick(lv_timer_t *t)
{
    (void)t;
    const char *title, *text;
    if(lz_fw_news(&title, &text) && S.view != LZ_V_UPDATE) lz_ui_note(title, text);
    uint32_t pin = lz_mtc_pair_pin();
    if(pin != P.pin) {
        if(pin) pin_show(pin); else pin_hide();
        if(pin && lz_mtc_pair_wakes()) lz_note_activity();
    }
    if(P.pin && !lz_is_dimmed()) lz_note_activity();              /* the light stays on until it is over */
    /* the note waits until somebody can see it */
    if(N.box && !lz_is_dimmed() && !P.pin && (N.left_ms -= TICK_MS) <= 0) note_hide();
}

void lz_phone_start(void)
{
    static bool on;
    if(!on) lv_timer_create(tick, TICK_MS, NULL);
    on = true;
}
