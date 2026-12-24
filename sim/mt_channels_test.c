/* Private Meshtastic channels: against frames and links made by the official software
 * (mt_channel_vectors.h), the file with the keys on a card that fails, and above all that
 * nothing typed in a private channel ever goes out on the public one. */
#include "../src/services/mesh.h"
#include "../src/services/mt_api.h"
#include "../src/services/mt_channels.h"
#include "card_fault.h"
#include "mt_channel_vectors.h"
#include "sim_fs.h"
#include "sim_radio.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DIR_ "lzdata_channels"
#define N_VEC ((int)(sizeof MTC / sizeof MTC[0]))
extern int  lz_store_load_tail(const char *addr, lz_msg_rt *ring, int cap);
extern int  lz_store_load_threads(lz_thread_rt *out, int cap);
extern void lz_store_init(const char *datadir);
extern int  lz_store_test_cut;

static int s_fails;
#define CHECK(cond, msg) do { bool ok_ = (cond); printf("%s: channels: %s\n", ok_ ? "ok  " : "FAIL", msg); if(!ok_) s_fails++; } while(0)

static mt_channel_t vec(int i)
{
    mt_channel_t c = { 1000u + (uint32_t)i, "", { 0 }, (uint8_t)MTC[i].psk_len };
    snprintf(c.name, sizeof c.name, "%s", MTC[i].name);
    memcpy(c.psk, MTC[i].psk, sizeof c.psk);
    return c;
}
static void none(void) { for(int i = 1; i < MT_CHANNELS; i++) mt_channel_set(i, NULL); }

/* slot a frame of the official software opens on, with the right text; -2 = wrong text */
static int opens(const mtc_vec_t *v)
{
    mt_frame_t f;
    mt_data_t d;
    if(!mt_header_read(v->frame, v->len, &f)) return -3;
    int s = mt_channel_open(&f, &d);
    if(s >= 0 && (d.portnum != MT_PORT_TEXT || d.plen != strlen(v->text) || memcmp(d.payload, v->text, d.plen))) return -2;
    return s;
}

static void test_codec(void)
{
    bool hash = true, theirs = true, same = true, foreign = true;
    none();
    for(int i = 1; i < N_VEC; i++) foreign = foreign && opens(&MTC[i]) == -1;
    CHECK(opens(&MTC[0]) == 0 && foreign, "without private channels only the LongFast frame opens");
    for(int i = 1; i < N_VEC; i++) { mt_channel_t c = vec(i); mt_channel_set(i, &c); }
    for(int i = 0; i < N_VEC; i++) {
        uint8_t b[256];
        hash = hash && mt_channel_hash_at(i) == MTC[i].hash;
        theirs = theirs && opens(&MTC[i]) == i;
        int n = mt_build_text_at(i, b, sizeof b, 0x433E1D20u, MT_BROADCAST, MTC[i].id, 3, false, MTC[i].text);
        same = same && n == MTC[i].len && !memcmp(b, MTC[i].frame, (size_t)n);
    }
    CHECK(N_VEC == MT_CHANNELS && hash, "hashes as in the official software: 16, 32, 1 byte, short, no key, not encrypted");
    CHECK(theirs, "each frame of the official software opens, on its own channel");
    CHECK(same, "our frames are byte for byte those of the official software");
    uint8_t b[256];
    int n = mt_build_text(b, sizeof b, 0x433E1D20u, MT_BROADCAST, MTC[0].id, 3, false, MTC[0].text);
    CHECK(n == MTC[0].len && !memcmp(b, MTC[0].frame, (size_t)n), "LongFast frames are as they always were");

    CHECK(MTC[1].hash == MTC[7].hash && opens(&MTC[1]) == 1 && opens(&MTC[7]) == 7, "two channels with the same hash: each message finds its own");
    mt_channel_t c1 = vec(1), c7 = vec(7);
    mt_channel_set(1, &c7); mt_channel_set(7, &c1);
    CHECK(opens(&MTC[1]) == 7 && opens(&MTC[7]) == 1, "...in the other order as well");
    mt_channel_set(1, NULL); mt_channel_set(7, &c7);
    CHECK(opens(&MTC[1]) == -1 && mt_channel_hash_at(1) == -1, "right hash, wrong key: not taken for a message");
    uint32_t seed = 1;
    int wrong = 0;
    for(int i = 0; i < 200000; i++) {             /* the same with noise instead of one frame */
        mt_frame_t f;
        mt_data_t d;
        mt_header_read(MTC[1].frame, MTC[1].len, &f);
        for(int k = 0; k < f.plen; k++) { seed = seed * 1664525u + 1013904223u; f.payload[k] = (uint8_t)(seed >> 24); }
        if(i % 10) f.id = seed;
        wrong += mt_channel_open(&f, &d) >= 0;
    }
    printf("      %d of 200000 noise packets taken for a message\n", wrong);
    CHECK(wrong < 60, "noise with a matching hash is hardly ever taken for a message");
    CHECK(mt_channel_slot(0) == 0 && mt_channel_slot(1002) == 2 && mt_channel_slot(1001) == -1, "a channel that is gone has no slot");
    memcpy(b, "abc", 3);
    CHECK(!mt_crypt_at(1, b, 3, 1, 1) && !mt_crypt_at(8, b, 3, 1, 1) && !mt_crypt_at(-1, b, 3, 1, 1) && !memcmp(b, "abc", 3) &&
          mt_build_text_at(1, b, sizeof b, 1, MT_BROADCAST, 1, 3, false, "x") < 0, "nothing is built for a free slot");
    none();
}

/* ---- the whole device ---- */

static void fresh(void)
{
    cf_clear();
    sim_reset_dir(DIR_); sim_mkdirs(DIR_);
    lz_svc_init(DIR_, false);
    sim_set_auto_traffic(false);
}
static void restart(void) { lz_svc_flush(); lz_svc_init(DIR_, false); }

