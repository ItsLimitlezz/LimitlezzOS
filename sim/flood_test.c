/**
 * Flood tests (part of `--selftest`, alone with `--floodtest`): somebody in range makes up
 * devices and sends as fast as the radio can. What the user has must survive it: the people
 * they know with their keys, their chats, and room for a message from somebody real.
 */
#include "services/mesh.h"
#include "services/timekeep.h"
#include "sim_fs.h"
#include <stdio.h>
#include <string.h>

#define DIR "lzdata_flood"
#define T0  1790000000u

extern uint64_t sim_clock_us;

static int g_fails;
static void check(bool ok, const char *what)
{
    printf("%s: flood: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) g_fails++;
}

/* both clocks: that of the timers and the one messages are stamped with */
static void pass(uint32_t s) { sim_clock_us += s * 1000000ull; lz_tk_test_skip_ms += s * 1000LL; }

static uint32_t me(void) { return lz_svc_identity()->num; }
static void hear(uint32_t num, const char *name)
{
    char id[16];
    snprintf(id, sizeof id, "!%08x", (unsigned)num);
    lz_core_on_nodeinfo(num, id, name, "REAL", 0, "T-Deck", 5);
}
static void hear_key(uint32_t num, const char *name)
{
    uint8_t key[32];
    memset(key, (int)(num & 0xFF) | 1, sizeof key);
    hear(num, name);
    lz_core_on_pubkey(num, key);
}
static bool knows(uint32_t num) { uint8_t k[32]; return lz_svc_node_pubkey(num, k); }
static lz_thread_rt *chat(uint32_t num)
{
    for(int i = 0; i < lz_svc_thread_count_all(); i++) {
        lz_thread_rt *t = lz_svc_thread_at(i);
        if(t && !t->is_channel && t->node_num == num) return t;
    }
    return NULL;
}
static void dm(uint32_t from, const char *text) { lz_core_on_text(from, me(), text, 1, 5); }

static void fresh(void)
{
    sim_reset_dir(DIR);
    lz_svc_init(DIR, false);
    lz_svc_set_time(T0);
}

enum { FRIEND = 0x0A000001, PEN = 0x0A000002, QUIET = 0x0B000000, FAKE = 0x66000000, NEW = 0x0C000001 };

/* ---- made-up devices ---- */
static void nodes(void)
{
    fresh();
    hear_key(FRIEND, "Friend");
    lz_svc_add_contact(lz_svc_node_by_num(FRIEND));
    hear_key(PEN, "Pen pal");                                   /* not saved as a contact, but there is a chat */
    dm(PEN, "see you at six");
    for(int i = 0; i < 60; i++) hear_key(QUIET + i, "Neighbour");
    pass(1200);
    for(int i = 0; i < 60; i++) hear_key(QUIET + i, "Neighbour");     /* they are really there: heard again later */
    pass(600);
    for(int i = 0; i < 1000; i++) { hear_key(FAKE + i, "Fake"); pass(1); }
    check(knows(FRIEND), "1000 made-up devices: a contact stays, with the key");
    check(knows(PEN), "1000 made-up devices: whoever we chat with stays, with the key");
    int left = 0;
    for(int i = 0; i < 60; i++) left += knows(QUIET + i);
    printf("      %d of 60 neighbours left\n", left);
    check(left == 60, "1000 made-up devices: the neighbours we know stay");
    hear_key(NEW, "Newcomer");
    check(knows(NEW), "...and a real newcomer still gets in");
    const lz_node_rt *n;
    check(lz_svc_nodes(&n) <= LZ_MAX_NODES, "...in a list that is no longer than before");
}

/* a busy mesh, no attack: the list is full of devices heard once, and new ones keep coming */
static void busy(void)
{
    fresh();
    for(int i = 0; i < 400; i++) { hear_key(QUIET + i, "Passer-by"); pass(30); }
    check(knows(QUIET + 399) && knows(QUIET + 380), "no attack, busy mesh: the newest devices are in the list");
    for(int i = 0; i < 300; i++) { hear_key(QUIET + 1000 + i, "Regular"); pass(30); }
    for(int i = 0; i < 300; i++) if(i >= 260) { hear_key(QUIET + 1000 + i, "Regular"); }
    pass(900);
    for(int i = 260; i < 300; i++) hear_key(QUIET + 1000 + i, "Regular");
    for(int i = 0; i < 100; i++) { hear_key(QUIET + 2000 + i, "Passer-by"); pass(30); }
    int left = 0;
    for(int i = 260; i < 300; i++) left += knows(QUIET + 1000 + i);
    check(left == 40, "no attack, busy mesh: those heard again stay, those heard once go first");
}

/* ---- made-up people who write to us ---- */
static void chats(void)
{
    fresh();
    hear_key(FRIEND, "Friend");
    lz_svc_add_contact(lz_svc_node_by_num(FRIEND));
    dm(FRIEND, "hello");
    lz_svc_open_thread(chat(FRIEND)); lz_svc_chat_closed();                     /* read */
    hear_key(PEN, "Pen pal");
    dm(PEN, "are you there?");
    lz_svc_open_thread(chat(PEN)); lz_svc_send_text(chat(PEN), "yes"); lz_svc_chat_closed();
    pass(60);
    for(int i = 0; i < 200; i++) { dm(FAKE + i, "win a prize"); pass(1); }
    check(chat(FRIEND) != NULL, "200 made-up people write: the chat with a contact stays in the list");
    check(chat(PEN) != NULL, "200 made-up people write: a chat we answered in stays in the list");
    hear_key(NEW, "Newcomer");
    dm(NEW, "I need help");
    lz_thread_rt *t = chat(NEW);
    check(t && t->unread == 1 && !strcmp(t->last_text, "I need help"), "...and a message from somebody new arrives");
    hear_key(QUIET, "Old friend");
    lz_svc_add_contact(lz_svc_node_by_num(QUIET));
    dm(QUIET, "me too");
    check(chat(QUIET) && chat(QUIET)->unread == 1, "...and one from a contact without a chat yet");

    /* after a restart it is still known whom we answered */
    lz_svc_flush();
    lz_svc_init(DIR, false);
    for(int i = 0; i < 200; i++) { dm(FAKE + 1000 + i, "win a prize"); pass(1); }
    check(chat(FRIEND) && chat(PEN), "the same after a restart: both chats stay");
    lz_svc_open_thread(chat(PEN));
    const lz_msg_rt *m;
    int n = lz_svc_tail(&m);
    check(n == 2 && !strcmp(m[0].text, "are you there?") && !strcmp(m[1].text, "yes"), "...with their messages");
    lz_svc_chat_closed();
}

/* no attack: many people write, none is a contact and we answer nobody */
static void popular(void)
{
    fresh();
    for(int i = 0; i < 40; i++) { hear_key(QUIET + i, "Person"); dm(QUIET + i, "hi"); pass(5); }
    int n = 0;
    for(int i = 0; i < 40; i++) n += chat(QUIET + i) != NULL;
    check(n == 40, "no attack, 40 people write: all chats are there");
}

int flood_selftest(void)
{
    uint64_t was = sim_clock_us;
    int64_t skip = lz_tk_test_skip_ms;
    g_fails = 0;
    sim_clock_us = was ? was : 1000000;
    nodes(); busy(); chats(); popular();
    lz_svc_init(NULL, false);
    sim_clock_us = was;
    lz_tk_test_skip_ms = skip;
    printf(g_fails ? "FLOOD SELFTEST: %d FAILURE(S)\n" : "FLOOD SELFTEST: all passed\n", g_fails);
    return g_fails;
}
