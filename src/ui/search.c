/**
 * Universal search service (liquid UI idea 03): pure C scoring and providers
 * over heard nodes, conversations, apps and settings. The Search screen feeds
 * every keystroke to lz_search() and Enter to lz_search_open(); no LVGL
 * objects live here, so the logic is unit-testable in --selftest.
 */
#include "search.h"
#include "ui.h"
#include "../services/cold_mem.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <math.h>

#define LZ_SEARCH_CAND_MAX 64

/* ---- scoring ---------------------------------------------------------- */

static bool lz_search_qmatch(const char *s, const char *q, int at)
{
    for(int j = 0; q[j]; j++) {
        char c = s[at + j];
        if(!c) return false;
        if(tolower((unsigned char)c) != tolower((unsigned char)q[j])) return false;
    }
    return true;
}

static bool lz_search_is_sep(char c)
{
    return c == ' ' || c == '-' || c == '_' || c == '/' ||
           c == '.' || c == '#' || c == ':';
}

int lz_search_score(const char *s, const char *q, int *at)
{
    if(at) *at = -1;
    if(!s || !q || !q[0]) return 0;
    if(lz_search_qmatch(s, q, 0)) { if(at) *at = 0; return 100; }   /* prefix */
    for(int i = 1; s[i]; i++)                                        /* word start */
        if(lz_search_is_sep(s[i - 1]) && lz_search_qmatch(s, q, i)) {
            if(at) *at = i;
            return 80;
        }
    for(int i = 0; s[i]; i++)                                        /* anywhere */
        if(lz_search_qmatch(s, q, i)) {
            if(at) *at = i;
            return 50;
        }
    return 0;
}

/* ---- settings table --------------------------------------------------- */

typedef struct {
    const char *title;
    const char *sub;          /* NULL = built live (Battery) */
    lz_view_t   view;
    int         focus;        /* -1 = no focus preset */
} lz_search_setting_t;

static const lz_search_setting_t LZ_SEARCH_SETTINGS[] = {
    { "Wi-Fi",         "Settings \xC2\xB7 Connectivity", LZ_V_WIFI,     -1 },
    { "Airtime",       "Settings \xC2\xB7 Radio",        LZ_V_SETTINGS, LZ_SET_AIRTIME },
    { "TX power",      "Settings \xC2\xB7 Radio",        LZ_V_SETTINGS, LZ_SET_TX },
#if LZ_MESHCORE_ENABLED
    { "MeshCore path size", "Settings \xC2\xB7 Radio",    LZ_V_SETTINGS, LZ_SET_MC_PATH },
#endif
    { "Meshtastic preset", "Settings \xC2\xB7 Radio",   LZ_V_SETTINGS, LZ_SET_MT_PRESET },
    { "GPS",           "Settings \xC2\xB7 Connectivity", LZ_V_SETTINGS, LZ_SET_GPS },
    { "My position",   "Settings \xC2\xB7 Connectivity", LZ_V_POSITION, -1 },
    { "Brightness",    "Settings \xC2\xB7 Display",      LZ_V_SETTINGS, LZ_SET_BRIGHT },
    { "Look",          "Settings \xC2\xB7 Display",      LZ_V_SETTINGS, LZ_SET_LOOK },
    { "Keyboard light","Settings \xC2\xB7 Display",      LZ_V_SETTINGS, LZ_SET_KEYLIGHT },
    { "Sleep after",   "Settings \xC2\xB7 Display",      LZ_V_SETTINGS, LZ_SET_SLEEP },
    { "Time zone",     "Settings \xC2\xB7 Time",         LZ_V_TZPICK,   -1 },
    { "Set time",      "Settings \xC2\xB7 Time",         LZ_V_SETTIME,  -1 },
    { "Power save",    "Settings \xC2\xB7 Power",        LZ_V_SETTINGS, LZ_SET_SAVE },
    { "Battery",       NULL,                              LZ_V_SYSTEM,  -1 },
    { "System",        "Settings \xC2\xB7 Device",       LZ_V_SYSTEM,   -1 },
    { "Software update", "Settings \xC2\xB7 Device",     LZ_V_UPDATE,   -1 },
};
#define LZ_SEARCH_SETTINGS_N ((int)(sizeof LZ_SEARCH_SETTINGS / sizeof LZ_SEARCH_SETTINGS[0]))

