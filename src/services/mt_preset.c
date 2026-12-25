/** Meshtastic's radio presets — see mt_preset.h. */
#include "mt_preset.h"
#include "mtproto.h"
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <stdlib.h>

/* MeshRadio.h and DisplayFormatters.cpp of 2.7.26. Two names differ: "LongMod" on the air. */
static const mt_preset_t PRESET[MT_PRESETS] = {
    { 1, "LongSlow",   "LongSlow",     "Longest range, very slow",             125, 12, 8 },
    { 7, "LongMod",    "LongModerate", "Very long range, slow",                125, 11, 8 },
    { 0, "LongFast",   "LongFast",     "Long range, the usual one",     250, 11, 5 },
    { 9, "LongTurbo",  "LongTurbo",    "Long range, a bit faster",             500, 11, 8 },
    { 3, "MediumSlow", "MediumSlow",   "Medium range, 2 times faster",         250, 10, 5 },
    { 4, "MediumFast", "MediumFast",   "Medium range, 3 times faster",         250,  9, 5 },
    { 5, "ShortSlow",  "ShortSlow",    "Short range, 6 times faster",          250,  8, 5 },
    { 6, "ShortFast",  "ShortFast",    "Short range, 10 times faster",         250,  7, 5 },
    { 8, "ShortTurbo", "ShortTurbo",   "Shortest range, 20 times faster",      500,  7, 5 },
};
#define LONGFAST (&PRESET[2])
#define BAND_KHZ 26000                              /* the US band, 902 to 928 MHz, without gaps between the slots */

const mt_preset_t *mt_preset_at(int i) { return i >= 0 && i < MT_PRESETS ? &PRESET[i] : NULL; }
const mt_preset_t *mt_preset_by(int num)
{
    for(int i = 0; i < MT_PRESETS; i++) if(PRESET[i].num == num) return &PRESET[i];
    return NULL;
}

static bool same(const char *a, const char *b)
{
    for(;;) {
        while(*a == '-' || *a == '_' || *a == ' ') a++;
        while(*b == ' ') b++;
        char x = *a++, y = *b++;
        if(x >= 'A' && x <= 'Z') x += 32;
        if(y >= 'A' && y <= 'Z') y += 32;
        if(x != y) return false;
        if(!x) return true;
    }
}
const mt_preset_t *mt_preset_find(const char *s)
{
    for(int i = 0; i < MT_PRESETS; i++) if(same(s, PRESET[i].air) || same(s, PRESET[i].name)) return &PRESET[i];
    return NULL;
}

int mt_preset_slots(const mt_preset_t *p) { return BAND_KHZ / (int)p->khz; }
int mt_preset_auto_slot(const mt_preset_t *p, const char *main_name)
{
    uint32_t h = 5381;
    for(const char *s = main_name && main_name[0] ? main_name : p->air; *s; s++) h = h * 33 + (uint8_t)*s;
    return (int)(h % (uint32_t)mt_preset_slots(p)) + 1;
}
float mt_preset_mhz(const mt_preset_t *p, int slot) { return 902.0f + (slot - 0.5f) * p->khz / 1000.0f; }
int mt_preset_slot_at(const mt_preset_t *p, float mhz)
{
    if(!(mhz > 902.0f && mhz < 928.0f)) return 0;
    int s = (int)((mhz - 902.0f) * 1000.0f / p->khz) + 1;
    float off = s <= mt_preset_slots(p) ? mt_preset_mhz(p, s) - mhz : 1;
    return off > -0.005f && off < 0.005f ? s : 0;
}
float mt_preset_symbol_ms(const mt_preset_t *p) { return (float)(1UL << p->sf) / p->khz; }
uint32_t mt_preset_slot_ms(const mt_preset_t *p) { return (uint32_t)(2.5f * mt_preset_symbol_ms(p) + 7.6f); }

uint32_t mt_preset_wait(const mt_preset_t *p, uint32_t longfast_ms)
{
    return longfast_ms * mt_preset_slot_ms(p) / mt_preset_slot_ms(LONGFAST);
}

/* ---------- next to MeshCore ---------- */

void mt_preset_heard(const mt_preset_t *p, int airtime, int *mt, int *mc)
{
    static const uint8_t HEARD[MT_PRESETS][2] = {          /* as PRESET */
        { 97, 46 }, { 97, 68 }, { 96, 87 }, { 99, 89 }, { 99, 89 }, { 95, 93 }, { 71, 94 }, { 76, 83 }, { 73, 82 } };
    static const uint8_t LONGSLOW[2][2] = { { 96, 57 }, { 86, 67 } };     /* only this one depends on the split */
    const uint8_t *h = p == &PRESET[0] && airtime > 0 ? LONGSLOW[airtime > 1] : HEARD[p - PRESET];
    *mt = h[0];
    *mc = h[1];
}

const char *mt_preset_warn(const mt_preset_t *p, int airtime, char *buf, int n)
{
    int heard[2];
    mt_preset_heard(p, airtime, &heard[0], &heard[1]);
    int worst = heard[1] < heard[0], missed = 100 - heard[worst];
    if(missed < 20) return NULL;
    snprintf(buf, (size_t)n, "With both networks on, about %s %s messages %s missed.",
             missed >= 45 ? "half of the" : missed >= 38 ? "2 in 5" : missed >= 29 ? "1 in 3" : missed >= 22 ? "1 in 4" : "1 in 5",
             worst ? "MeshCore" : "Meshtastic", missed >= 38 ? "are" : "is");
    return buf;
}

