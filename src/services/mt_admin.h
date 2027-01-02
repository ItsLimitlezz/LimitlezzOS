/**
 * Settings that the official phone app changes on this device (AdminMessage, as in firmware
 * 2.7.26). Only for messages from the link itself: paired Bluetooth, or USB in companion
 * mode. What comes by radio never gets here.
 *
 * What the T-Deck has can be changed. Everything else is refused, with a text that the app
 * shows; nothing is accepted and then ignored. Between begin_edit_settings and
 * commit_edit_settings the changes are only collected: commit does all of them, or none.
 */
#ifndef LZ_MT_ADMIN_H
#define LZ_MT_ADMIN_H

#include "mt_api.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MT_ADMIN_NOTE 176        /* enough for all kinds of changes at once */
typedef struct {
    int         error;           /* Routing.Error for the app */
    const char *why;             /* NULL, or what the user should read on the phone */
    char        text[120];       /* room for `why` */
    uint64_t    show;            /* MT_SHOW_*: tell the app again what is in force there */
    char        note[MT_ADMIN_NOTE];     /* "", or what changed ("name, channels"): for the T-Deck's own screen */
} mt_admin_out_t;

/* One request that is not a question. now_ms: lz_tick_ms(). */
void mt_admin_set(const mt_api_self_t *self, const uint8_t *req, int len, uint32_t now_ms, mt_admin_out_t *out);
bool mt_admin_open(uint32_t now_ms);     /* changes were begun, and can still be completed */
void mt_admin_drop(void);        /* the app starts again: what was not committed is forgotten */
void mt_admin_link_gone(void);   /* ...and it is not connected any more: also what it asked for once */

/* The settings that belong to the screens: src/ui/phone.c */
typedef struct {
    uint8_t tx;                  /* 0-3, MT_ADMIN_TX_DBM */
    bool    clock24, gps;
    uint8_t mc_path;             /* 0-2, MeshCore's path.hash.mode. Only its app changes it */
} lz_phone_settings_t;
extern const uint8_t MT_ADMIN_TX_DBM[4];
void lz_phone_settings(lz_phone_settings_t *out);
void lz_phone_settings_set(const lz_phone_settings_t *in);     /* used at once, and saved */
void lz_phone_note(const char *note);                          /* shown for a moment */

#ifdef __cplusplus
}
#endif
#endif