/* ---- search ----------------------------------------------------------- */

static int lz_search_result_cmp(const lz_search_result_t *a, const lz_search_result_t *b)
{
    if(a->score != b->score) return b->score - a->score;      /* score desc */
    if(a->kind  != b->kind)  return a->kind  - b->kind;       /* NODE < THREAD < APP < SETTING */
    return strcmp(a->title, b->title);
}

int lz_search(const char *q, lz_search_result_t *out, int cap)
{
    if(!out || cap <= 0) return 0;
    if(cap > LZ_SEARCH_MAX) cap = LZ_SEARCH_MAX;
    if(!q || !q[0]) return 0;

    static lz_search_result_t *cand;
    if(!cand && !(cand = (lz_search_result_t *)lz_cold_calloc(LZ_SEARCH_CAND_MAX, sizeof *cand))) return 0;
    int n = 0;
    int qlen = (int)strlen(q);

    /* a. heard nodes (not us, MeshCore only when enabled) */
    {
        const lz_node_rt *ns;
        int nn = lz_svc_nodes(&ns);
        const lz_identity_t *me = lz_svc_identity();
        for(int i = 0; i < nn && n < LZ_SEARCH_CAND_MAX; i++) {
            const lz_node_rt *p = &ns[i];
            if(me && p->num == me->num) continue;
            if(!LZ_MESHCORE_ENABLED && p->net == LZ_NET_MC) continue;

            int at_name = -1, at_sc = -1;
            int s_name = lz_search_score(p->name, q, &at_name);
            int s_sc   = lz_search_score(p->shortcode, q, &at_sc);
            int score = s_name > s_sc ? s_name : s_sc;
            if(score <= 0) continue;

            lz_search_result_t *r = &cand[n++];
            r->kind  = LZ_SR_NODE;
            r->ival  = i;
            r->score = score;
            snprintf(r->title, sizeof r->title, "%s", p->name);
            if(s_name > 0) {
                r->hl_at  = at_name;
                r->hl_len = qlen;
            } else {
                r->hl_at  = 0;      /* only the shortcode matched: no title highlight */
                r->hl_len = 0;
            }
            if(!isnan((double)p->snr))
                snprintf(r->sub, sizeof r->sub, "%s \xC2\xB7 %s \xC2\xB7 %+.1f SNR",
                         p->contact ? "Contact" : "Node", p->role, (double)p->snr);
            else
                snprintf(r->sub, sizeof r->sub, "%s \xC2\xB7 %s",
                         p->contact ? "Contact" : "Node", p->role);
        }
    }

    /* b. conversations: name hit, else a message hit inside last_text */
    for(int i = 0; i < lz_svc_thread_count_all() && n < LZ_SEARCH_CAND_MAX; i++) {
        lz_thread_rt *t = lz_svc_thread_at(i);
        if(!t) continue;

        int at_name = -1;
        int s_name = lz_search_score(t->name, q, &at_name);
        if(s_name > 0) {
            lz_search_result_t *r = &cand[n++];
            r->kind  = LZ_SR_THREAD;
            r->ival  = i;
            r->thread = t;
            r->score = s_name;
            snprintf(r->title, sizeof r->title, "%s", t->name);
            r->hl_at  = at_name;
            r->hl_len = qlen;
            snprintf(r->sub, sizeof r->sub, "Conversation \xC2\xB7 %.*s",
                     (int)sizeof r->sub - 17, t->last_text);
        } else {
            int at_msg = -1;
            int s_msg = lz_search_score(t->last_text, q, &at_msg);
            if(s_msg > 0) {
                lz_search_result_t *r = &cand[n++];
                r->kind  = LZ_SR_THREAD;
                r->ival  = i;
                r->thread = t;
                r->score = s_msg - 20;
                snprintf(r->title, sizeof r->title, "%.*s",
                         (int)sizeof r->title - 1, t->last_text);
                r->hl_at  = at_msg;
                r->hl_len = qlen;
                snprintf(r->sub, sizeof r->sub, "Message \xC2\xB7 %s", t->name);
            }
        }
    }

    /* c. built-in apps */
    for(int i = 0; i < 8 && n < LZ_SEARCH_CAND_MAX; i++) {
        if(!LZ_MESHCORE_ENABLED && strcmp(LZ_APPS[i].id, "meshcore") == 0) continue;
        if(!S.settings.developer && strcmp(LZ_APPS[i].id, "terminal") == 0) continue;   /* developer-only, like Home */
        int at = -1;
        int score = lz_search_score(LZ_APPS[i].name, q, &at);
        if(score <= 0) continue;
        lz_search_result_t *r = &cand[n++];
        r->kind  = LZ_SR_APP;
        r->ival  = i;
        r->score = score;
        snprintf(r->title, sizeof r->title, "%s", LZ_APPS[i].name);
        r->hl_at  = at;
        r->hl_len = qlen;
        snprintf(r->sub, sizeof r->sub, "App");
    }

    /* installed apps, also those taken off Home (the list comes from memory) */
    int locals = lz_svc_scan_apps(lz_app_lists()->apps, LZ_MAX_LOCAL_APPS);
    for(int i = 0; i < locals && n < LZ_SEARCH_CAND_MAX; i++) {
        const char *name = lz_app_lists()->apps[i].name;
        int at = -1, score = lz_search_score(name, q, &at);
        if(score <= 0) continue;
        lz_search_result_t *r = &cand[n++];
        r->kind  = LZ_SR_LOCAL;
        r->ival  = i;
        r->score = score;
        snprintf(r->title, sizeof r->title, "%s", name);
        r->hl_at  = at;
        r->hl_len = qlen;
        snprintf(r->sub, sizeof r->sub, "Installed app");
    }

    /* d. settings rows / screens */
    for(int i = 0; i < LZ_SEARCH_SETTINGS_N && n < LZ_SEARCH_CAND_MAX; i++) {
        const lz_search_setting_t *e = &LZ_SEARCH_SETTINGS[i];
        int at = -1;
        int score = lz_search_score(e->title, q, &at);
        if(score <= 0) continue;
        lz_search_result_t *r = &cand[n++];
        r->kind  = LZ_SR_SETTING;
        r->ival  = i;
        r->score = score;
        snprintf(r->title, sizeof r->title, "%s", e->title);
        r->hl_at  = at;
        r->hl_len = qlen;
        if(e->sub) {
            snprintf(r->sub, sizeof r->sub, "%s", e->sub);
        } else {
            lz_sysinfo_t si;
            lz_svc_sysinfo(&si);
            if(si.battery_pct < 0)
                snprintf(r->sub, sizeof r->sub, "System \xC2\xB7 power");
            else
                snprintf(r->sub, sizeof r->sub, "System \xC2\xB7 %s%d%% \xC2\xB7 %s",
                         si.battery_est ? "~" : "", si.battery_pct, si.usb ? "on USB" : "on battery");
        }
    }

    /* insertion sort: score desc, kind order, then title */
    for(int i = 1; i < n; i++) {
        lz_search_result_t tmp = cand[i];
        int j = i - 1;
        while(j >= 0 && lz_search_result_cmp(&cand[j], &tmp) > 0) {
            cand[j + 1] = cand[j];
            j--;
        }
        cand[j + 1] = tmp;
    }

    int ret = n < cap ? n : cap;
    for(int i = 0; i < ret; i++) out[i] = cand[i];
    return ret;
}

