/* Settings -> Software update. The work is done by services/ota.c in the background; a
 * timer here follows it. */
#include "../ui.h"
#include "../data.h"
#include "../lq/lq.h"
#include "../../services/ota.h"
#include "../../services/ota_port.h"
#include <stdio.h>
#include <string.h>

enum { B_NONE, B_CHECK, B_WIFI, B_INSTALL, B_CANCEL, B_RESTART };
static int g_button;
static uint32_t g_button_ms;            /* since when it is this one */
static bool g_online;
static lv_obj_t *g_pct_label, *g_pct_bar;       /* follow a download without a rebuild; NULL when not on screen */

static bool online(void) { return lz_wifi_status() == LZ_WIFI_CONNECTED; }

static void progress_text(char *out, size_t cap)
{
    if(lz_fw_cancelling()) snprintf(out, cap, "Stopping...");
    else snprintf(out, cap, "%s %d%%", lz_fw_phase() == LZ_FW_VERIFY ? "Checking" : "Downloading", lz_fw_percent());
}

extern uint32_t lz_tick_ms(void);

/* Runs while a job is active or the page is open. */
static void tick(lv_timer_t *t)
{
    static int n;
    bool here = S.view == LZ_V_UPDATE, changed = lz_fw_poll();
    if(here && ++n % 4 == 0 && lz_fw_phase() == LZ_FW_IDLE) lz_fw_watch_power();
    if(here && (changed || online() != g_online)) lz_svc_ui_later();
    else if(here && g_pct_label) {
        char s[24];
        progress_text(s, sizeof s);
        if(strcmp(lv_label_get_text(g_pct_label), s) != 0) lv_label_set_text(g_pct_label, s);
        lv_obj_set_width(lv_obj_get_child(g_pct_bar, 0), lv_pct(lz_fw_percent()));
    }
    if(!here && !lz_fw_running()) lv_timer_pause(t);
}

static void activate(int idx)
{
    /* a second press just after it changed was meant for the one before: Cancel, not Restart */
    if(idx != 0 || lz_tick_ms() - g_button_ms < 500) return;
    switch(g_button) {
        case B_WIFI:    lz_go(LZ_V_WIFI); return;
        case B_CHECK:   lz_fw_check(); break;
        case B_INSTALL: lz_fw_install(); break;
        case B_CANCEL:  lz_fw_cancel(); break;
        case B_RESTART: lz_fw_restart(); return;
        default: return;
    }
    lz_rebuild();
}

static lv_obj_t *para(lv_obj_t *parent, const char *text, const lv_font_t *font, lq_ink_t ink)
{
    lv_obj_t *l = lq_label(parent, text, font, ink);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_style_pad_hor(l, 6, 0);
    return l;
}

static void value(lv_obj_t *g, const char *what, const char *is)
{
    lq_row_value(lq_row(g, what, NULL, false, false), is);
}

void lz_update_follow(void)
{
    static lv_timer_t *timer;
    if(!timer) timer = lv_timer_create(tick, 250, NULL);
    lv_timer_resume(timer);
}

