/* The device as the phone app sees it: the real mt_companion.cpp, mt_api.c and services, with
 * the simulated radio, and a TCP port in place of the serial port. For app_link_test.py.
 *   host <port> <data folder>
 * Commands on stdin, one a line, each answered with "ok" or "err":
 *   console <line>   "mt <line>" of the serial console
 *   wait             the unit of the random waits, in ms
 *   hear <hex>       a frame arrives over LoRa
 *   link <n>         the share link of channel n
 *   last <n>         the last message in its chat
 *   text <n> <text>  the user types this in the chat of channel n
 *   state            name, short name, transmit power (0-3), 24-hour clock, contacts, muted chats, time
 *   chats            the chats of private channels, with the last message
 *   nocard <0|1>     the card is full: nothing can be saved
 *   place <lat, lon> the user types in where they are; "off" = forget it
 *   share <n> <bits> our position on channel n, 0 = off
 *   node <hex>       where that node is, as we know it: lat_i lon_i precision altitude
 *   round <n> <bits> a coordinate as we would send it
 *   skip <seconds>   time passes
 * Each frame that goes on the air is printed as "air <hex>", a note on the screen as "note <text>". */
#include <Arduino.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
extern "C" {
#include "services/mesh.h"
#include "services/mt_channels.h"
#include "services/mt_admin.h"
#include "services/timekeep.h"
#include "../../sim/card_fault.h"
#include "services/mt_position.h"
#include "services/mt_preset.h"
#include "../../sim/sim_radio.h"
void lz_mtc_poll(void);
void lz_mtc_ble_poll(void);
void lz_mtc_note_tx(uint32_t id, bool sent);
void lz_mtc_on_packet(const mt_frame_t *f, const mt_data_t *d, float snr, int rssi, bool pki, int slot);
int  lz_backend_tx_free(void) { return 12; }
bool lz_mcc_usb_active(void) { return false; }
void lz_mcc_usb_set_active(bool) {}
bool btStarted(void) { return false; }
uint32_t lz_tick_ms(void) { return millis(); }

static lz_phone_settings_t g_set = { 3, false };            /* in the device: src/ui/phone.c */
void lz_phone_settings(lz_phone_settings_t *out) { *out = g_set; }
void lz_phone_settings_set(const lz_phone_settings_t *in) { g_set = *in; }
void lz_phone_note(const char *note) { printf("note %s\n", note); }
}
#include "loop_watchdog.h"
void           lz_wdt_feed(void) {}
bool           lz_mtpki_ready(void) { return false; }
const uint8_t *lz_mtpki_pubkey(void) { return nullptr; }

SerialPort Serial;
static int g_app = -1;
static uint32_t g_skip;
static uint8_t g_in[4096];
static int g_in_n, g_in_at;

uint32_t millis(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000) + g_skip;
}
void delay(uint32_t ms) { usleep(ms * 1000); }
void esp_fill_random(void *b, size_t n) { arc4random_buf(b, n); }

int SerialPort::available(void)
{
    if(g_app < 0) return 0;
    if(g_in_at < g_in_n) return g_in_n - g_in_at;
    ssize_t n = recv(g_app, g_in, sizeof g_in, MSG_DONTWAIT);
    if(n == 0) { close(g_app); g_app = -1; }
    g_in_at = 0;
    g_in_n = n > 0 ? (int)n : 0;
    return g_in_n;
}
int SerialPort::read(void) { return g_in[g_in_at++]; }
size_t SerialPort::write(const uint8_t *b, size_t n)
{
    for(size_t at = 0; g_app >= 0 && at < n; ) {
        ssize_t k = send(g_app, b + at, n - at, 0);
        if(k <= 0) { close(g_app); g_app = -1; break; }
        at += (size_t)k;
    }
    return n;
}

static void say(const char *line) { printf("%s\n", line); }

