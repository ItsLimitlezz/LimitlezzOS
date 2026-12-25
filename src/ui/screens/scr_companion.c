/* The Meshtastic app on a phone or computer: Bluetooth, USB, and the paired phones. */
#include "../ui.h"
#include "../lq/lq.h"
#include <stdio.h>
#include <string.h>

#define PHONES_MAX 6                    /* CONFIG_BT_NIMBLE_MAX_BONDS in platformio.ini */

static bool g_ask;                      /* the question before forgetting */
static const char *g_note;
static uint32_t g_shown;

static uint32_t look(void)
{
    struct { int phones; bool on, there, usb, wifi; } s;
    memset(&s, 0, sizeof s);
    s.phones = lz_mtc_ble_phones();
    s.on = lz_mtc_ble_enabled(); s.there = lz_mtc_ble_connected();
    s.usb = lz_mtc_active(); s.wifi = lz_wifi_enabled();
    return lz_hash(0, &s, sizeof s);
}
bool lz_companion_live(void) { return look() == g_shown; }

const char *lz_companion_phones(void)
{
    static char t[24];
    int n = lz_mtc_ble_phones();
    snprintf(t, sizeof t, n == 1 ? "1 phone paired" : n ? "%d phones paired" : "No phone paired", n);
    return t;
}

static void ask(bool on)
{
    g_ask = on;
    g_note = NULL;
    lz_nav_forget_place();
    S.focus = on ? 0 : 2;
    lz_rebuild();
}

bool lz_companion_back(void)
{
    if(S.view != LZ_V_COMPANION || !g_ask) return false;
    ask(false);
    return true;
}

static void activate(int idx)
{
    if(g_ask) {
        bool yes = idx == 1, ok = yes && lz_mtc_ble_forget();
        ask(false);
        if(yes) { g_note = ok ? "Forgotten. Now also remove the T-Deck in the Bluetooth settings of each phone." : "That did not work. Please try again."; lz_rebuild(); }
        return;
    }
    g_note = NULL;
    if(idx == 0) lz_mtc_ble_set_enabled(!lz_mtc_ble_enabled());
    else if(idx == 1) lz_mtc_set_active(!lz_mtc_active());
    else { ask(true); return; }
    lz_rebuild();
}

static lv_obj_t *text(lv_obj_t *parent, const char *t, lq_ink_t ink)
{
    lv_obj_t *l = lq_label(parent, t, LQ_F_BODY, ink);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    return l;
}

static lv_obj_t *row(lv_obj_t *g, int idx, const char *icon, lq_tile_color_t color, const char *title, const char *sub)
{
    lv_obj_t *r = lq_row(g, title, sub, S.focus == idx, false);
    if(icon) lq_row_lead_tile(r, icon, color);
    lz_nav_track_lens(r, idx, LQ_R_ROW);
    return r;
}

void lz_scr_companion(lv_obj_t *root)
{
    static unsigned visit;
    if(visit != lz_nav_visit()) { g_ask = false; g_note = NULL; visit = lz_nav_visit(); }
    g_shown = look();
    int phones = lz_mtc_ble_phones(), count = 2;
    if(!phones) g_ask = false;
    lv_obj_t *body = lq_body(root, false);
    if(g_ask) {
        text(body, "To connect again, each phone has to be paired again with a new PIN. The settings and messages on this device stay.", LQ_INK_PRIMARY);
        lv_obj_t *g = lq_group(body);
        row(g, 0, NULL, LQ_TILE_SLATE, "Keep them", NULL);
        row(g, 1, NULL, LQ_TILE_SLATE, "Forget paired phones", NULL);
    } else {
        bool on = lz_mtc_ble_enabled();
        if(g_note) text(body, g_note, LQ_INK_PRIMARY);
        lv_obj_t *g = lq_group(body);
        lv_obj_t *r = row(g, 0, LZ_I_CELL_TOWER, LQ_TILE_BLUE, "Bluetooth", lz_mtc_ble_connected() ? "A phone is connected" : on ? "Waiting for a phone"
                          : lz_wifi_enabled() ? "Switches Wi-Fi off" : "Off");
        lq_row_toggle(r, on, false);
        r = row(g, 1, LZ_I_TERMINAL, LQ_TILE_SLATE, "USB cable", "For the app on a computer");
        lq_row_toggle(r, lz_mtc_active(), false);
        if(phones) {
            r = row(g, count++, LZ_I_LOCK, LQ_TILE_RED, "Forget paired phones", lz_companion_phones());
            lq_row_chevron(r);
        }
        char how[200];
        snprintf(how, sizeof how, "To pair a phone, switch Bluetooth on, choose %s in the Meshtastic app, and type the PIN that appears here.", lz_mtc_ble_name());
        text(body, how, LQ_INK_MUTED);
        text(body, "If a phone cannot connect: remove the T-Deck in the phone's Bluetooth settings, then connect again.", LQ_INK_MUTED);
        if(phones >= PHONES_MAX) text(body, "Six phones are remembered. The next new one takes the place of the oldest.", LQ_INK_MUTED);
    }
    lq_header(root, "Phone app", g_ask ? "Forget all of them?" : phones ? lz_companion_phones() : NULL, true);
    lz_nav_set(1, count, activate);
}
