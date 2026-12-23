/* Does anything ever reach the radio that was not meant for it?
 *
 * The radio driver of the firmware, with the real RadioLib, on a simulated board: other
 * tasks send pixels and write the card on the same bus while packets come in and go out.
 *     tests/radio_bus/run.sh [source tree] [scenario]
 * runs every scenario in a process of its own, also against an older source tree. */
#include "board.h"
#include <sys/wait.h>
#include <unistd.h>
#include "services/mesh.h"
#include "services/mtproto.h"
#include "services/mcproto.h"
#include "mtpki.h"

/* ---- the firmware around the driver ---- */
static uint32_t mt_texts, mc_texts;
extern "C" {
const lz_identity_t *lz_svc_identity(void)
{
    static const lz_identity_t us = { 0x11223344, "!11223344", "Test", "TST" };
    return &us;
}
void lz_core_on_text(uint32_t, uint32_t, const char *, int, float) { mt_texts++; }
void lz_core_on_mc_channel_text(const char *, const char *, float) { mc_texts++; }
void lz_backend_rf_wake(bool on);
extern int rf_wake_missing;
int  lz_backend_tdm_info(char *buf, int n);
}
void lz_mtpki_init(void) {}
bool lz_mtpki_ready(void) { return false; }
const uint8_t *lz_mtpki_pubkey(void) { static uint8_t k[32]; return k; }
int  lz_mtpki_encrypt(const uint8_t *, uint32_t, uint32_t, const uint8_t *, int, uint8_t *, int) { return -1; }
int  lz_mtpki_decrypt(const uint8_t *, uint32_t, uint32_t, const uint8_t *, int, uint8_t *, int) { return -1; }

/* ---- the others on the bus ---- */
static uint8_t px[7680];                        /* a dark screen: mostly zeros */
static const int BLOCKS = 20;                   /* of 16 columns: a whole frame */

static void sender_task(void *)                 /* the display's own task: LZ_DISP_TASK 1 */
{
    for(ns_t frame = board_now();; frame += MS(33)) {
        for(int b = 0; b < BLOCKS; b++) {
            board_sleep_until(frame + b * US(784));
            board_bus_take();
            board_send(px, sizeof px, 80000000);
            board_sleep_until(board_sent_at());
            board_bus_give();
        }
    }
}
static void card_task(void *)                   /* an installer on the other core */
{
    pinMode(PIN_CARD, OUTPUT); digitalWrite(PIN_CARD, HIGH);
    for(;;) {
        board_bus_take();
        digitalWrite(PIN_CARD, LOW);
        for(int k = 0; k < 8; k++) {
            board_send(px + 64 * k, 64, 25000000);
            while(board_now() < board_sent_at()) delayMicroseconds(1);
        }
        digitalWrite(PIN_CARD, HIGH);
        board_bus_give();
        board_sleep_until(board_now() + US(400));
    }
}
/* `disp send old`: the loop task sends the frame itself, and goes on while the last piece is under way */
static bool under_way;
static void old_release(void)
{
    if(!under_way) return;
    board_sleep_until(board_sent_at());
    board_bus_give();
    under_way = false;
}
static void old_frame(void)
{
    board_bus_take();
    under_way = true;
    for(int b = 0; b < BLOCKS; b++) {
        if(b) board_sleep_until(board_sent_at());
        board_send(px, sizeof px, 80000000);
        board_work(US(300));
    }
}

/* ---- scenarios ---- */
enum { DISPLAY = 1, CARD = 2, OLD = 4, MESHCORE = 8, MESHTASTIC = 16, HANG = 32, ABSENT = 64, WAKE = 128,
       BOTH = MESHCORE | MESHTASTIC };
static struct { const char *name; int what, seconds; } SCENE[] = {
    { "nobody else on the bus",             MESHTASTIC,                        40 },
    { "scrolling, display has a task",      MESHTASTIC | DISPLAY,              40 },
    { "scrolling, 'disp send old'",         MESHTASTIC | OLD,                  40 },
    { "another task writes the card",       MESHTASTIC | CARD,                 40 },
    { "all of it",                          MESHTASTIC | DISPLAY | CARD,       40 },
    { "both networks",                      BOTH,                              60 },
    { "both networks, 'disp send old'",     BOTH | OLD,                        60 },
    { "both networks, all of it",           BOTH | DISPLAY | CARD,             60 },
    { "MeshCore, all of it",                MESHCORE | DISPLAY | CARD,         40 },
    { "the radio hangs",                    MESHTASTIC | DISPLAY | CARD | HANG, 30 },
    { "the radio hangs, both networks",     BOTH | DISPLAY | CARD | HANG,      30 },
    { "no radio on the board",              MESHTASTIC | DISPLAY | CARD | ABSENT, 20 },
    { "'rf wake on', scrolling",            MESHTASTIC | DISPLAY | WAKE,       40 },
};
static int what, seconds;
static ns_t worst_loop;
static uint32_t mt_sent, mc_sent;               /* what the others sent */