static bool command(char *line)
{
    if(!strncmp(line, "console ", 8)) {
        if(!lz_mt_radio_command(line + 8, -1, say)) lz_chan_command(line + 8, say);
        return true;
    }
    if(!strcmp(line, "wait")) { printf("%u\n", (unsigned)mt_preset_slot_ms(mt_radio().p)); return true; }
    if(!strncmp(line, "link ", 5)) {                         /* our share link, as in the QR code */
        char link[LZ_CHAN_LINK_MAX];
        const mt_channel_t *c = mt_channel_get(atoi(line + 5));
        bool ok = c && lz_chan_link(c->id, link, sizeof link);
        if(ok) say(link);
        return ok;
    }
    if(!strncmp(line, "last ", 5)) {                         /* the last message of a chat, without its sender */
        const mt_channel_t *c = mt_channel_get(atoi(line + 5));
        lz_thread_rt *t = c && c->id ? lz_svc_chan_thread(c->id) : lz_svc_channel_thread();
        const char *text = t ? strstr(t->last_text, ": ") : NULL;
        if(t) say(text ? text + 2 : t->last_text);
        return t != NULL;
    }
    if(!strncmp(line, "text ", 5)) {
        char *text;
        const mt_channel_t *c = mt_channel_get((int)strtol(line + 5, &text, 10));
        lz_thread_rt *t = c && c->id ? lz_svc_chan_thread(c->id) : lz_svc_channel_thread();
        return t && lz_svc_send_text(t, text + 1);
    }
    if(!strcmp(line, "state")) {
        const lz_node_rt *n;
        int nn = lz_svc_nodes(&n), contacts = 0, muted = 0;
        for(int i = 0; i < nn; i++) contacts += n[i].contact;
        for(int i = 0; i < lz_svc_thread_count_all(); i++) muted += lz_svc_thread_at(i) && lz_svc_thread_at(i)->muted;
        printf("%s|%s|%d|%d|%d|%d|%u\n", lz_svc_identity()->long_name, lz_svc_identity()->short_name, g_set.tx, g_set.clock24,
               contacts, muted, (unsigned)lz_tk_now());
        return true;
    }
    if(!strcmp(line, "chats")) {                             /* of private channels, with the last message */
        for(int i = 0; i < lz_svc_thread_count_all(); i++) {
            const lz_thread_rt *t = lz_svc_thread_at(i);
            const char *text = t ? strstr(t->last_text, ": ") : NULL;
            if(t && t->chan) printf("%s|%s\n", t->name, text ? text + 2 : t->last_text);
        }
        return true;
    }
    if(!strncmp(line, "nocard ", 7)) { cf_full = atoi(line + 7) != 0; return true; }
    if(!strncmp(line, "place ", 6)) return (strcmp(line + 6, "off") ? lz_pos_type(line + 6) : lz_pos_forget()) == LZ_POS_OK;
    if(!strncmp(line, "share ", 6)) {
        char *bits;
        const mt_channel_t *c = mt_channel_get((int)strtol(line + 6, &bits, 10));
        return c && lz_pos_share_set(c->id, atoi(bits)) == LZ_POS_OK;
    }
    if(!strncmp(line, "node ", 5)) {
        const lz_node_rt *n = lz_svc_node_by_num((uint32_t)strtoul(line + 5, nullptr, 16));
        if(!n || !(n->pos_flags & LZ_NODE_POS_VALID)) return false;
        printf("%d %d %d %d\n", n->lat_i, n->lon_i, n->pos_flags & LZ_NODE_POS_PREC ? n->precision_bits : -1, n->pos_flags & LZ_NODE_POS_ALT ? (int)n->alt_m : -9999);
        return true;
    }
    if(!strncmp(line, "round ", 6)) {
        char *bits;
        int32_t v = (int32_t)strtol(line + 6, &bits, 10);
        printf("%d\n", lz_pos_round(v, atoi(bits)));
        return true;
    }
    if(!strncmp(line, "skip ", 5)) { for(int s = atoi(line + 5); s > 0; s -= 6) { g_skip += 6000; lz_svc_loop(); } return true; }
    if(!strncmp(line, "hear ", 5)) {
        uint8_t b[256];
        int n = 0;
        for(char *p = line + 5; p[0] && p[1] && n < 255; p += 2) { char h[3] = { p[0], p[1], 0 }; b[n++] = (uint8_t)strtol(h, nullptr, 16); }
        mt_frame_t f;
        mt_data_t d;
        if(!mt_header_read(b, n, &f)) return false;
        int slot = mt_channel_open(&f, &d);                  /* as in backend_sx1262.cpp */
        if(slot >= 0) lz_mtc_on_packet(&f, &d, 6.5f, -80, false, slot);
        sim_radio_hear(b, n);
        if(slot >= 0 && f.to == lz_svc_identity()->num && d.portnum == MT_PORT_POSITION && d.want_response && !d.request_id)
            lz_pos_asked(f.from, f.id, mt_channel_get(slot)->id, 3);
        return slot >= 0;
    }
    return false;
}

int main(int argc, char **argv)
{
    if(argc < 3) return 2;
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, nullptr, _IOLBF, 0);
    int srv = socket(AF_INET, SOCK_STREAM, 0), on = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    struct sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)atoi(argv[1]));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if(bind(srv, (struct sockaddr *)&a, sizeof a) || listen(srv, 1)) { perror("port"); return 1; }
    fcntl(srv, F_SETFL, O_NONBLOCK);

    lz_svc_init(argv[2], false);
    lz_backend_set_networks(true, false);
    sim_set_auto_traffic(false);
    lz_mtc_set_active(true);
    say("ready");
    static char line[1200];
    size_t len = 0;
    for(;;) {
        if(g_app < 0) {
            g_app = accept(srv, nullptr, nullptr);
            if(g_app >= 0) { fcntl(g_app, F_SETFL, 0); g_in_n = g_in_at = 0; }
        }
        struct pollfd p = { 0, POLLIN, 0 };
        if(poll(&p, 1, 2) > 0) {
            char c;
            if(read(0, &c, 1) != 1) return 0;                /* the test is over */
            if(c != '\n') { if(len < sizeof line - 1) line[len++] = c; continue; }
            line[len] = 0; len = 0;
            say(command(line) ? "ok" : "err");
        }
        lz_mtc_poll();
        lz_mtc_ble_poll();
        lz_svc_loop();
        uint8_t air[256];
        int n = sim_radio_last_air(air);
        if(n > 0) {
            printf("air ");
            for(int i = 0; i < n; i++) printf("%02x", air[i]);
            printf("\n");
            mt_frame_t f;
            if(mt_header_read(air, n, &f)) lz_mtc_note_tx(f.id, true);
        }
    }
}
