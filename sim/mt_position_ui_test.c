/* The screens and the console command for our own position: by key, and with everything that
 * the debug trace, the screen dump and the mirror's state say meanwhile. */
#include "../src/services/mesh.h"
#include "../src/services/debug_mirror.h"
#include "../src/services/debug_trace.h"
#include "../src/services/gps.h"
#include "../src/services/mt_api.h"
#include "../src/services/mt_channels.h"
#include "../src/services/mt_position.h"
#include "../src/services/mt_preset.h"
#include "../src/ui/ui.h"
#include "../src/ui/ui_debug.h"
#include "sim_radio.h"
#include <stdio.h>
#include <string.h>

#define PLACE "47.36667, 8.55123"
static int s_fails;
#define CHECK(cond, msg) do { bool ok_ = (cond); printf("%s: position screens: %s\n", ok_ ? "ok  " : "FAIL", msg); if(!ok_) s_fails++; } while(0)

static char s_seen[160000];
static size_t s_n;
static void see(const char *line)
{
    int n = snprintf(s_seen + s_n, sizeof s_seen - s_n, "%s\n", line);
    if(n > 0 && s_n + (size_t)n < sizeof s_seen) s_n += (size_t)n;
}
static void see_text(void *ctx, int x, int y, int w, int h, const char *t) { (void)ctx; (void)x; (void)y; (void)w; (void)h; see(t); }
static bool saw(const char *t) { return strstr(s_seen, t) != NULL; }
/* what the tools show; touches every row */
static void look(void)
{
    static char b[2048];
    b[lz_mirror_ui_state(b, sizeof b - 1)] = 0;
    see(b);
    lz_dbg_walk_texts(see_text, NULL);
    for(int y = 40; y < 240; y += 12) for(int x = 20; x < 320; x += 70) { lz_dbg_describe_point(x, y, b, sizeof b); see(b); }
}
/* what is on the glass */
static bool on_glass(lv_obj_t *o, const char *t)
{
    if(lv_obj_has_class(o, &lv_label_class) && strstr(lv_label_get_text(o), t)) return true;
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) if(on_glass(lv_obj_get_child(o, (int32_t)i), t)) return true;
    return false;
}
static bool glass(const char *t) { return on_glass(lz_ui_root(), t); }
static bool row_says(int f, const char *t) { S.focus = f; lz_rebuild(); return lz_nav_focus_obj() && on_glass(lz_nav_focus_obj(), t); }
static void enter(int focus) { S.focus = focus; lz_ui_key(LZ_K_ENTER, 0); look(); }
static void type(const char *t) { for(; *t; t++) lz_ui_key(LZ_K_CHAR, *t); look(); }
static void open(lz_view_t v, int focus) { S.view = LZ_V_HOME; S.nav_depth = 0; lz_go_focus(v, focus); look(); }
static bool private_part(const char *t) { return strstr(t, "47.36") || strstr(t, "473666") || strstr(t, "8.551") || strstr(t, "855123"); }

