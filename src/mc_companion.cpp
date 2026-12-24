#ifdef LZ_TARGET_TDECK

#include <Arduino.h>
#include <string.h>
#include <stdlib.h>
#include "services/mesh.h"
#include "services/debug_trace.h"
#include "services/cold_mem.h"
#include "ui/ui.h"

#define MC_USB_LINE_MAX 512
#define MC_USB_OUT_MAX  1200     /* one answer, or some events */

static bool g_mc_usb;
static char *g_mc_line, *g_mc_out;
static uint16_t g_mc_len;

extern "C" bool lz_mcc_usb_active(void)
{
    return g_mc_usb;
}

extern "C" void lz_mcc_usb_set_active(bool on)
{
    if(on) {
        if(lz_mtc_active()) lz_mtc_set_active(false);
        if(lz_mtc_ble_enabled()) lz_mtc_ble_set_enabled(false);
        if(!g_mc_line) g_mc_line = (char *)malloc(MC_USB_LINE_MAX);
        if(!g_mc_out) g_mc_out = (char *)lz_cold_calloc(1, MC_USB_OUT_MAX);
        if(!g_mc_line || !g_mc_out) {
            g_mc_usb = false;
            g_mc_len = 0;
            return;
        }
    }
    if(g_mc_usb != on) lz_dbg_log(LZ_DBG_SYS, NULL, on ? "mc companion on" : "mc companion off");
    g_mc_usb = on;
    g_mc_len = 0;
}

extern "C" int lz_mcc_usb_status(char *buf, int n)
{
    return snprintf(buf, (size_t)n, "MeshCore USB companion: %s%s",
                    g_mc_usb ? "MC0 attached" : "off",
                    g_mc_usb ? " (send MC0 <id> EXIT for console)" : "");
}

extern "C" int lz_mcc_usb_selftest(char *buf, int n)
{
    char svc[80];
    int written = lz_svc_mc_companion_selftest(svc, sizeof svc);
    (void)written;
    bool ok = strstr(svc, "PASS") != NULL;
    return snprintf(buf, (size_t)n, "MeshCore USB MC0 selftest: %s | %s",
                    ok ? "PASS" : "FAIL", svc);
}

static void mc_usb_handle_line(void)
{
    bool exit_mode = false;
    if(!g_mc_line || !g_mc_out) return;
    g_mc_line[g_mc_len] = 0;
    lz_svc_mc_companion_handle_line(g_mc_line, g_mc_out, MC_USB_OUT_MAX, &exit_mode);
    if(g_mc_out[0]) Serial.print(g_mc_out);
    g_mc_len = 0;
    if(exit_mode) {
        if(g_mc_usb) lz_dbg_log(LZ_DBG_SYS, NULL, "mc companion off");
        g_mc_usb = false;
        Serial.print("\nlz> ");
    }
}

extern "C" void lz_mcc_usb_poll(void)
{
    if(!g_mc_line || !g_mc_out) {
        g_mc_usb = false;
        g_mc_len = 0;
        return;
    }
    while(Serial.available()) {
        lz_note_activity();
        char c = (char)Serial.read();
        if(c == '\r') continue;
        if(c == '\n') {
            mc_usb_handle_line();
        } else if(g_mc_len < MC_USB_LINE_MAX - 1) {
            g_mc_line[g_mc_len++] = c;
        } else {
            static const char msg[] =
                "MC0 0 ERR code=bad_request retry=0 message=line%20too%20long\n";
            Serial.print(msg);
            g_mc_len = 0;
        }
    }
    if(lz_svc_mc_companion_drain_events(g_mc_out, 700) > 0) Serial.print(g_mc_out);
}

#endif /* LZ_TARGET_TDECK */
