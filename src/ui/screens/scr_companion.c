/* The Meshtastic or the MeshCore app on a phone or computer: Bluetooth, USB (Meshtastic only),
 * and the paired phones. Bluetooth is for one of the two apps at a time; a pairing is for both. */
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
    struct { int phones; lz_ble_app_t app; bool there, usb, wifi; } s;
    memset(&s, 0, sizeof s);
    s.phones = lz_mtc_ble_phones();
    s.app = lz_ble_app(); s.there = lz_ble_connected();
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

static lz_ble_app_t ours(void) { return S.phone_mc ? LZ_BLE_MC : LZ_BLE_MT; }
static int forget_row(void) { return S.phone_mc ? 1 : 2; }

static void ask(bool on)
{
    g_ask = on;
    g_note = NULL;
    lz_nav_forget_place();
    S.focus = on ? 0 : forget_row();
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
    if(idx == forget_row()) { ask(true); return; }
    if(idx == 0) {
        bool on = lz_ble_app() != ours();
        lz_ble_set_app(on ? ours() : LZ_BLE_OFF);
        if(on && lz_ble_app() != ours()) g_note = "Not enough memory. Please restart the T-Deck and try again.";
    } else lz_mtc_set_active(!lz_mtc_active());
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
    int phones = lz_mtc_ble_phones(), count = forget_row();
    if(!phones) g_ask = false;
    lv_obj_t *body = lq_body(root, false);
    if(g_ask) {
        text(body, "To connect again, each phone has to be paired again with a new PIN. The settings and messages on this device stay.", LQ_INK_PRIMARY);
        lv_obj_t *g = lq_group(body);
        row(g, 0, NULL, LQ_TILE_SLATE, "Keep them", NULL);
        row(g, 1, NULL, LQ_TILE_SLATE, "Forget paired phones", NULL);
        count = 2;
    } else {
        const char *app = S.phone_mc ? "MeshCore" : "Meshtastic";
        bool on = lz_ble_app() == ours();
        if(g_note) text(body, g_note, LQ_INK_PRIMARY);
        lv_obj_t *g = lq_group(body);
        lv_obj_t *r = row(g, 0, LZ_I_CELL_TOWER, LQ_TILE_BLUE, "Bluetooth", on ? lz_ble_connected() ? "A phone is connected" : "Waiting for a phone"
                          : lz_ble_app() != LZ_BLE_OFF ? S.phone_mc ? "Now on for the Meshtastic app" : "Now on for the MeshCore app"
                          : lz_wifi_enabled() ? "Switches Wi-Fi off" : "Off");
        lq_row_toggle(r, on, false);
        if(!S.phone_mc) {
            r = row(g, 1, LZ_I_TERMINAL, LQ_TILE_SLATE, "USB cable", "For the app on a computer");
            lq_row_toggle(r, lz_mtc_active(), false);
        }
        if(phones) {
            r = row(g, count++, LZ_I_LOCK, LQ_TILE_RED, "Forget paired phones", lz_companion_phones());
            lq_row_chevron(r);
        }
        char how[200];
        snprintf(how, sizeof how, "To pair a phone, switch Bluetooth on, choose %s in the %s app, and type the PIN that appears here.", lz_ble_name(ours()), app);
        text(body, how, LQ_INK_MUTED);
        text(body, "If a phone cannot connect: remove the T-Deck in the phone's Bluetooth settings, then connect again.", LQ_INK_MUTED);
        if(phones >= PHONES_MAX) text(body, "Six phones are remembered. The next new one takes the place of the oldest.", LQ_INK_MUTED);
    }
    lq_header(root, "Phone app", g_ask ? "Forget all of them?" : phones ? lz_companion_phones() : NULL, true);
    lz_nav_set(1, count, activate);
}