int mt_position_ui_test(void)
{
    s_fails = 0;
    s_n = 0;
    lz_note_activity();
    sim_set_auto_traffic(false);
    lz_dbg_set_tap(see);
    lz_pos_forget();
    lz_pos_share_set(0, 0);

    /* the switch */
    open(LZ_V_SETTINGS, LZ_SET_GPS);
    S.settings.gps = false; lz_settings_save();
    CHECK(lz_gps_state() == LZ_GPS_OFF, "GPS off: the port is left alone");
    enter(LZ_SET_GPS);
    CHECK(S.settings.gps && lz_gps_state() == LZ_GPS_LOOKING && glass("Looking for a GPS"), "the switch in Settings looks for a GPS and says so");
    enter(LZ_SET_GPS);
    CHECK(!S.settings.gps && lz_gps_state() == LZ_GPS_OFF && !glass("Looking for a GPS"), "...and stops");
    open(LZ_V_CONTROL, 3);
    enter(3);
    CHECK(lz_gps_state() == LZ_GPS_LOOKING, "the tile in the control centre does the same");
    enter(3);

    /* typing a place */
    open(LZ_V_SETTINGS, LZ_SET_POS);
    CHECK(glass("Not known"), "Settings: no position yet");
    enter(LZ_SET_POS);
    CHECK(S.view == LZ_V_POSITION && lz_nav_count() == 1 && glass("does not know where it is"), "My position opens, with nothing to forget");
    enter(0);
    CHECK(lz_position_typing() && lz_dbg_typing(), "typing a place");
    type("somewhere?\"");
    enter(0);
    CHECK(lz_position_typing() && glass(lz_pos_result_text(LZ_POS_BAD_TEXT)) && glass("somewhere?\""), "nonsense is refused, what was typed stays");
    lz_ui_key(LZ_K_BACK, 0);
    CHECK(S.view == LZ_V_POSITION && !lz_position_typing(), "Back stops typing");
    enter(0);
    CHECK(!glass("somewhere"), "...and nothing is left of it");
    type(PLACE);
    CHECK(glass(PLACE), "what is typed is on the screen");
    enter(0);
    lz_pos_t p;
    CHECK(!lz_position_typing() && lz_pos_get(&p) && p.src == LZ_POS_TYPED && p.lat_i == 473666700 && p.lon_i == 85512300, "Save keeps it");
    CHECK(glass(PLACE) && glass("Typed in, just now") && glass("Nobody sees it") && lz_nav_count() == 2, "it is shown, with where it is from, how old it is and that nobody sees it");

    /* sharing: LongFast */
    CHECK(!lz_pos_shared(), "a position alone shares nothing");
    S.mt_tab = 1; open(LZ_V_MESHTASTIC, 0);
    enter(0);
    CHECK(S.view == LZ_V_CHANNEL && lz_nav_count() == 2 && glass("LongFast") && row_says(1, "Off"), "LongFast has a page: its chat and sharing, off");
    enter(1);
    CHECK(glass("Everyone nearby can see your position here, and it may end up on public maps on the internet."), "it says who sees it");
    CHECK(lz_nav_count() == 4 && !glass("Exact") && glass("About 3 km"), "no exact position there");
    lz_ui_key(LZ_K_BACK, 0);
    CHECK(S.view == LZ_V_CHANNEL && !lz_pos_shared() && lz_nav_count() == 2, "looking at it turns nothing on");
    enter(1); enter(2);
    CHECK(lz_pos_share(0) == 13 && row_says(1, "About 3 km"), "3 km chosen");
    enter(0);
    CHECK(S.view == LZ_V_CONVO && S.convo == lz_svc_channel_thread(), "its chat opens from there");
    lz_ui_key(LZ_K_BACK, 0);

    /* a private one */
    uint32_t id = 0;
    lz_chan_new("Family", &id);
    lz_open_channel(id, NULL); look();
    CHECK(row_says(3, "Off"), "a new private channel: off, whatever LongFast has");
    enter(3);
    CHECK(glass("Everyone in this channel can see it.") && !glass("internet") && lz_nav_count() == 5, "a private channel: other words, five steps");
    enter(4);
    CHECK(lz_pos_share(id) == LZ_POS_EXACT && lz_pos_share(0) == 13 && row_says(3, "Exact"), "exact there, LongFast stays as it was");
    mt_api_channel_position(0, 0);
    lz_pos_share_set(id, 14);                                 /* as the phone app can */
    enter(3);
    CHECK(lz_nav_count() == 6 && glass("About 1.5 km"), "a step only the phone app has is shown, too");
    enter(0);
    CHECK(!lz_pos_share(id), "off again");
    uint32_t club = 0;
    lz_chan_join("Club", "AQ==", &club);
    lz_open_channel(club, NULL);
    enter(3);
    CHECK(!glass("Exact") && glass("public maps"), "a channel whose key is public: like LongFast");
    enter(3);
    CHECK(lz_pos_share(club) == 16, "...400 m at most");
    open(LZ_V_POSITION, 0);
    CHECK(glass(lz_pos_share(0) ? "Shared in 2 channels" : "Shared in 1 channel."), "My position says in how many channels it is shared");

    /* another preset: the public channel is called like it, and each channel keeps its setting */
    int before = lz_pos_share(0);
    mt_radio_t keep = mt_radio();
    lz_open_channel(0, NULL); look();
    lz_mt_radio_set(9, 0);
    lz_ui_refresh();
    CHECK(glass(mt_radio_name()) && !glass("LongFast") && lz_pos_share(0) == before && lz_pos_share(club) == 16, "another preset: the page has its name, the settings stay");
    enter(1);
    CHECK(!glass("Exact") && glass("public maps"), "...still public");
    lz_mt_radio_set(keep.p->num, keep.slot);

    /* the others */
    static lz_node_rt n;
    memset(&n, 0, sizeof n);
    const lz_node_rt *all;                                    /* any other one; the tests before can have filled the list */
    int count = lz_svc_nodes(&all);
    if(!count) { lz_core_on_position(0x5A5A01, 1000, 1000, false, 0, 0, 0, 5); count = lz_svc_nodes(&all); }
    lz_node_rt *ava = count ? (lz_node_rt *)&all[count - 1] : NULL;
    if(ava) {
        n = *ava;
        ava->pos_flags = LZ_NODE_POS_VALID | LZ_NODE_POS_PREC;
        ava->lat_i = 474100000; ava->lon_i = 85900000; ava->precision_bits = 13; ava->pos_time = lz_svc_epoch() - 720;
        S.contact_sel = ava;
        open(LZ_V_CONTACT, 0);
        CHECK(glass("5.6 km, north-east") && glass("within about 3 km") && glass("12m"), "a contact: how far, which way, how precise, how old");
        CHECK(glass("47.4100, 8.5900") && !saw("47.4100"), "their coordinates are on the screen only");
        uint32_t look_near = lz_node_look(ava);
        CHECK(lz_contact_live(), "nothing new: no rebuild");
        lz_pos_type("47.0, 8.0");
        CHECK(lz_node_look(ava) != look_near && !lz_contact_live(), "we moved: shown again");
        lz_pos_forget();
        lz_rebuild();
        CHECK(!glass("north-east") && glass("47.4100, 8.5900") && glass("within about 3 km"), "without an own position: what is there today");
        *ava = n;
        lz_rebuild();
        CHECK(!glass("within about") && glass("Location"), "somebody without a position");
        S.contact_sel = NULL;
    } else CHECK(false, "(the contact is there)");

    /* forgetting */
    lz_pos_type(PLACE);
    open(LZ_V_POSITION, 0);
    enter(1);
    CHECK(!lz_pos_get(&p) && lz_nav_count() == 1, "Forget my position");
    CHECK(lz_pos_share(club) == 16, "...what is shared where stays");
    lz_pos_type(PLACE);

    CHECK(!private_part(s_seen), "no coordinates in the trace, the screen dump, what a touch says or the mirror's state");
    CHECK(saw("(hidden)") && s_n < sizeof s_seen - 200, "(the test saw all of it)");

    /* the console shows it, only with this command */
    s_n = 0; s_seen[0] = 0;
    char cmd[40] = "channel";
    lz_chan_command(cmd, see);
    CHECK(!private_part(s_seen), "console: `mt channel` does not show it");
    snprintf(cmd, sizeof cmd, "position");
    lz_chan_command(cmd, see);
    CHECK(saw("47.3666700, 8.5512300") && saw("Club") && saw("About 400 m"), "console: `mt position` shows it, and who may know it");

    lz_dbg_set_tap(NULL);
    lz_chan_leave(id); lz_chan_leave(club);
    lz_pos_share_set(0, 0);
    lz_pos_forget();
    S.nav_depth = 0; S.view = LZ_V_HOME; S.mt_tab = 0; S.convo = NULL;
    lz_svc_chat_closed();
    lz_rebuild();
    sim_set_auto_traffic(true);
    printf("%s\n", s_fails ? "POSITION SCREENS: FAILED" : "POSITION SCREENS: all passed");
    return s_fails;
}