/* What the last message went out as: its slot, -1 = nothing was sent, -2 = nobody here can read it.
 * Also looks at it with the eyes of somebody who only has the public channel. */
static bool s_public;
static int air(const char *text)
{
    uint8_t b[256];
    int n = sim_radio_last_air(b);
    mt_frame_t f;
    mt_data_t d;
    s_public = false;
    if(!n) return -1;
    mt_header_read(b, n, &f);
    uint8_t p[256];
    memcpy(p, f.payload, f.plen);
    mt_crypt(p, f.plen, f.from, f.id);
    /* by content: one random key in 256 has the hash of the public channel */
    s_public = mt_data_decode(p, f.plen, &d) && d.portnum == MT_PORT_TEXT && d.plen == strlen(text) && !memcmp(d.payload, text, d.plen);
    for(int i = 0; i + (int)strlen(text) <= n; i++) s_public |= !memcmp(b + i, text, strlen(text));    /* readable as it is */
    int s = mt_channel_open(&f, &d);
    return s >= 0 && d.plen == strlen(text) && !memcmp(d.payload, text, d.plen) ? s : -2;
}
static int last_status(const char *text)          /* of our message in the open chat, -1 = not there */
{
    const lz_msg_rt *t;
    for(int n = lz_svc_tail(&t); n-- > 0;) if(t[n].self && !strcmp(t[n].text, text)) return t[n].status;
    return -1;
}
static bool fails_in(lz_thread_rt *t, const char *text)      /* not sent, and shown as failed */
{
    sim_radio_last_air((uint8_t[256]){ 0 });
    bool ok = lz_svc_send_text(t, text);
    return ok && air(text) == -1 && last_status(text) == LZ_MSG_FAILED;
}
static bool goes_private(lz_thread_rt *t, const char *text)
{
    sim_radio_last_air((uint8_t[256]){ 0 });
    return lz_svc_send_text(t, text) && air(text) > 0 && !s_public && last_status(text) == LZ_MSG_NONE;
}

/* A saved chat that an older version would take for LongFast? They take every row with this number. */
static int old_channels(void)
{
    static char b[32768];
    int n = sim_read_file(DIR_ "/threads.idx", (uint8_t *)b, sizeof b - 1), bad = 0;
    b[n > 0 ? n : 0] = 0;
    for(char *l = strtok(b, "\n"); l; l = strtok(NULL, "\n"))
        bad += strstr(l, "|4294967295|") && strncmp(l, "longfast|", 9) && strncmp(l, "mcpublic|", 9);
    return bad + (strstr(b, "ch") == b);
}

