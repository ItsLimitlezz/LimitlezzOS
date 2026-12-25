/**
 * Which radio settings Meshtastic uses: the presets of firmware 2.7.26 for the US band, and
 * the frequency that goes with them. No other regions.
 *
 * Both sides of a mesh need the same preset and the same frequency slot. The slot is chosen
 * from the name of the main channel, or set by hand. A channel without a name is called like
 * the preset, on the air as well: its header hash changes with it.
 */
#ifndef LZ_MT_PRESET_H
#define LZ_MT_PRESET_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MT_PRESETS        9
#define MT_PRESET_DEFAULT 0            /* LongFast */
#define MT_PREAMBLE       16           /* symbols, with every preset */

typedef struct {
    uint8_t     num;                   /* Config.LoRaConfig.ModemPreset: in settings.cfg, links and for the app */
    const char *air;                   /* its name on the air */
    const char *name;                  /* and on our screens */
    const char *say;                   /* range against speed, one short line */
    float       khz;
    uint8_t     sf, cr;                /* cr 5 = 4/5 */
} mt_preset_t;

const mt_preset_t *mt_preset_at(int i);             /* 0..8, the farthest first */
const mt_preset_t *mt_preset_by(int num);           /* NULL = none of ours */
const mt_preset_t *mt_preset_find(const char *s);   /* either name, any case; "-", "_" and blanks don't matter. NULL = none */

int   mt_preset_slots(const mt_preset_t *p);        /* how many frequencies there are, numbered from 1 */
int   mt_preset_auto_slot(const mt_preset_t *p, const char *main_name);   /* main_name: "" = without a name */
float mt_preset_mhz(const mt_preset_t *p, int slot);
int   mt_preset_slot_at(const mt_preset_t *p, float mhz);                 /* 0 = no slot is there */
float mt_preset_symbol_ms(const mt_preset_t *p);
uint32_t mt_preset_slot_ms(const mt_preset_t *p);   /* the unit of all random waits: 28 ms with LongFast */

/* With MeshCore on as well, the radio listens to one network at a time. How much of each is
 * heard then, in %: calculated by the test of the radio driver, which also compares it
 * (tests/radio_bus, "presets"; the table is in docs/dual-mesh-radio-design.md).
 * airtime: LZ_AIRTIME_*. */
void mt_preset_heard(const mt_preset_t *p, int airtime, int *mt, int *mc);
/* What to tell the user about that, one sentence, or NULL if little is missed */
const char *mt_preset_warn(const mt_preset_t *p, int airtime, char *buf, int n);

/* ---- what this device uses ---- */
typedef struct { const mt_preset_t *p; int slot; } mt_radio_t;      /* slot 0 = automatic */
mt_radio_t mt_radio(void);                          /* as chosen; p is never NULL */
int   mt_radio_slot(void);                          /* the slot in use, never 0 */
const char *mt_radio_name(void);                    /* for the screens: "LongFast" */

/* Change preset and frequency slot, from the settings, the console or the phone app.
 *   preset: ModemPreset as in a LoRaConfig (0 = LONG_FAST ... 9 = LONG_TURBO)
 *   slot:   its channel_num, 0 = automatic
 * true:  in use from now on without a restart, and saved. Also when nothing changes.
 * false: refused, and nothing has changed: not a preset we have (2, VERY_LONG_SLOW, and
 *        numbers of later firmware), or the slot does not exist with it. The official
 *        firmware does not refuse a slot that is too large, it starts again from 1.
 * Only for the main loop. Returns at once. If a frame is on the air it ends as it began; what
 * waits to be sent on Meshtastic is given up, and reported like a message the radio could not
 * send: it was made for the other people. For a LoRaConfig with use_preset off, another
 * region, or an override_frequency there is nothing here: refuse those yourself. */
bool lz_mt_radio_set(int preset, int slot);
bool lz_mt_radio_ok(int preset, int slot);          /* would it be accepted? */
void lz_mt_radio_fit(int *preset, int *slot);       /* what does not exist becomes the default */
void lz_mt_radio_load(int preset, int slot);        /* as saved. Does not save */
/* Another preset or frequency is in use from now on: what waits for an answer is over, because
 * nobody there knows of it (mesh_core.c, and mt_companion.cpp for the phone app) */
void lz_core_on_mt_radio(void);
void lz_mtc_radio_moved(void);
void lz_mt_radio_on_save(void (*save)(int preset, int slot));       /* the settings: keep this */

/* Console: "mt preset [name]" and "mt slot [n]". args: what follows "mt". False: not one of
 * these. airtime: LZ_AIRTIME_* with both networks on, or -1. */
bool lz_mt_radio_command(const char *args, int airtime, void (*print)(const char *line));

/* ---- for the radio driver and the codec ---- */
const char *mt_air_name(void);                      /* what a channel without a name is called on the air now */
void mt_air_name_use(const mt_preset_t *p);
void lz_backend_set_mt_radio(void);                 /* the driver's: the choice has changed, take it over */
/* A wait of LongFast, in slots of 28 ms, as long as it must be with this preset */
uint32_t mt_preset_wait(const mt_preset_t *p, uint32_t longfast_ms);
/* How long until a message is answered, where it takes longfast_ms with LongFast */
uint32_t mt_answer_ms(uint32_t longfast_ms, int ways);

#ifdef __cplusplus
}
#endif
#endif