/* ---- open a result ---------------------------------------------------- */

void lz_search_open(const lz_search_result_t *r)
{
    switch(r->kind) {
        case LZ_SR_NODE: {
            const lz_node_rt *ns;
            int n = lz_svc_nodes(&ns);
            if(r->ival >= 0 && r->ival < n) {
                S.contact_sel = (lz_node_rt *)&ns[r->ival];
                lz_go(LZ_V_CONTACT);
            }
            break;
        }
        case LZ_SR_THREAD: {
            if(r->thread) lz_open_convo((lz_thread_rt *)r->thread);
            break;
        }
        case LZ_SR_APP: {
            if(r->ival < 0 || r->ival >= 8) break;
            lz_view_t v = LZ_V_SETTINGS;
            const char *id = LZ_APPS[r->ival].id;
            if     (!strcmp(id, "messages"))     v = LZ_V_MESSAGES;
            else if(!strcmp(id, "meshtastic"))   v = LZ_V_MESHTASTIC;
            else if(!strcmp(id, "meshcore"))     v = LZ_V_MESHCORE;
            else if(!strcmp(id, "contacts"))     v = LZ_V_CONTACTS;
            else if(!strcmp(id, "appstore"))     v = LZ_V_APPSTORE;
            else if(!strcmp(id, "terminal"))     v = LZ_V_TERMINAL;
            else if(!strcmp(id, "files"))        v = LZ_V_FILES;
            else if(!strcmp(id, "settings"))     v = LZ_V_SETTINGS;
            lz_go(v);
            break;
        }
        case LZ_SR_LOCAL:
            lz_open_local_app(&lz_app_lists()->apps[r->ival]);
            break;
        case LZ_SR_SETTING: {
            if(r->ival < 0 || r->ival >= LZ_SEARCH_SETTINGS_N) break;
            const lz_search_setting_t *e = &LZ_SEARCH_SETTINGS[r->ival];
            if(e->view == LZ_V_SETTIME) lz_settime_enter();
            lz_go_focus(e->view, e->focus >= 0 ? e->focus : 0);
            break;
        }
    }
}