static void test_links(void)
{
    lz_chan_added_t a;
    fresh();
    CHECK(lz_chan_add_link(MTC_LINK_WHOLE, &a) == LZ_CHAN_OK && a.added == 3 && !a.other_radio && lz_chan_count() == 3 &&
          !strcmp(lz_chan_at(0)->name, "Key16") && !memcmp(lz_chan_at(0)->psk, MTC[1].psk, 32) && lz_chan_at(1)->psk_len == 32 && lz_chan_is_open(lz_chan_at(2)),
          "a stock device's link: its private channels are added, LongFast and a channel with its key too");
    fresh();
    CHECK(lz_chan_add_link(MTC_LINK_ADD, &a) == LZ_CHAN_OK && a.added == 1 && opens(&MTC[1]) == 1, "official 'add' link: that channel opens the official frame");
    CHECK(lz_chan_add_link(MTC_LINK_ADD, &a) == LZ_CHAN_THERE && a.id == lz_chan_at(0)->id && lz_chan_count() == 1, "the same link again: nothing changes");
    CHECK(lz_chan_add_link(MTC_LINK_PUBLIC, &a) == LZ_CHAN_PUBLIC && lz_chan_count() == 1, "a link to LongFast itself adds nothing");
    CHECK(lz_chan_add_link(MTC_LINK_SAME_SLOT, &a) == LZ_CHAN_THERE && !a.other_radio, "frequency slot 20 is ours");
    CHECK(lz_chan_add_link(MTC_LINK_EU, &a) == LZ_CHAN_OK && a.other_radio, "another region is noticed");
    CHECK(lz_chan_add_link(MTC_LINK_SLOW, &a) == LZ_CHAN_THERE && a.other_radio, "another preset is noticed");
    fresh();
    CHECK(lz_chan_add_link(MTC_LINK_OWN_MAIN, &a) == LZ_CHAN_OK && a.added == 2 && a.other_radio && lz_chan_at(1)->psk_len == 32 &&
          !memcmp(lz_chan_at(1)->psk, MTC[2].psk, 32), "a mesh with a private main channel: a channel without a key uses that one's");
    fresh();
    CHECK(lz_chan_add_link(MTC_LINK_OTHER_NAME, &a) == LZ_CHAN_OK && a.other_radio, "a main channel with another name is on another frequency");

    /* our link, read back in every form it is passed on in */
    fresh();
    uint32_t id;
    char l[LZ_CHAN_LINK_MAX], x[LZ_CHAN_LINK_MAX + 40];
    CHECK(lz_chan_new("Family", &id) == LZ_CHAN_OK && lz_chan_link(id, l, sizeof l) && lz_chan_by_id(id)->psk_len == 32, "a new channel gets a 32 byte key and a link");
    mt_channel_t was = *lz_chan_by_id(id);
    const char *frag = strchr(l, '#') + 1;
    bool all = true;
    for(int i = 0; i < 5; i++) {
        if(i == 0) snprintf(x, sizeof x, "%s", l);
        if(i == 1) snprintf(x, sizeof x, "%s", frag);
        if(i == 2) snprintf(x, sizeof x, "https://meshtastic.org/e/#%s?add=true", frag);
        if(i == 3) snprintf(x, sizeof x, "  %s==\r\n", l);
        if(i == 4) snprintf(x, sizeof x, "meshtastic.org/e/?add=true#%s", frag);
        fresh();
        all = all && lz_chan_add_link(x, &a) == LZ_CHAN_OK && a.id == id && !a.other_radio && !memcmp(lz_chan_at(0), &was, sizeof was);
    }
    CHECK(all, "our link gives the same channel, also as the bare part after #, padded or in the old iOS form");
    bool bad = true;
    for(int i = 1; i < (int)strlen(frag) - 1; i++) {                  /* cut off anywhere: never half a key */
        fresh();
        snprintf(x, sizeof x, "%.*s", i, frag);
        lz_chan_result_t r = lz_chan_add_link(x, &a);
        if(r == LZ_CHAN_OK) bad = bad && !memcmp(lz_chan_at(0), &was, sizeof was);
        else bad = bad && lz_chan_count() == 0;
    }
    CHECK(bad, "a link that was cut off never gives a wrong channel");
    fresh();
    static char big[1200];
    memset(big, 'A', sizeof big - 1);
    CHECK(lz_chan_add_link("", &a) == LZ_CHAN_BAD_LINK && lz_chan_add_link("https://example.com/", &a) == LZ_CHAN_BAD_LINK &&
          lz_chan_add_link("https://meshtastic.org/e/#", &a) == LZ_CHAN_BAD_LINK && lz_chan_add_link("hello there", &a) == LZ_CHAN_BAD_LINK &&
          lz_chan_add_link(big, &a) == LZ_CHAN_BAD_LINK && lz_chan_count() == 0, "what is no channel link is refused");

    char k[LZ_CHAN_KEY_TEXT];
    CHECK(lz_chan_join("Key16", "QEFCQ0RFRkdISUpLTE1OTw", &id) == LZ_CHAN_OK && opens(&MTC[1]) == 1 && lz_chan_key_text(id, k, sizeof k) &&
          !strcmp(k, "QEFCQ0RFRkdISUpLTE1OTw=="), "joined by name and key, the padding may be missing");
    CHECK(lz_chan_join("Key16", " QEFCQ0RFRkdISUpLTE1OTw== ", &id) == LZ_CHAN_THERE, "...and once more: already there");
    CHECK(lz_chan_join("Key16", "QEFCQ0RFRkdISUpLTE1O", &id) == LZ_CHAN_BAD_KEY && lz_chan_join("Key16", "", &id) == LZ_CHAN_BAD_KEY &&
          lz_chan_join("Key16", "QEFC!0RFRkdISUpLTE1OTw", &id) == LZ_CHAN_BAD_KEY, "a mistyped key is refused");
    CHECK(lz_chan_join("", "AQ==", &id) == LZ_CHAN_BAD_NAME && lz_chan_new("Twelve chars", &id) == LZ_CHAN_BAD_NAME && lz_chan_new("  ", &id) == LZ_CHAN_BAD_NAME,
          "names: 1 to 11 bytes");
    CHECK(lz_chan_join("LongFast", "AQ==", &id) == LZ_CHAN_PUBLIC && lz_chan_join("LongFast", "1PG7OiApB1nwvP+rz05pAQ==", &id) == LZ_CHAN_PUBLIC, "LongFast is never a private channel");
    CHECK(lz_chan_join("Open", "AQ==", &id) == LZ_CHAN_OK && lz_chan_is_open(lz_chan_by_id(id)) && lz_chan_join("Open2", "1PG7OiApB1nwvP+rz05pBA==", &id) == LZ_CHAN_OK &&
          lz_chan_is_open(lz_chan_by_id(id)) && !lz_chan_is_open(lz_chan_at(0)), "a well-known key is told from a private one");
    for(int i = 0; i < 9; i++) { snprintf(x, sizeof x, "More %d", i); lz_chan_new(x, NULL); }
    CHECK(lz_chan_count() == 7 && lz_chan_new("Eighth", NULL) == LZ_CHAN_FULL && lz_chan_add_link(MTC_LINK_OWN_MAIN, &a) == LZ_CHAN_FULL && lz_chan_count() == 7,
          "seven private channels, no more, and nothing by halves");
    mt_channel_t t[7];
    for(int i = 0; i < 7; i++) t[i] = *lz_chan_at(i);
    restart();
    bool kept = lz_chan_count() == 7;
    for(int i = 0; kept && i < 7; i++) kept = !memcmp(&t[i], lz_chan_at(i), sizeof t[i]);
    CHECK(kept, "a full table is there again after a restart, in the same order");
}

