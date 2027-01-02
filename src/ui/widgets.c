/* See widgets.h */
#include "../services/mt_preset.h"
#include "widgets.h"
#include "lq/lq.h"
#include "services/timekeep.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

/* one line, cut with "..." */
static lv_obj_t *line(lv_obj_t *card, const char *text, const lv_font_t *font, lq_ink_t ink)
{
    lv_obj_t *l = lq_label(card, text, font, ink);
    lv_obj_set_size(l, lv_pct(100), lv_font_get_line_height(font));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

/* big value with a small word after it */
static void hero(lv_obj_t *card, const char *value, const char *unit)
{
    lv_obj_t *row = lz_box(card);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(row, 4, 0);
    lq_label(row, value, LQ_F_HERO, LQ_INK_PRIMARY);
    lv_obj_t *u = lq_label(row, unit, LQ_F_BODY, LQ_INK_PRIMARY);
    lv_obj_set_style_pad_bottom(u, 3, 0);
}

/* nodes heard on one network, and the best signal among them */
static int net_facts(lz_net_t net, bool on, const char *off, char sub[48])
{
    const lz_node_rt *nodes, *best = NULL;
    int nn = lz_svc_nodes(&nodes), heard = 0;
    for(int i = 0; i < nn; i++) {
        if(nodes[i].net != net) continue;
        heard++;
        if(!isnan(nodes[i].snr) && (!best || nodes[i].snr > best->snr)) best = &nodes[i];
    }
    if(best) snprintf(sub, 48, "Best %+.0f SNR \xC2\xB7 %s", best->snr, best->name);
    else     snprintf(sub, 48, "%s", on ? "Listening\xE2\x80\xA6" : off);
    return heard;
}
static void build_net(lv_obj_t *card, lz_net_t net, const char *head, lq_ink_t ink, bool on, const char *off)
{
    char nb[8], sub[48];
    int heard = net_facts(net, on, off, sub);
    line(card, head, LQ_F_LABEL, ink);
    snprintf(nb, sizeof nb, "%d", heard);
    hero(card, nb, heard == 1 ? "node nearby" : "nodes nearby");
    line(card, sub, LQ_F_META, LQ_INK_MUTED);
}
static uint32_t ver_net(lz_net_t net, bool on)
{
    char sub[48];
    int heard = net_facts(net, on, "", sub);
    return lz_hash(lz_hash(0, sub, strlen(sub)), &heard, sizeof heard);
}
static uint32_t ver_meshtastic(void) { return ver_net(LZ_NET_MT, S.net_mt) + (uint32_t)mt_radio().p->num; }
static uint32_t ver_meshcore(void)   { return ver_net(LZ_NET_MC, S.net_mc); }

static void build_meshtastic(lv_obj_t *card)
{
    char head[40];
    snprintf(head, sizeof head, "MESHTASTIC \xC2\xB7 %s", mt_radio_name());
    for(char *c = head; *c; c++) if(*c >= 'a' && *c <= 'z') *c -= 32;
    build_net(card, LZ_NET_MT, head, LQ_INK_MESH_SOFT, S.net_mt, "Meshtastic is off");
}

static void build_meshcore(lv_obj_t *card)
{
    build_net(card, LZ_NET_MC, S.net_mc ? "MESHCORE \xC2\xB7 ON" : "MESHCORE", LQ_INK_CORE, S.net_mc,
              LZ_MESHCORE_ENABLED ? "MeshCore is off" : "Coming soon");
}

/* newest unread conversation */
static void build_messages(lv_obj_t *card)
{
    if(lq_look() == LQ_LOOK_OUTDOOR) {          /* Outdoor: yellow highlight card */
        lv_obj_set_style_bg_color(card, lv_color_hex(0xFFE27A), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    }
    lz_thread_rt *t = lz_svc_top_unread();
    char head[40];
    if(t) snprintf(head, sizeof head, "%s%s", t->is_channel ? "# " : "", t->name);
    else  snprintf(head, sizeof head, "MESSAGES");
    line(card, head, LQ_F_LABEL, LQ_INK_MESH_SOFT);
    lv_obj_t *msg = line(card, t ? t->last_text : "No new messages", LQ_F_BODY, t ? LQ_INK_PRIMARY : LQ_INK_MUTED);
    lv_obj_set_height(msg, 2 * lv_font_get_line_height(LQ_F_BODY));   /* two lines max */
    int more = lz_svc_unread_total() - (t ? t->unread : 0);
    char mb[24];
    snprintf(mb, sizeof mb, more > 0 ? "+%d more unread" : t ? "Unread" : "All read", more);
    line(card, mb, LQ_F_META, LQ_INK_MUTED);
}

static uint32_t ver_messages(void)
{
    lz_thread_rt *t = lz_svc_top_unread();
    int n = lz_svc_unread_total();
    return lz_hash(t ? lz_hash(0, t, sizeof *t) : 0, &n, sizeof n);
}

static void build_clock(lv_obj_t *card)
{
    char clk[12], date[28];
    lz_fmt_now(clk, sizeof clk);
    lz_fmt_date(date, sizeof date);
    char *ampm = strchr(clk, ' ');
    if(ampm) *ampm++ = 0;
    line(card, "CLOCK", LQ_F_LABEL, LQ_INK_MESH_SOFT);
    hero(card, clk, ampm ? ampm : "");
    line(card, date, LQ_F_META, LQ_INK_MUTED);
}
static uint32_t ver_clock(void) { return lz_svc_time_source() ? lz_tk_now() / 60 : 0; }

static void build_battery(lv_obj_t *card)
{
    lz_sysinfo_t si;
    lz_svc_sysinfo(&si);
    char pct[8];
    if(si.battery_pct < 0) snprintf(pct, sizeof pct, "--");
    else snprintf(pct, sizeof pct, "%s%d%%", si.battery_est ? "~" : "", si.battery_pct);
    line(card, "BATTERY", LQ_F_LABEL, LQ_INK_MESH_SOFT);
    lq_label(card, pct, LQ_F_HERO, LQ_INK_PRIMARY);
    line(card, si.usb ? "On USB" : "On battery", LQ_F_META, LQ_INK_MUTED);
}
static uint32_t ver_battery(void)
{
    lz_sysinfo_t si;
    lz_svc_sysinfo(&si);
    return (uint32_t)(si.battery_pct + 1) * 4 + (si.usb ? 1 : 0) + (si.battery_est ? 2 : 0);
}

/* share of time the radio channel is busy */
static uint32_t ver_radio(void)
{
    lz_radio_stats_t st;
    lz_svc_radio_stats(&st);
    return (uint32_t)(st.util_pct + 0.5f);
}
static void build_radio(lv_obj_t *card)
{
    char util[12];
    snprintf(util, sizeof util, "%u%%", (unsigned)ver_radio());
    line(card, "AIRTIME", LQ_F_LABEL, LQ_INK_MESH_SOFT);
    lq_label(card, util, LQ_F_HERO, LQ_INK_PRIMARY);
    line(card, "in use", LQ_F_META, LQ_INK_MUTED);
}

const lz_widget_t LZ_WIDGETS[] = {
    { "meshtastic", "Meshtastic",  "Nodes heard and the best signal", LZ_I_HUB,        205, 2, build_meshtastic, LZ_V_MESHTASTIC, ver_meshtastic },
    { "messages",   "New message", "The newest unread chat",          LZ_I_FORUM,      165, 2, build_messages,   LZ_V_MESSAGES,   ver_messages },
    { "clock",      "Clock",       "Time and date",                   LZ_I_SCHEDULE,   242, 2, build_clock,      LZ_V_SETTINGS,    ver_clock },
    { "meshcore",   "MeshCore",    "Nodes heard and the best signal", LZ_I_LAN,         72, 2, build_meshcore,   LZ_V_MESHCORE,   ver_meshcore },
    { "battery",    "Battery",     "Charge and power source",         LZ_I_BOLT,       110, 1, build_battery,    LZ_V_SYSTEM,     ver_battery },
    { "radio",      "Airtime",     "How busy the radio channel is",   LZ_I_MONITORING,  18, 1, build_radio,      LZ_V_CONTROL,    ver_radio },
};
const int LZ_WIDGET_COUNT = (int)(sizeof LZ_WIDGETS / sizeof LZ_WIDGETS[0]);

const lz_widget_t *lz_widget_find(const char *id)
{
    for(int i = 0; i < LZ_WIDGET_COUNT; i++) if(strcmp(LZ_WIDGETS[i].id, id) == 0) return &LZ_WIDGETS[i];
    return NULL;
}

lv_obj_t *lz_widget_create(lv_obj_t *parent, const lz_widget_t *w)
{
    lv_obj_t *card = lq_widget(parent, w->cols == 1 ? 71 : 148, LZ_WIDGET_H);
    lv_obj_set_style_pad_row(card, 1, 0);
    /* capitals 6 px below the edge, as far as the last line is from the bottom */
    lv_obj_set_style_pad_top(card, (lv_coord_t)(3 - lv_obj_get_style_border_width(card, 0)), 0);
    lv_obj_set_style_pad_bottom(card, 3, 0);
    w->build(card);
    return card;
}