/* ---- pure-logic self test --------------------------------------------- */

bool lz_search_selftest(char *err, int err_cap)
{
    #define SC(s, q, exp_score, exp_at) do { \
        int a_ = 12345; \
        int g_ = lz_search_score((s), (q), &a_); \
        if(g_ != (exp_score) || a_ != (exp_at)) { \
            if(err && err_cap > 0) \
                snprintf(err, err_cap, "score(\"%s\",\"%s\") = %d@%d, want %d@%d", \
                         (s), (q), g_, a_, (exp_score), (exp_at)); \
            return false; \
        } \
    } while(0)

    SC("Base-01",     "ba",   100,  0);   /* prefix match */
    SC("Basecamp-2G", "BA",   100,  0);   /* case-insensitive prefix */
    SC("Ava Reyes",   "rey",   80,  4);   /* word after space */
    SC("my-base",     "base",  80,  3);   /* word after '-' */
    SC("Kabab",       "bab",   50,  2);   /* mid-word, no break */
    SC("Ava",         "x",      0, -1);   /* no match */
    SC("Ava",         "",       0, -1);   /* empty query */
    SC("LongFast",    "fast",  50,  4);   /* 'F' has no word break before it */

    #undef SC

    /* Terminal app only when Developer Mode is on (matches Home) */
    {
        lz_search_result_t res[LZ_SEARCH_MAX];
        bool dev_saved = S.settings.developer;
        S.settings.developer = false;
        int n = lz_search("term", res, LZ_SEARCH_MAX);
        for(int k = 0; k < n; k++)
            if(res[k].kind == LZ_SR_APP && strcmp(LZ_APPS[res[k].ival].id, "terminal") == 0) {
                if(err && err_cap > 0)
                    snprintf(err, err_cap, "Terminal offered with Developer Mode off");
                S.settings.developer = dev_saved;
                return false;
            }
        S.settings.developer = true;
        n = lz_search("term", res, LZ_SEARCH_MAX);
        bool found = false;
        for(int k = 0; k < n; k++)
            if(res[k].kind == LZ_SR_APP && strcmp(LZ_APPS[res[k].ival].id, "terminal") == 0)
                found = true;
        S.settings.developer = dev_saved;
        if(!found) {
            if(err && err_cap > 0)
                snprintf(err, err_cap, "Terminal missing with Developer Mode on");
            return false;
        }
    }
    return true;
}