static void test_chats(void)
{
    uint32_t id, id2;
    fresh();
    lz_core_on_text(0x42, MT_BROADCAST, "on LongFast", 0, -5.0f);
    lz_svc_flush();
    static uint8_t was[32768], now[32768];
    int n0 = sim_read_file(DIR_ "/threads.idx", was, sizeof was);
    lz_chan_result_t r = lz_chan_join("Key16", "QEFCQ0RFRkdISUpLTE1OTw", &id);
    lz_thread_rt *t = lz_svc_chan_thread(id);
    CHECK(r == LZ_CHAN_OK && t && t->is_channel && t->node_num == 0 && !strcmp(t->name, "Key16"), "a private channel has a chat of its own");
    lz_svc_channel_thread()->unread = 0;
    int before = lz_svc_unread_count();
    sim_radio_hear(MTC[1].frame, MTC[1].len);
    CHECK(t->unread == 1 && strstr(t->last_text, "hi from Key16") && lz_svc_unread_count() == before + 1 && lz_svc_top_unread() == t &&
          !strstr(lz_svc_channel_thread()->last_text, "Key16"), "an official frame lands there: unread, newest, and not in LongFast");
    lz_svc_toggle_mute(t);
    CHECK(lz_svc_unread_count() == before && lz_svc_top_unread() != t, "it can be muted");
    lz_svc_open_thread(t);
    CHECK(goes_private(t, "from us") && t->unread == 0, "what is typed there goes out on that channel only");
    CHECK(lz_svc_heard_count(t) == 0 && (lz_core_on_echo(lz_svc_packet_id(), 5), true), "it counts who repeats it");
    lz_thread_rt *lf = lz_svc_channel_thread();
    lz_svc_open_thread(lf);
    CHECK(lz_svc_send_text(lf, "to all") && air("to all") == 0 && s_public, "LongFast still goes out on LongFast");

    lz_svc_flush();
    int n1 = sim_read_file(DIR_ "/threads.idx", now, sizeof now);
    CHECK(old_channels() == 0 && n1 > 0 && n0 > 0, "an older version finds nothing in its chat list that it would send on LongFast");
    restart();
    t = lz_svc_chan_thread(id);
    CHECK(t && !strcmp(t->name, "Key16") && !strcmp(t->last_text, "from us") && t->unread == 0, "the chat is there after a restart");
    lz_svc_open_thread(t);
    CHECK(last_status("from us") == LZ_MSG_NONE && goes_private(t, "again"), "with its messages, and it still goes out there only");
    /* a message for each of two channels with one hash */
    char key[LZ_CHAN_KEY_TEXT];
    mt_channel_t tw = vec(7);
    mt_channel_set(7, &tw); lz_chan_key_text(tw.id, key, sizeof key); mt_channel_set(7, NULL);
    CHECK(lz_chan_join(tw.name, key, &id2) == LZ_CHAN_OK, "a second channel with the same hash");
    sim_radio_hear(MTC[7].frame, MTC[7].len);
    CHECK(lz_svc_chan_thread(id2)->unread == 1 && !strstr(lz_svc_chan_thread(id)->last_text, "Twin"), "...gets its own messages");
    /* a full list: the chat of a channel stays */
    for(uint32_t i = 0; i < 60; i++) lz_core_on_text(0x5000 + i, lz_svc_identity()->num, "hi", 0, -5.0f);
    for(int i = 0; i < lz_svc_thread_count_all(); i++) lz_svc_thread_at(i)->unread = 0;
    for(uint32_t i = 0; i < 60; i++) lz_core_on_text(0x6000 + i, lz_svc_identity()->num, "hi", 0, -5.0f);
    CHECK(lz_svc_chan_thread(id) && lz_svc_chan_thread(id2), "a full chat list never drops a private channel");
    lz_svc_flush();
    CHECK(old_channels() == 0, "...nor does it get into the old list then");
}

