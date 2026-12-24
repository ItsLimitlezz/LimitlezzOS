/**
 * The user's private Meshtastic channels: the table on the card (mt_chan.cfg, it holds
 * the keys), share links, and joining and leaving. The codec (mtproto.c) keeps the
 * channels in use, the chats are in mesh_core.c.
 *
 * Keys must not get into the log, the debug trace or the console: nothing here prints one.
 */
#ifndef LZ_MT_CHANNELS_H
#define LZ_MT_CHANNELS_H

#include "mtproto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_CHAN_LINK_MAX  200     /* our share link for one channel, with the 0 */
#define LZ_CHAN_INPUT_MAX 800     /* longest link that is read: eight channels */
#define LZ_CHAN_KEY_TEXT  48      /* a key as base64 */

typedef enum {
    LZ_CHAN_OK, LZ_CHAN_THERE, LZ_CHAN_PUBLIC, LZ_CHAN_FULL, LZ_CHAN_NONE,
    LZ_CHAN_BAD_NAME, LZ_CHAN_BAD_KEY, LZ_CHAN_BAD_LINK,
    LZ_CHAN_HELD,                 /* the file with the keys cannot be read: it is not replaced */
    LZ_CHAN_CARD,                 /* no card, or it does not take the file */
} lz_chan_result_t;
const char *lz_chan_result_text(lz_chan_result_t r);     /* one short sentence for the user */

typedef struct {
    int      added, there;        /* `there`: known before */
    bool     other_radio;         /* the link belongs to a mesh with other radio settings than ours */
    int      preset, slot;        /* then: what to give lz_mt_radio_set() to hear it; preset -1 = we cannot */
    uint32_t id;                  /* the first one that was added, or was there */
} lz_chan_added_t;

void lz_chan_load(void);          /* at the start, and when the card can be read again */
bool lz_chan_known(void);         /* false: which channels there are is not known (card trouble) */
int  lz_chan_count(void);         /* private ones */
const mt_channel_t *lz_chan_at(int n);                   /* n-th private one, NULL = no more */
const mt_channel_t *lz_chan_by_id(uint32_t id);          /* NULL = no such channel (or id 0) */
const char *lz_chan_name(const mt_channel_t *c);         /* never empty */
bool lz_chan_is_open(const mt_channel_t *c);             /* no key or a well-known one: anyone can read it */

lz_chan_result_t lz_chan_new(const char *name, uint32_t *id);                    /* with a random key */
lz_chan_result_t lz_chan_join(const char *name, const char *key, uint32_t *id);  /* key: base64 */
lz_chan_result_t lz_chan_add_link(const char *link, lz_chan_added_t *out);       /* never replaces anything */
lz_chan_result_t lz_chan_leave(uint32_t id);             /* also for a chat whose key is lost */

/* Console: "mt <args>". Prints no key, and wipes a link in args. lz_chan_secret_at(): from
 * which character on a typed line holds a link, so must not be echoed; -1 = nowhere. */
void lz_chan_command(char *args, void (*print)(const char *line));
int  lz_chan_secret_at(const char *line);

/* These hold the key. Only for the screen, and wipe the buffer afterwards. */
bool lz_chan_link(uint32_t id, char *buf, int n);
bool lz_chan_key_text(uint32_t id, char *buf, int n);

/* The table as the phone app wants it, slot by slot. lz_chan_make() fills in one channel, with
 * its id (false: this cannot be a channel). lz_chan_put() saves and uses all of them, or
 * changes nothing. A channel that is gone is left as with lz_chan_leave(); one with another
 * name or key in its place is another channel: the old chat stays to be read, without a key. */
bool lz_chan_make(mt_channel_t *c, const char *name, int name_len, const uint8_t *psk, int psk_len);
bool lz_chan_is_public(const mt_channel_t *c);           /* it is LongFast itself */
lz_chan_result_t lz_chan_put(const mt_channel_t want[MT_CHANNELS]);      /* id 0 = empty; slot 0 is not looked at */

#ifdef __cplusplus
}
#endif
#endif
