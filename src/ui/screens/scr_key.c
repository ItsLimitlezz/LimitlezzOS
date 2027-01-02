/* A Meshtastic device says it has another key than before: the row on its contact page, and the
 * page behind it. Whoever it is, the key we know stays in use until the user decides. */
#include "../ui.h"
#include "../lq/lq.h"
#include <stdio.h>
#include <string.h>

static struct {
    uint32_t num;
    uint8_t  state, offered[32];        /* as shown: what the user says is about this key and no other */
} P;

static lv_obj_t *text(lv_obj_t *parent, const char *t, lq_ink_t ink)
{
    lv_obj_t *l = lq_label(parent, t, LQ_F_BODY, ink);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    return l;
}

/* ---- the row on the contact page ---- */

void lz_key_row(lv_obj_t *parent, const lz_node_rt *n, int idx)
{
    bool asks = n->key_state == LZ_KEY_OFFERED;
    lv_obj_t *r = lq_row(lq_group(parent), asks ? "Key changed?" : "Old key kept", asks ? "Check this first" : "Another was offered", S.focus == idx, false);
    lq_row_lead_tile(r, LZ_I_KEY, asks ? LQ_TILE_RED : LQ_TILE_SLATE);
    lq_row_chevron(r);
    lz_nav_track_lens(r, idx, LQ_R_ROW);
}

/* ---- the page ---- */

void lz_open_key(const lz_node_rt *n)
{
    P.num = n->num;
    lz_go(LZ_V_KEY);
}

static void activate(int idx)
{
    lz_node_rt *n = lz_svc_node_by_num(P.num);
    if(!n) { lz_back(); return; }
    /* not what was on the screen any more: show it first */
    if(!lz_svc_key_answer(n, P.offered, idx == 1)) { lz_rebuild(); return; }
    lz_back();
}

bool lz_key_live(void)
{
    const lz_node_rt *n = lz_svc_node_by_num(P.num);
    return n && n->key_state == P.state && !memcmp(n->key_offered, P.offered, sizeof P.offered);
}

/* with the key it is about: all of the page fits on the screen that way */
static void choice(lv_obj_t *grp, int idx, const char *title, const uint8_t key[32], const char *icon, lq_tile_color_t tile)
{
    char s[LZ_KEY_SHORT];
    lv_obj_t *r = lq_row(grp, title, lz_key_short(key, s), S.focus == idx, false);
    lq_row_lead_tile(r, icon, tile);
    lz_nav_track_lens(r, idx, LQ_R_ROW);
}

void lz_scr_key(lv_obj_t *root)
{
    const lz_node_rt *n = lz_svc_node_by_num(P.num);
    lv_obj_t *body = lq_body(root, false);
    P.state = n ? n->key_state : LZ_KEY_OK;
    if(P.state == LZ_KEY_OK) {
        text(body, "There is nothing to decide here any more.", LQ_INK_MUTED);
        lq_header(root, n ? n->name : "Key", "Key", true);
        lz_nav_set(1, 0, NULL);
        return;
    }
    memcpy(P.offered, n->key_offered, sizeof P.offered);
    char say[200];
    snprintf(say, sizeof say, "Another key was sent as %s. A device that was reset does that, but so can somebody who wants to read your messages.", n->name);
    text(body, say, LQ_INK_PRIMARY);
    text(body, "Ask them how their key starts, but not over the mesh. On a T-Deck: Settings, Networks.", LQ_INK_MUTED);
    lv_obj_t *g = lq_group(body);
    choice(g, 0, "Keep the old key", n->pubkey, LZ_I_LOCK, LQ_TILE_GREEN);
    choice(g, 1, "Use the new key", n->key_offered, LZ_I_KEY, LQ_TILE_RED);
    lq_header(root, n->name, "Key changed?", true);
    lz_nav_set(1, 2, activate);
}
