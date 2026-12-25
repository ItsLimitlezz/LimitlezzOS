/* The path to another Meshtastic device: the row on its contact page, and the page behind it.
 * The trace itself runs in mt_trace.c, also when nobody looks. */
#include "../ui.h"
#include "../lq/lq.h"
#include "../../services/mt_trace.h"
#include <stdio.h>
#include <string.h>

static struct {
    uint32_t num;
    lz_trace_start_t failed;            /* the last try to start one */
    lz_trace_state_t state;             /* as shown */
    uint32_t when;
    lv_obj_t *sub;                      /* second line of the row, it counts down */
} P;

static const lz_node_rt *node(void) { return lz_svc_node_by_num(P.num); }

static lv_obj_t *text(lv_obj_t *parent, const char *t, lq_ink_t ink)
{
    lv_obj_t *l = lq_label(parent, t, LQ_F_BODY, ink);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    return l;
}

/* ---- the row on the contact page ---- */

static void row_sub(uint32_t num, char *buf, int n)
{
    uint32_t when = 0;
    lz_trace_state_t s = lz_trace_get(num, NULL, &when);
    int wait = lz_trace_wait_s();
    char hm[8];
    if(s == LZ_TRACE_ASKING) snprintf(buf, (size_t)n, "Asking...");
    else if(wait) snprintf(buf, (size_t)n, "Again in %d s", wait);
    else if(s == LZ_TRACE_DONE) snprintf(buf, (size_t)n, "Last one at %s", lz_fmt_hm(when, hm, sizeof hm));
    else snprintf(buf, (size_t)n, "The way to this device");
}

static struct { uint32_t num; lv_obj_t *sub; } C;

static lv_obj_t *sub_of(lv_obj_t *row) { return lv_obj_get_child(lv_obj_get_child(row, 1), 1); }

static void set(lv_obj_t *l, const char *t) { if(strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t); }

void lz_trace_row(lv_obj_t *parent, const lz_node_rt *n, int idx)
{
    char sub[32];
    row_sub(n->num, sub, sizeof sub);
    lv_obj_t *r = lq_row(lq_group(parent), "Trace route", sub, S.focus == idx, false);
    lq_row_lead_tile(r, LZ_I_ROUTE, LQ_TILE_TEAL);
    lq_row_chevron(r);
    lz_nav_track_lens(r, idx, LQ_R_ROW);
    C.num = n->num;
    C.sub = sub_of(r);
}

/* only while the contact page with this row is on the screen */
void lz_trace_row_live(void)
{
    char sub[32];
    row_sub(C.num, sub, sizeof sub);
    set(C.sub, sub);
}

/* ---- the page ---- */

static void start(void)
{
    P.failed = lz_trace_start(node());
}

void lz_open_trace(const lz_node_rt *n)
{
    P.num = n->num;
    P.failed = LZ_TRACE_OK;
    lz_trace_state_t s = lz_trace_get(P.num, NULL, NULL);
    if(s != LZ_TRACE_ASKING && s != LZ_TRACE_DONE && !lz_trace_wait_s()) start();     /* a result is shown first */
    lz_go(LZ_V_TRACE);
}

static void activate(int idx)
{
    if(idx != 0 || P.state == LZ_TRACE_ASKING || lz_trace_wait_s()) return;
    start();
    lz_rebuild();
}

static void again_sub(char *buf, int n)
{
    int wait = lz_trace_wait_s();
    if(wait) snprintf(buf, (size_t)n, "Possible in %d s", wait);
    else snprintf(buf, (size_t)n, "Sends a question over the air");
}

bool lz_trace_live(void)
{
    char sub[40];
    uint32_t when = 0;
    if(lz_trace_get(P.num, NULL, &when) != P.state || when != P.when) return false;
    if(P.sub) { again_sub(sub, sizeof sub); set(P.sub, sub); }
    return true;
}

/* one line per device: who, and how well it heard the one before */
static int way(lv_obj_t *body, const char *title, const mt_way_t *w, uint32_t end, int idx)
{
    char name[32], sig[24];
    lq_label(body, title, LQ_F_LABEL, LQ_INK_MUTED);
    lv_obj_t *g = lq_group(body);
    for(int i = 0; i <= w->nodes; i++, idx++) {
        uint32_t num = i < w->nodes ? w->node[i] : end;
        lz_trace_name(num, name, sizeof name);
        lz_trace_signal(i < w->snrs ? w->snr[i] : MT_SNR_UNKNOWN, sig, sizeof sig);
        lv_obj_t *r = lq_row(g, name, sig, S.focus == idx, false);
        lq_row_lead_tile(r, i < w->nodes ? LZ_I_ROUTER : LZ_I_PERSON, i < w->nodes ? LQ_TILE_SLATE : LQ_TILE_TEAL);
        lz_nav_track_lens(r, idx, LQ_R_ROW);
    }
    return idx;
}

void lz_scr_trace(lv_obj_t *root)
{
    char name[32], line[96], sub[40];
    mt_route_t r;
    P.when = 0;
    P.sub = NULL;
    P.state = lz_trace_get(P.num, &r, &P.when);
    lz_trace_name(P.num, name, sizeof name);

    lv_obj_t *body = lq_body(root, false);
    bool fine = P.failed == LZ_TRACE_OK || P.failed == LZ_TRACE_WAIT;
    const char *t = line;
    if(!fine) t = lz_trace_start_text(P.failed);
    else switch(P.state) {
        case LZ_TRACE_ASKING:   snprintf(line, sizeof line, "Asking %s. This can take %s.", name, lz_trace_takes_long() ? "a few minutes" : "up to a minute"); break;
        case LZ_TRACE_SILENT:   t = "No answer. The path may be broken, or the device is off."; break;
        case LZ_TRACE_NOT_SENT: t = "The radio could not send the question."; break;
        case LZ_TRACE_MOVED:    t = "Ended, because the preset or the frequency was changed."; break;
        case LZ_TRACE_REFUSED:  snprintf(line, sizeof line, "%s got the question, but sent no path.", name); break;
        case LZ_TRACE_NEVER:    snprintf(line, sizeof line, "Shows which devices pass your messages on to %s, and back.", name); break;
        default:                t = NULL; break;
    }
    if(t) text(body, t, fine ? LQ_INK_PRIMARY : LQ_INK_DANGER);

    int count = 0;
    if(P.state != LZ_TRACE_ASKING) {
        again_sub(sub, sizeof sub);
        lv_obj_t *row = lq_row(lq_group(body), P.state == LZ_TRACE_NEVER ? "Trace now" : "Trace again", sub, S.focus == 0, false);
        lq_row_lead_tile(row, LZ_I_ROUTE, LQ_TILE_TEAL);
        lz_nav_track_lens(row, 0, LQ_R_ROW);
        P.sub = sub_of(row);
        count = 1;
    }
    if(P.state == LZ_TRACE_DONE) {
        snprintf(line, sizeof line, "FROM YOU TO %s", name);
        count = way(body, line, &r.there, P.num, count);
        snprintf(line, sizeof line, "FROM %s TO YOU", name);
        count = way(body, line, &r.back, lz_svc_identity()->num, count);
    }
    char hm[8];
    snprintf(sub, sizeof sub, "Trace route");
    if(P.state == LZ_TRACE_DONE) snprintf(sub, sizeof sub, "Trace route \xC2\xB7 %s", lz_fmt_hm(P.when, hm, sizeof hm));
    lq_header(root, name, sub, true);
    lz_nav_set(1, count, count ? activate : NULL);
}
