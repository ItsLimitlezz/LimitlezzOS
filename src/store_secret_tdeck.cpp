#ifdef LZ_TARGET_TDECK

#include <Arduino.h>
#include <Preferences.h>
#include <string.h>
#include <esp_attr.h>
#include <esp_private/esp_clk.h>
#include <soc/rtc.h>
#include "services/timekeep.h"

extern "C" bool lz_store_secret_save_wifi(const char *ssid, const char *pass, int autoconnect)
{
    Preferences prefs;
    if(!prefs.begin("lz_wifi", false)) return false;
    bool ok = true;
    if(ssid && ssid[0]) {
        ok = prefs.putString("ssid", ssid) > 0;
        /* Preferences::putString returns the byte count written, which is 0 for an
         * empty (open-network) password even on a fully successful write — so never
         * gate success on it. Store a real password; for an open network drop the
         * key entirely (the loader treats an absent password as empty). */
        if(pass && pass[0]) ok = prefs.putString("pass", pass) > 0 && ok;
        else                prefs.remove("pass");
        ok = prefs.putBool("auto", autoconnect != 0) > 0 && ok;
        /* Don't leave a half-written record: it would "win" over the file fallback
         * on next boot and connect with stale/missing creds. Roll back on failure. */
        if(!ok) prefs.clear();
    } else {
        prefs.remove("ssid");
        prefs.remove("pass");
        ok = prefs.putBool("auto", autoconnect != 0) > 0;
    }
    prefs.end();
    return ok;
}

extern "C" bool lz_store_secret_load_wifi(char *ssid, int sn, char *pass, int pn, int *autoconnect)
{
    if(!ssid || sn <= 0 || !pass || pn <= 0) return false;
    Preferences prefs;
    if(!prefs.begin("lz_wifi", true)) return false;
    char saved[33] = {0};
    size_t n = prefs.getString("ssid", saved, sizeof saved);
    if(autoconnect) *autoconnect = prefs.getBool("auto", true) ? 1 : 0;
    if(n == 0 || saved[0] == 0) {
        prefs.end();
        return false;
    }
    snprintf(ssid, (size_t)sn, "%s", saved);
    pass[0] = 0;
    prefs.getString("pass", pass, (size_t)pn);
    prefs.end();
    return true;
}

/* the last known time (services/timekeep.c): one 32-byte entry per save. At four
 * saves an hour a flash page fills up in more than a day, so this outlives the device. */
extern "C" bool lz_clock_flash_load(uint64_t *v)
{
    Preferences p;
    if(!p.begin("lz_clock", true)) return false;
    *v = p.getULong64("t", 0);
    p.end();
    return *v != 0;
}

extern "C" void lz_clock_flash_save(uint64_t v)
{
    Preferences p;
    if(!p.begin("lz_clock", false)) return;
    p.putULong64("t", v);
    p.end();
}

/* the clocks over a restart: in memory that no reset clears */
static RTC_NOINIT_ATTR lz_clock_kept_t g_clock_kept;
extern "C" lz_clock_kept_t *lz_clock_kept(void) { return &g_clock_kept; }
extern "C" uint64_t lz_clock_rtc(void) { return rtc_time_get(); }
extern "C" uint64_t lz_clock_rtc_ms(uint64_t ticks) { return rtc_time_slowclk_to_us(ticks, esp_clk_slowclk_cal_get()) / 1000; }

/* services/store.c: which of name and keys are on a card. Written once per file. */
extern "C" unsigned lz_on_card_flash_load(void)
{
    Preferences p;
    if(!p.begin("lz_card", true)) return 0;
    unsigned v = p.getUInt("has", 0);
    p.end();
    return v;
}

extern "C" void lz_on_card_flash_save(unsigned files)
{
    Preferences p;
    if(!p.begin("lz_card", false)) return;
    p.putUInt("has", files);
    p.end();
}

#endif /* LZ_TARGET_TDECK */
