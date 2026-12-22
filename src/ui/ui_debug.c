#include "ui_debug.h"
#include "../services/debug_trace.h"
#include <stdio.h>
#include <string.h>

const char *lz_view_name(lz_view_t v)
{
    static const char *const N[] = {
        "Onboard", "Lock", "Home", "Messages", "Convo",
        "Meshtastic", "MeshCore", "AppStore",
        "LocalApp", "LocalAppRun", "Contacts", "Contact", "Settings",
        "System", "Terminal", "Files", "WiFi", "SetTime", "TZPick",
        "TouchCal", "Control", "Search",
    };
    _Static_assert(sizeof N / sizeof N[0] == LZ_V_COUNT, "name every view");
    return (unsigned)v < LZ_V_COUNT ? N[v] : "?";
}

const char *lz_key_name(lz_key_t k)
{
    static const char *const N[] = { "up", "down", "left", "right", "enter", "back", "char", "del" };
    _Static_assert(sizeof N / sizeof N[0] == LZ_K_DEL + 1, "name every key");
    return (unsigned)k <= LZ_K_DEL ? N[k] : "?";
}

bool lz_dbg_typing(void)
{
    return S.view == LZ_V_CONVO || S.view == LZ_V_ONBOARD || S.view == LZ_V_TERMINAL ||
           S.view == LZ_V_SEARCH || (S.view == LZ_V_WIFI && S.wifi_pw_mode);
}

static char g_last_input[32];
void lz_dbg_note_input(const char *what) { snprintf(g_last_input, sizeof g_last_input, "%s", what ? what : ""); }
const char *lz_dbg_last_input(void) { return g_last_input; }