/* Every way a message could end up on the public channel */
static void test_never_public(void)
{
    uint32_t id, id2;
    fresh();
    lz_chan_new("Secret", &id);
    lz_thread_rt *t = lz_svc_chan_thread(id);
    lz_svc_open_thread(t);
    CHECK(goes_private(t, "one"), "never public: first a message that works");
    /* 1. removed while its chat is open, by the console or on another screen */
    CHECK(lz_chan_leave(id) == LZ_CHAN_OK && !lz_svc_chan_thread(id), "never public: the channel is left");
    CHECK(fails_in(t, "typed after leaving"), "never public: typed in the chat that is still open: not sent, shown as failed");
    const lz_msg_rt *m;
    int n = lz_svc_tail(&m);
    CHECK(lz_svc_resend(n - 1) && air("typed after leaving") == -1 && last_status("typed after leaving") == LZ_MSG_FAILED, "never public: nor when it is sent again");
    /* 2. other channels and chats come, its place in memory is given to nobody while the chat is open */
    for(uint32_t i = 0; i < 100; i++) lz_core_on_text(0x7000 + i, lz_svc_identity()->num, "hi", 0, -5.0f);
    lz_chan_new("Other", &id2);
    CHECK(t->chan == id && fails_in(t, "typed much later"), "never public: nor after a hundred new chats and a new channel");
    lz_svc_chat_closed();
    /* 3. a packet that was made before, for a channel that is gone by the time it is sent */
    lz_mt_packet_t p;
    memset(&p, 0, sizeof p);
    p.to = MT_BROADCAST; p.from = 1; p.id = 77; p.portnum = 1; p.plen = 5; p.chan = id;
    memcpy(p.payload, "later", 5);
    sim_radio_last_air((uint8_t[256]){ 0 });
    CHECK(!lz_backend_send(&p) && air("later") == -1, "never public: a packet that waited while the channel was removed is refused");

    /* 4. the keys cannot be read at the start: chats are there, sending fails, nothing is replaced */
    fresh();
    lz_chan_new("Secret", &id);
    t = lz_svc_chan_thread(id);
    lz_svc_open_thread(t);
    lz_svc_send_text(t, "saved");
    lz_svc_flush();
    static uint8_t was[1024], now[1024];
    int n0 = sim_read_file(DIR_ "/mt_chan.cfg", was, sizeof was);
    cf_set("mt_chan.cfg", 0, 0);
    lz_svc_init(DIR_, false);
    t = lz_svc_chan_thread(id);
    CHECK(t && !lz_chan_known() && (lz_store_held() & LZ_FILE_CHANNELS), "never public: keys cannot be read, the chat is still in the list");
    lz_svc_open_thread(t);
    CHECK(last_status("saved") == LZ_MSG_NONE && fails_in(t, "without keys"), "never public: ...what is typed there is not sent, shown as failed");
    CHECK(lz_chan_new("Another", &id2) == LZ_CHAN_HELD && lz_chan_leave(id) == LZ_CHAN_HELD && lz_chan_add_link(MTC_LINK_ADD, NULL) == LZ_CHAN_HELD, "keys cannot be read: no adding, no leaving");
    lz_svc_flush();
    cf_clear();
    CHECK(sim_read_file(DIR_ "/mt_chan.cfg", now, sizeof now) == n0 && !memcmp(was, now, (size_t)n0) && old_channels() == 0, "...and the file is as it was");
    lz_svc_storage_retry();
    CHECK(lz_chan_known() && lz_chan_count() == 1 && last_status("without keys") == LZ_MSG_FAILED, "the card works again: the channel is back");
    sim_radio_last_air((uint8_t[256]){ 0 });
    n = lz_svc_tail(&m);
    CHECK(lz_svc_resend(n - 1) && air("without keys") > 0 && !s_public, "...and the failed message goes out, there and only there");

    /* 5. it failed, then a restart, then it is sent again; with and without the channel */
    cf_set("mt_chan.cfg", 0, 0);
    lz_svc_init(DIR_, false);
    t = lz_svc_chan_thread(id);
    lz_svc_open_thread(t);
    fails_in(t, "before the restart");
    lz_svc_flush();
    lz_svc_init(DIR_, false);
    t = lz_svc_chan_thread(id);
    lz_svc_open_thread(t);
    n = lz_svc_tail(&m);
    CHECK(last_status("before the restart") == LZ_MSG_FAILED && lz_svc_resend(n - 1) && air("before the restart") == -1, "never public: sent again after a restart, still no keys");
    cf_clear();
    restart();
    t = lz_svc_chan_thread(id);
    lz_svc_open_thread(t);
    n = lz_svc_tail(&m);
    CHECK(lz_svc_resend(n - 1) && air("before the restart") > 0 && !s_public, "...with the keys: on its channel");

    /* 6. the file with the keys is damaged or gone */
    for(int i = 0; i < 3; i++) {
        lz_svc_flush();
        FILE *f = i < 2 ? fopen(DIR_ "/mt_chan.cfg", "r+b") : NULL;
        if(f) { fseek(f, i ? 10 : 0, SEEK_SET); fputc('~', f); fclose(f); } else remove(DIR_ "/mt_chan.cfg");
        lz_svc_init(DIR_, false);
        t = lz_svc_chan_thread(id);
        if(t) lz_svc_open_thread(t);
        CHECK(t && lz_chan_count() == 0 && fails_in(t, "no keys here"), i < 2 ? "never public: the keys are damaged" : "never public: the keys are gone");
    }
    CHECK(lz_chan_new("Fresh", &id2) == LZ_CHAN_OK && sim_read_file(DIR_ "/mt_chan.cfg", now, sizeof now) > 0, "a new channel can be made then");
    CHECK(sim_read_file(DIR_ "/mt_chan.cfg.bad", now, sizeof now) != 0, "...and the damaged file is kept");
    CHECK(fails_in(t, "still not"), "never public: ...the old chat does not use the new channel");
    CHECK(lz_chan_leave(id) == LZ_CHAN_OK && !lz_svc_chan_thread(id) && lz_svc_chan_thread(id2), "a chat without a key can be removed");
    restart();
    CHECK(!lz_svc_chan_thread(id) && lz_svc_chan_thread(id2), "...and stays away");

    /* 7. an unknown chat that looks like a channel */
    fresh();
    lz_thread_rt odd = *lz_svc_channel_thread();
    snprintf(odd.addr, sizeof odd.addr, "ch00000001");
    CHECK(fails_in(&odd, "who am I") || air("who am I") == -1, "never public: only the LongFast chat itself sends on LongFast");
    /* 8. no card at all */
    lz_svc_init(NULL, false);
    CHECK(lz_chan_new("Nocard", &id) == LZ_CHAN_CARD && lz_chan_count() == 0, "without a card no channel is made: it would be gone after a restart");
}