/* ---------- what this device uses ---------- */

static const mt_preset_t *g_p = LONGFAST;           /* chosen */
static int                g_slot;
static const char        *g_air = "LongFast";       /* on the air: the radio changes over a moment later */
static void (*g_save)(int, int);

mt_radio_t mt_radio(void) { return (mt_radio_t){ g_p, g_slot }; }
const char *mt_radio_name(void) { return g_p->name; }
int mt_radio_slot(void) { return g_slot ? g_slot : mt_preset_auto_slot(g_p, mt_channel_get(0)->name); }
const char *mt_air_name(void) { return g_air; }
void mt_air_name_use(const mt_preset_t *p) { g_air = p->air; }

bool lz_mt_radio_ok(int preset, int slot)
{
    const mt_preset_t *p = mt_preset_by(preset);
    return p && slot >= 0 && slot <= mt_preset_slots(p);
}

static void use(const mt_preset_t *p, int slot)
{
    if(p == g_p && slot == g_slot) return;
    g_p = p;
    g_slot = slot;
    lz_backend_set_mt_radio();
}

bool lz_mt_radio_set(int preset, int slot)
{
    if(!lz_mt_radio_ok(preset, slot)) return false;
    const mt_preset_t *was = g_p;
    int was_slot = mt_radio_slot();
    use(mt_preset_by(preset), slot);
    if(g_p != was || mt_radio_slot() != was_slot) lz_core_on_mt_radio();
    if(g_save) g_save(preset, slot);
    return true;
}

void lz_mt_radio_fit(int *preset, int *slot)
{
    if(!mt_preset_by(*preset)) *preset = MT_PRESET_DEFAULT, *slot = 0;
    if(!lz_mt_radio_ok(*preset, *slot)) *slot = 0;
}

void lz_mt_radio_load(int preset, int slot)
{
    lz_mt_radio_fit(&preset, &slot);
    use(mt_preset_by(preset), slot);
}
void lz_mt_radio_on_save(void (*save)(int preset, int slot)) { g_save = save; }

/* A message and its answer are two frames of about 60 bytes, and the official firmware
 * repeats either after that time, 56 slots and 4.5 s. So it is the first three that differ. */
static int32_t answer_part(const mt_preset_t *p)
{
    int de = mt_preset_symbol_ms(p) >= 16.0f ? 2 : 0, per = 4 * (p->sf - de), bits = 8 * 60 + 44 - 4 * p->sf;
    float sym = MT_PREAMBLE + 12.25f + (float)((bits + per - 1) / per * p->cr);
    return (int32_t)(2 * sym * mt_preset_symbol_ms(p)) + 56 * (int32_t)mt_preset_slot_ms(p);
}
uint32_t mt_answer_ms(uint32_t longfast_ms, int ways)
{
    int32_t ms = (int32_t)longfast_ms + ways * (answer_part(g_p) - answer_part(LONGFAST));
    return ms < 1000 ? 1000 : (uint32_t)ms;
}

/* ---------- console ---------- */

bool lz_mt_radio_command(const char *args, int airtime, void (*print)(const char *line))
{
    char line[96];
    while(*args == ' ') args++;
    bool slot = !strncmp(args, "slot", 4) && (!args[4] || args[4] == ' ');
    if(!slot && (strncmp(args, "preset", 6) || (args[6] && args[6] != ' '))) return false;
    args += slot ? 4 : 6;
    while(*args == ' ') args++;
    if(*args) {
        int preset = g_p->num, n = 0;
        if(slot) {
            char *end;
            long v = strtol(args, &end, 10);
            while(*end == ' ') end++;
            n = *end || v < 0 || v > 9999 ? -1 : (int)v;
        } else {
            const mt_preset_t *p = mt_preset_find(args);
            preset = p ? p->num : -1;
            if(p == g_p) n = g_slot;              /* the one in use: nothing changes */
        }
        if(!lz_mt_radio_set(preset, n)) {
            if(slot) snprintf(line, sizeof line, "[err] %s has the slots 1 to %d, 0 = automatic", g_p->name, mt_preset_slots(g_p));
            else snprintf(line, sizeof line, "[err] no such preset, see: mt preset");
            print(line);
            return true;
        }
        print("[ok] in use now");
    }
    snprintf(line, sizeof line, "Meshtastic preset: %s, frequency slot %d%s, %.4f MHz", g_p->name, mt_radio_slot(),
             g_slot ? "" : " (automatic)", (double)mt_preset_mhz(g_p, mt_radio_slot()));
    print(line);
    if(airtime >= 0 && mt_preset_warn(g_p, airtime, line, sizeof line)) print(line);
    if(slot || *args) return true;
    for(int i = 0; i < MT_PRESETS; i++) {
        snprintf(line, sizeof line, "  %-13s %s", PRESET[i].name, PRESET[i].say);
        print(line);
    }
    return true;
}