static void traffic(void)
{
    uint8_t f[256];
    char text[64];
    ns_t t = MS(1500);
    for(int i = 0; t < MS(1000.0 * seconds - 3000); i++) {
        bool mc = !(what & MESHTASTIC) || (what & MESHCORE && i % 3);
        radio_packet_t p = { t, 906.875f, 11, 250, 16, "" };
        int n;
        if(mc) {
            snprintf(text, sizeof text, "MeshCore packet number %d", i);
            n = mc_group_encode(f, sizeof f, MC_PUBLIC_SECRET, 1700000000 + i, "Peer", text);
            p = { t, 910.525f, 7, 62.5f, 32, "" };
            mc_sent++;
        } else {
            snprintf(text, sizeof text, "Meshtastic packet number %d", i);
            n = mt_build_text(f, sizeof f, 0xAABBCC00 + i % 7, 0xFFFFFFFF, 0x1000 + i, 3, false, text);
            mt_sent++;
        }
        p.data.assign((char *)f, n);
        board_radio.air.push_back(p);
        t += radio_airtime(p) + MS(1500 + rand() % 1000);     /* room for us to relay it */
    }
}

static void loop_task(void *)
{
    lz_backend_set_networks(what & MESHTASTIC, what & MESHCORE);
    if(what & ABSENT) board_radio_absent();
    if(what & DISPLAY) xTaskCreatePinnedToCore(sender_task, "lz_disp", 2048, NULL, 9, NULL, 1);
    if(what & CARD)    xTaskCreatePinnedToCore(card_task, "card", 4096, NULL, 1, NULL, 0);
    pinMode(PIN_RADIO, OUTPUT); digitalWrite(PIN_RADIO, HIGH);
    memset(&board_faults, 0, sizeof board_faults);            /* that is setup()'s, before the bus runs */
    lz_backend_init();
    if(what & WAKE) lz_backend_rf_wake(true);
    bool hung = false;
    while(board_now() < MS(1000.0 * seconds)) {
        ns_t t0 = board_now();
        if(what & HANG && !hung && t0 > MS(8000)) { board_radio_hang(); hung = true; }
        old_release();
        lz_backend_loop();
        if(what & OLD) { old_frame(); old_release(); old_frame(); board_work(US(200)); }
        old_release();
        worst_loop = std::max(worst_loop, board_now() - t0);
        delay(5);
    }
}

static int scene(int i)
{
    srand(4711);
    for(size_t k = 0; k < sizeof px; k++) px[k] = rand() % 5 ? 0 : rand();
    what = SCENE[i].what; seconds = SCENE[i].seconds;
    traffic();
    board_run(loop_task);

    board_faults_t &f = board_faults;
    bool ok = !f.early && !f.foreign && !f.fights && !f.clashes && !f.ended && !f.low;
    printf("%-34s early %u  foreign %u  both on MISO %u  clashes %u  bus ended %u  low without the bus %.1f ms\n",
           SCENE[i].name, f.early, f.foreign, f.fights, f.clashes, f.ended, f.low / 1e6);
    printf("%-34s heard Meshtastic %u of %u, MeshCore %u of %u; sent %zu; hangs %u, resets %u; slowest loop %.1f ms\n", "",
           mt_texts, mt_sent, mc_texts, mc_sent, board_radio.sent.size(), board_radio.hangs, board_radio.resets, worst_loop / 1e6);
    if(!(what & (HANG | ABSENT))) {
        ok &= !board_radio.hangs;
        if(what & MESHTASTIC && !(what & MESHCORE)) ok &= mt_texts == mt_sent && board_radio.sent.size() >= mt_sent;
        if(what == (MESHCORE | DISPLAY | CARD)) ok &= mc_texts + 1 >= mc_sent;     /* one can meet our own advert */
    }
    if(what & WAKE && !rf_wake_missing) {
        char b[600];
        lz_backend_tdm_info(b, sizeof b);
        unsigned n = 0, m = 0;
        const char *p = strstr(b, "refused ");
        ok &= p && sscanf(p, "refused %u times, %u of", &n, &m) == 2 && n > 2 * mt_sent && m > n / 4 && m < n;
        printf("%-34s refused %u, bus busy %u\n", "", n, m);
    }
    printf("%-34s %s\n", "", ok ? "ok" : "FAILED");
    fflush(stdout);
    _exit(!ok);                                 /* the other tasks are still there */
}

int main(int argc, char **argv)
{
    int bad = 0;
    for(int i = 0; i < (int)(sizeof SCENE / sizeof *SCENE); i++) {
        if(argc > 1 && !strstr(SCENE[i].name, argv[1])) continue;
        pid_t p = fork();
        if(!p) return scene(i);
        int st = 0;
        waitpid(p, &st, 0);
        if(st) { bad++; if(!WIFEXITED(st)) printf("%-34s CRASHED\n", SCENE[i].name); }
    }
    printf(bad ? "%d scenarios FAILED\n" : "all right\n", bad);
    return bad != 0;
}