static void test_card(void)
{
    /* the power fails, or the card does, at every single step of joining and leaving */
    uint32_t a, b;
    bool join = true, leave = true, old = true, sent = true;
    int k, steps = 0;
    for(int what = 0; what < 2; what++) {
        for(k = 1; k < 200; k++) {
            fresh();
            lz_chan_new("First", &a);
            mt_channel_t first = *lz_chan_by_id(a);
            lz_svc_flush();
            cf_plan(what ? CF_WRITE : CF_PULL, k);
            lz_chan_result_t r = lz_chan_new("Second", &b);
            if(!cf_plan_hit()) break;
            if(what) cf_clear(); else cf_insert();
            lz_svc_init(DIR_, false);
            const mt_channel_t *c = lz_chan_by_id(a);
            join = join && c && !memcmp(c, &first, sizeof first) && lz_svc_chan_thread(a);
            if(r == LZ_CHAN_OK) join = join && lz_chan_by_id(b) && lz_svc_chan_thread(b);
            old = old && !old_channels();
        }
        steps += k;
        for(k = 1; k < 200; k++) {
            fresh();
            lz_chan_new("First", &a);
            lz_chan_new("Second", &b);
            lz_svc_open_thread(lz_svc_chan_thread(a));
            lz_svc_send_text(lz_svc_chan_thread(a), "kept");
            lz_svc_flush();
            cf_plan(what ? CF_WRITE : CF_PULL, k);
            lz_chan_result_t r = lz_chan_leave(b);
            if(!cf_plan_hit()) break;
            if(what) cf_clear(); else cf_insert();
            lz_svc_init(DIR_, false);
            leave = leave && lz_chan_by_id(a) && lz_svc_chan_thread(a) && (r != LZ_CHAN_OK || !lz_chan_by_id(b));
            if(lz_svc_chan_thread(b)) {           /* it is still listed: it works, or it fails */
                lz_svc_open_thread(lz_svc_chan_thread(b));
                sim_radio_last_air((uint8_t[256]){ 0 });
                lz_svc_send_text(lz_svc_chan_thread(b), "half left");
                int s = air("half left");
                sent = sent && !s_public && (s == -1 || s > 0);
            }
            old = old && !old_channels();
        }
        steps += k;
    }
    /* the phone app changes the whole table: one edited, one removed, one new */
    bool whole = true, live = true, kept = true;
    int put_steps = 0, news = 0, olds = 0;
    for(int what = 0; what < 2; what++) {
        for(k = 1; k < 200; k++) {
            mt_channel_t want[MT_CHANNELS], was[MT_CHANNELS];
            fresh();
            memset(want, 0, sizeof want);
            memset(was, 0, sizeof was);
            lz_chan_new("First", &a);
            lz_chan_new("Second", &b);
            lz_svc_open_thread(lz_svc_chan_thread(a));
            lz_svc_send_text(lz_svc_chan_thread(a), "kept");
            lz_svc_flush();
            for(int i = 1; i <= 2; i++) was[i] = *mt_channel_get(i);
            lz_chan_make(&want[1], "Edited", 6, was[1].psk, 32);
            lz_chan_make(&want[3], "Third", 5, was[2].psk, 32);
            cf_plan(what ? CF_WRITE : CF_PULL, k);
            lz_chan_result_t r = lz_chan_put(want);
            bool hit = cf_plan_hit();
            const mt_channel_t *is = r == LZ_CHAN_OK ? want : was;
            for(int i = 1; i < 4; i++) live = live && (mt_channel_get(i) ? !memcmp(mt_channel_get(i), &is[i], sizeof is[i]) : !is[i].id);
            for(int i = 1; i < 4; i++) if(is[i].id) live = live && lz_svc_chan_thread(is[i].id);
            if(what) cf_clear(); else cf_insert();
            lz_svc_init(DIR_, false);
            bool all_new = lz_chan_count() == 2 && lz_chan_by_id(want[1].id) && lz_chan_by_id(want[3].id);
            bool all_old = lz_chan_count() == 2 && lz_chan_by_id(a) && lz_chan_by_id(b);
            whole = whole && (r == LZ_CHAN_OK ? all_new : all_new || all_old);
            news += all_new; olds += all_old;
            kept = kept && lz_svc_chan_thread(a) && !strcmp(lz_svc_chan_thread(a)->last_text, "kept");
            old = old && !old_channels();
            if(!hit) { live = live && r == LZ_CHAN_OK && !lz_svc_chan_thread(b); break; }
        }
        put_steps += k;
    }
    CHECK(put_steps > 20 && news > 2 && olds > 2 && whole, "card fails at any step of a change from the phone app: all of it is there afterwards, or none");
    CHECK(live, "...and until the restart, too");
    CHECK(kept, "...and the chat of the one that was edited is still there to read");
    cf_clear();
    printf("      %d steps tried\n", steps);
    CHECK(steps > 40 && join, "card fails at any step of joining: the other channel keeps its key");
    CHECK(leave, "card fails at any step of leaving: the other channel stays");
    CHECK(sent, "...and what is typed in the one half left is never public");
    CHECK(old, "...and at no step an older version finds a chat to send on LongFast");
    bool cut = true;
    for(int c = 1; c < 8; c++) {                  /* power fails inside the save */
        fresh();
        lz_chan_new("First", &a);
        mt_channel_t first = *lz_chan_by_id(a);
        lz_store_test_cut = c;
        lz_chan_new("Second", &b);
        lz_store_test_cut = 0;
        lz_svc_init(DIR_, false);
        cut = cut && lz_chan_by_id(a) && !memcmp(lz_chan_by_id(a), &first, sizeof first);
    }
    CHECK(cut, "power fails while the keys are saved: the old ones are all there");
    /* the list of these chats cannot be read */
    fresh();
    lz_chan_new("First", &a);
    lz_svc_open_thread(lz_svc_chan_thread(a));
    lz_svc_send_text(lz_svc_chan_thread(a), "hello");
    lz_svc_flush();
    cf_set("mt_chats.idx", 0, 0);
    lz_svc_init(DIR_, false);
    lz_thread_rt *t = lz_svc_chan_thread(a);
    CHECK((lz_store_held() & LZ_FILE_CHATS) && t && lz_chan_leave(a) == LZ_CHAN_CARD && lz_svc_chan_thread(a) && lz_chan_by_id(a), "chat list not readable: the channel is there and cannot be left now");
    lz_svc_open_thread(t);
    CHECK(goes_private(t, "works"), "...and it works");
    cf_clear();
    lz_svc_storage_retry();
    CHECK(!lz_store_held() && lz_svc_chan_thread(a) == t && !strcmp(t->last_text, "works"), "...the list is brought together when the card works");
    lz_svc_flush();
    CHECK(lz_chan_leave(a) == LZ_CHAN_OK && lz_chan_count() == 0, "left");
    static uint8_t f[1024];
    int n = sim_read_file(DIR_ "/mt_chan.cfg", f, sizeof f);
    CHECK(n > 0 && n < 16, "the key is gone from the file");
    int count = lz_svc_thread_count_all();
    restart();
    CHECK(lz_svc_thread_count_all() == count && !lz_svc_chan_thread(a), "and the chat from the list");
}