void lz_scr_update(lv_obj_t *root)
{
    static unsigned visit;
    if(visit != lz_nav_visit()) lz_fw_enter();
    visit = lz_nav_visit();
    lz_update_follow();
    g_pct_label = g_pct_bar = NULL;
    g_online = online();

    const lz_ota_manifest_t *m = lz_fw_update();
    lz_fw_phase_t phase = lz_fw_phase();
    lz_fw_err_t err = phase == LZ_FW_IDLE ? lz_fw_error() : LZ_FW_OK;
    bool set_up = lz_fw_set_up(), installing = phase == LZ_FW_DOWNLOAD || phase == LZ_FW_VERIFY;
    if(err == LZ_FW_E_NO_WIFI && g_online) err = LZ_FW_OK;
    if(!set_up) err = LZ_FW_E_NO_KEY;
    else if(phase == LZ_FW_IDLE && lz_fw_pending()) err = LZ_FW_E_PENDING;

    int before = g_button, nav = 0;
    g_button = phase == LZ_FW_RESTART ? B_RESTART
             : phase == LZ_FW_CHECK || lz_fw_cancelling() ? B_NONE
             : installing ? B_CANCEL
             : !set_up || err == LZ_FW_E_PENDING ? B_NONE
             : !g_online ? B_WIFI
             : m ? B_INSTALL : B_CHECK;

    if(g_button != before) g_button_ms = lz_tick_ms();

    lv_obj_t *body = lq_body(root, false);
    lq_header(root, "Software update", NULL, true);

    char name[48], size[16];
    lv_obj_t *g = lq_group(body);
    value(g, "Installed", lz_fw_this());
    if(m) {
        lz_fw_name(m, name, sizeof name);
        value(g, "New version", name);
        snprintf(size, sizeof size, "%lu.%lu MB", (unsigned long)(m->size_bytes >> 20), (unsigned long)((m->size_bytes >> 10) % 1024 * 10 / 1024));
        value(g, "Size", size);
    }

    /* --- what is going on --- */
    if(installing) {
        char s[24];
        progress_text(s, sizeof s);
        g_pct_label = para(body, s, LQ_F_BODY, LQ_INK_MESH);
        g_pct_bar = lq_progress(body, 290, lz_fw_percent());
        lv_obj_set_style_translate_x(g_pct_bar, 6, 0);
    } else if(phase == LZ_FW_RESTART) {
        para(body, "Ready to restart", LQ_F_HEAD, LQ_INK_MESH);
        para(body, "After the restart, leave it on for a minute: only then the new version stays.", LQ_F_META, LQ_INK_MUTED);
    } else if(phase == LZ_FW_CHECK) para(body, "Looking for a new version...", LQ_F_BODY, LQ_INK_MESH);
    else if(err) {
        bool calm = err == LZ_FW_E_NO_KEY || err == LZ_FW_E_PENDING || err == LZ_FW_E_NONE || err == LZ_FW_E_NO_WIFI;
        para(body, lz_fw_error_title(err), LQ_F_HEAD, calm ? LQ_INK_PRIMARY : LQ_INK_DANGER);
        para(body, lz_fw_error_text(err), LQ_F_META, LQ_INK_MUTED);
    } else if(!g_online) para(body, "Connect to Wi-Fi to get updates.", LQ_F_META, LQ_INK_MUTED);
    else if(lz_fw_newest()) para(body, "This is the newest version.", LQ_F_BODY, LQ_INK_MESH);

    if(g_button != B_NONE) {
        static const char *const LABEL[] = { "", "Check now", "Open Wi-Fi", "Download and install", "Cancel", "Restart now" };
        lv_obj_t *box = lz_box(body);
        lv_obj_set_size(box, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(box, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_all(box, 4, 0);
        lv_obj_t *b = lq_button(box, LABEL[g_button], g_button != B_CANCEL, NULL, NULL);
        if(S.focus == 0) lq_lens_target(b, LQ_R_CAPSULE);
        lz_nav_track_lens(b, nav++, LQ_R_CAPSULE);
    }
    if(m && phase == LZ_FW_IDLE)
        para(body, "Your messages, settings and keys stay. Everything else keeps working during the download.", LQ_F_META, LQ_INK_MUTED);

    if(m && m->notes[0] && phase != LZ_FW_RESTART) {
        lq_section(body, "WHAT'S NEW", NULL, LQ_INK_MUTED);
        g = lq_group(body);                             /* focus only scrolls the page */
        lv_obj_set_style_pad_ver(g, 6, 0);
        para(g, m->notes, LQ_F_BODY, LQ_INK_PRIMARY);
        if(S.focus == nav) lq_lens_target(g, LQ_R_CARD);
        lz_nav_track_lens(g, nav++, LQ_R_CARD);
    }
    lz_nav_set(1, nav, activate);
}