/* ---- the phone app ---- */
static void test_app(void)
{
    uint32_t a, b, got;
    uint8_t o[MT_API_FRAME_MAX];
    mt_api_self_t self;
    mt_api_sync_t s;
    memset(&self, 0, sizeof self);
    self.long_name = "x"; self.short_name = "y"; self.num = 5; self.batt = -1;
    #define SYNC() do { mt_api_sync_start(&s, MT_API_NONCE_CONFIG); while(mt_api_sync_next(&s, 1, &self, NULL, 0, o, sizeof o) > 0) {} } while(0)
    fresh();
    SYNC();
    mt_api_channels_changed();
    CHECK(mt_api_channel(0, &got) && got == 0 && !mt_api_channel(1, &got) && !mt_api_channel(8, &got) && !mt_api_channel(255, &got), "app: only LongFast at first");
    lz_chan_join("Key32", "AwoRGB8mLTQ7QklQV15lbHN6gYiPlp2kq7K5wMfO1dw=", &a);
    CHECK(mt_api_channels_changed() && !mt_api_channels_changed(), "app: is told that channels changed");
    CHECK(!mt_api_channel(1, &got), "app: cannot use one it was not told about");
    bool key = false, name = false;
    mt_api_sync_start(&s, MT_API_NONCE_CONFIG);
    for(int n; (n = mt_api_sync_next(&s, 1, &self, NULL, 0, o, sizeof o)) > 0;)
        for(int i = 0; i + 5 <= n; i++) { key |= i + 32 <= n && !memcmp(o + i, MTC[2].psk, 32); name |= !memcmp(o + i, "Key32", 5); }
    CHECK(name && key, "app: gets the name and the key, to share the channel");
    CHECK(mt_api_channel(1, &got) && got == a, "app: number 1 is that channel");
    lz_chan_new("Second", &b);
    SYNC();
    CHECK(mt_api_channel(2, &got) && got == b, "app: number 2 is the next");
    lz_chan_leave(a);
    CHECK(!mt_api_channel(1, &got) && mt_api_channel(2, &got) && got == b, "app: the others keep their numbers when one is left");
    lz_chan_new("Third", &a);
    CHECK(!mt_api_channel(1, &got), "app: a number that means another channel now is refused until it has read them again");
    SYNC();
    CHECK(mt_api_channel(1, &got) && got == a, "app: ...then it can be used");
}

/* What our code makes, for sim/gen_mt_channel_vectors.py to read with the official package */
int mt_channels_dump(const char *path)
{
    FILE *f = fopen(path, "w");
    if(!f) return 1;
    fresh();
    for(int i = 0; i < N_VEC; i++) {
        uint8_t b[256];
        mt_channel_t c = vec(i);
        if(i) mt_channel_set(1, &c);
        int n = mt_build_text_at(i ? 1 : 0, b, sizeof b, 0x433E1D20u, MT_BROADCAST, lz_svc_packet_id(), 3, false, "from us");
        fprintf(f, "frame %d ", i);
        for(int k = 0; k < n; k++) fprintf(f, "%02x", b[k]);
        fprintf(f, "\n");
        char l[LZ_CHAN_LINK_MAX];
        if(i && lz_chan_link(c.id, l, sizeof l)) fprintf(f, "link %d %s\n", i, l);
    }
    none();
    fclose(f);
    return 0;
}

int mt_channels_selftest(void)
{
    s_fails = 0;
    test_codec();
    test_links();
    test_chats();
    test_never_public();
    test_card();
    test_app();
    fresh();
    sim_reset_dir(DIR_);
    lz_svc_init(NULL, false);
    sim_set_auto_traffic(true);
    return s_fails;
}

/* ---- the screens and the console, by key ---- */

#include "../src/ui/ui.h"
#include "../src/ui/ui_debug.h"
#include "../src/services/debug_mirror.h"
#include "../src/services/debug_trace.h"

static char s_seen[60000];                 /* every line of the trace and the console, and each screen dump */
static size_t s_seen_n;
static void see(const char *line)
{
    int n = snprintf(s_seen + s_seen_n, sizeof s_seen - s_seen_n, "%s\n", line);
    if(n > 0 && s_seen_n + (size_t)n < sizeof s_seen) s_seen_n += (size_t)n;
}
static void see_text(void *ctx, int x, int y, int w, int h, const char *t) { (void)ctx; (void)x; (void)y; (void)w; (void)h; see(t); }
static void look(void)
{
    static char b[2048];
    b[lz_mirror_ui_state(b, sizeof b - 1)] = 0;
    see(b);
    lz_dbg_walk_texts(see_text, NULL);
    lz_dbg_describe_point(160, 95, b, sizeof b);
    see(b);
}
static bool saw(const char *t) { return strstr(s_seen, t) != NULL; }
static void forget(void) { s_seen_n = 0; s_seen[0] = 0; }
static void type(const char *t) { for(; *t; t++) lz_ui_key(LZ_K_CHAR, *t); look(); }
static void enter(int focus) { S.focus = focus; lz_ui_key(LZ_K_ENTER, 0); look(); }
static void tab(void)
{
    S.nav_depth = 0; S.view = LZ_V_HOME; S.mt_tab = 1; S.convo = NULL;
    lz_go(LZ_V_MESHTASTIC);
}
static bool console(const char *cmd, const char *want)
{
    char b[600];
    forget();
    snprintf(b, sizeof b, "%s", cmd);
    lz_chan_command(b, see);
    return saw(want);
}
/* any 12 characters in a row of a key or link count as shown */
static bool leaked(const char *secret)
{
    size_t n = strlen(secret);
    for(size_t i = 0; i + 12 <= n; i++) {
        char part[13];
        memcpy(part, secret + i, 12); part[12] = 0;
        if(saw(part)) { printf("      seen: %s\n", part); return true; }
    }
    return false;
}

int mt_channels_ui_test(void)
{
    s_fails = 0;
    lz_note_activity();
    S.net_mt = true;
    lz_apply_networks();                               /* the parts before this one can leave the radio off */
    sim_radio_last_air((uint8_t[256]){ 0 });
    sim_set_auto_traffic(false);
    for(const mt_channel_t *c; (c = lz_chan_at(0)) != NULL; ) if(lz_chan_leave(c->id) != LZ_CHAN_OK) break;
    lz_dbg_set_tap(see);
    forget();
    char key[LZ_CHAN_KEY_TEXT], link[LZ_CHAN_LINK_MAX];

    /* a new one */
    tab();
    enter(1);
    CHECK(S.view == LZ_V_CHANNEL_ADD && lz_nav_count() == 3, "screen: the row after LongFast adds a channel");
    enter(0);
    CHECK(lz_channel_typing() && lz_dbg_typing(), "screen: typing a name");
    type("Hike \"?\" 12345");
    enter(0);
    const mt_channel_t *c = lz_chan_at(0);
    CHECK(lz_chan_count() == 1 && c && !strcmp(c->name, "Hike \"?\" 12") && c->psk_len == 32 && S.view == LZ_V_CHANNEL, "screen: it is made, with 11 characters at most, and its page opens");
    uint32_t id = c ? c->id : 0;
    CHECK(lz_chan_key_text(id, key, sizeof key) && lz_chan_link(id, link, sizeof link), "its key and link can be had");
    enter(1); enter(0);                                /* the QR code */
    enter(2);
    CHECK(saw("(hidden)"), "screen: the dump leaves the key out");
    lz_ui_key(LZ_K_BACK, 0);
    CHECK(S.view == LZ_V_CHANNEL && lz_nav_count() == 4, "screen: Back hides the key and stays on the page");
    enter(0);
    CHECK(S.view == LZ_V_CONVO && S.convo && S.convo->chan == id, "screen: its chat opens");
    type("hello hikers");
    lz_ui_key(LZ_K_ENTER, 0);
    CHECK(air("hello hikers") > 0 && !s_public, "screen: what is typed there goes out on that channel only");
    S.net_mt = false; lz_apply_networks();
    type("radio off"); lz_ui_key(LZ_K_ENTER, 0);
    CHECK(air("radio off") == -1 && last_status("radio off") == LZ_MSG_FAILED, "screen: with the radio off it is not sent and shown as failed");
    S.net_mt = true; lz_apply_networks();

    /* leaving: a question first */
    lz_ui_key(LZ_K_BACK, 0);
    enter(3);
    CHECK(lz_nav_count() == 2 && S.focus == 0, "screen: a question first, on the safe answer");
    enter(0);
    CHECK(lz_chan_by_id(id) != NULL, "screen: Stay changes nothing");
    enter(3); enter(1);
    CHECK(!lz_chan_by_id(id) && S.view == LZ_V_MESHTASTIC && !S.convo && !lz_svc_chan_thread(id), "screen: left, chat and channel are gone, the list is back");

    /* join with name and key */
    enter(1); enter(1);
    type("Ridge"); enter(0);
    type("nonsense key"); enter(0);
    CHECK(lz_chan_count() == 0 && saw(lz_chan_result_text(LZ_CHAN_BAD_KEY)) && lz_channel_typing(), "screen: a wrong key is refused, what was typed stays");
    for(int i = 0; i < 12; i++) lz_ui_key(LZ_K_DEL, 0);
    type(key); enter(0);
    char again[LZ_CHAN_KEY_TEXT];
    CHECK(lz_chan_count() == 1 && lz_chan_key_text(lz_chan_at(0)->id, again, sizeof again) && !strcmp(again, key) && S.view == LZ_V_CHANNEL, "screen: joined by name and key");
    lz_ui_key(LZ_K_BACK, 0);
    CHECK(S.view == LZ_V_MESHTASTIC, "screen: Back from there leads to the list");

    /* join with a link */
    enter(2); enter(2);
    type(link); enter(0);
    CHECK(lz_chan_by_id(id) != NULL && S.view == LZ_V_CHANNEL, "screen: joined by link");
    lz_open_convo(lz_svc_chan_thread(id));
    CHECK(lz_chan_leave(id) == LZ_CHAN_OK, "removed by the console while its chat is open");
    lz_rebuild();
    type("nobody left");
    sim_radio_last_air((uint8_t[256]){ 0 });
    lz_ui_key(LZ_K_ENTER, 0);
    CHECK(air("nobody left") == -1, "screen: nothing typed there is sent any more");
    CHECK(!leaked(key) && !leaked(strchr(link, '#') + 1), "no key and no link in the trace, the screen dump or the mirror's state");
    CHECK(s_seen_n < sizeof s_seen - 200, "(the test saw all of it)");

    /* console */
    char cmd[300];
    snprintf(cmd, sizeof cmd, "channel add %s", link);
    CHECK(console(cmd, "[ok] 1 channel added") && !leaked(strchr(link, '#') + 1), "console: added by link");
    CHECK(console("channel", "Hike") && saw("Ridge") && saw("LongFast") && !leaked(key), "console: the list");
    CHECK(console(cmd, "[err] You already have"), "console: the same link again");
    CHECK(console("channel add", "[err]") && console("channel add x", "[err]") && console("channel remove 0", "the public channel stays") &&
          console("channel remove", "[err]") && console("channel remove 7", "[err]") && console("channel remove 1x", "[err]") &&
          console("", "usage") && console("channel nonsense", "usage") && lz_chan_count() == 2, "console: wrong input changes nothing");
    CHECK(console("channel remove 1", "[ok]") && console("channel remove 2", "[ok]") && lz_chan_count() == 0, "console: removed");
    CHECK(lz_chan_secret_at("mt channel add https") == 14 && lz_chan_secret_at("  mt  channel  add x") == 18 && lz_chan_secret_at("mt channel add") == -1 &&
          lz_chan_secret_at("mt channel remove 1") == -1 && lz_chan_secret_at("send mt channel add x") == -1, "console: where a typed line holds a link");

    lz_dbg_set_tap(NULL);
    S.nav_depth = 0; S.view = LZ_V_HOME; S.mt_tab = 0; S.convo = NULL; S.draft[0] = 0;
    lz_svc_chat_closed();
    lz_rebuild();
    sim_set_auto_traffic(true);
    printf("%s\n", s_fails ? "CHANNEL SCREENS: FAILED" : "CHANNEL SCREENS: all passed");
    return s_fails;
}
