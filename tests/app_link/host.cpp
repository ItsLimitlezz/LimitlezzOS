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
 *   dm <hex> <text>  the user writes to that node
 *   sent <hex>       its state in that chat: 1 on its way, 2 delivered, 3 failed, then the reason (LZ_FAIL_*)
 *   state            name, short name, transmit power (0-3), 24-hour clock, contacts, muted chats, time
 *   chats            the chats of private channels, with the last message
 *   nocard <0|1>     the card is full: nothing can be saved
 *   fail <n>         the n-th write to the card from here on fails, once; 0 = none. Says whether the last one was hit
 *   place <lat, lon> the user types in where they are; "off" = forget it
 *   share <n> <bits> our position on channel n, 0 = off
 *   node <hex>       where that node is, as we know it: lat_i lon_i precision altitude
 *   round <n> <bits> a coordinate as we would send it
 *   where            our own position: 1 GPS, 2 phone, 3 typed in, then lat_i lon_i; and what is shared, per slot
 *   gps <0|1>        the GPS switch of the T-Deck
 *   ble <what>       a phone at the Bluetooth link: on | off | connect | pin (the one on the screen) | pair | nopair |
 *                    leave | write <hex> | read | lax <0|1> (1 = the library lets everybody through)
 *   ble mc           on for the MeshCore app. A phone that is paired is then the TCP port: '<' and the
 *                    length for what it writes, '>' and the length for what it is notified of
 *   ble name         what it is called, its service, whether both fit ("apart" = the name has its own packet)
 *   ble mcwrite <hex> | deaf <n>   the phone writes to the MeshCore service; n notifications find no buffer
 *   mc node <key> <type> <name> | dm <key> <type> <text> | public <who> <text> | ack <hex> | response <key> <tag> <hex> |
 *   mc advert <key> | raw <hex>    what the radio reports
 *   mc did           what the phone app had us send last
 *   mc chat <key>    the last message in the chat with them; "mc public_chat" in the public one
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
#include "services/phone_mc.h"
#include "services/mt_channels.h"
#include "services/mt_admin.h"
#include "services/gps.h"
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

static lz_phone_settings_t g_set = { 3, false, false };            /* in the device: src/ui/phone.c */
void lz_phone_settings(lz_phone_settings_t *out) { *out = g_set; }
void lz_phone_settings_set(const lz_phone_settings_t *in) { g_set = *in; lz_gps_set(g_set.gps); }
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
    if(g_app < 0 || lz_ble_app() == LZ_BLE_MC) return 0;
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

/* ---- the phone at the Bluetooth link ---- */
static bool ble_let(int props, int enc, int authen) { return g_ble_lax || !(props & (enc | authen)) || g_phone.paired; }

static std::string unhex(const char *p)
{
    std::string s;
    for(; p[0] && p[1] && p[0] != ' '; p += 2) { char h[3] = { p[0], p[1], 0 }; s.push_back((char)strtol(h, nullptr, 16)); }
    return s;
}

static bool mc_write(const std::string &s)
{
    NimBLECharacteristic &c = g_chr[3];
    if(!g_phone.conn || !c.calls || !ble_let(c.props, NIMBLE_PROPERTY::WRITE_ENC, NIMBLE_PROPERTY::WRITE_AUTHEN)) return false;
    c.value = s;
    c.calls->onWrite(&c, g_phone);
    return true;
}

static void mc_phone(void)                                   /* the TCP port is the MeshCore app */
{
    static std::string in;
    uint8_t b[512];
    ssize_t n = g_app < 0 ? -1 : recv(g_app, b, sizeof b, MSG_DONTWAIT);
    if(n == 0) { close(g_app); g_app = -1; }
    if(g_app < 0) in.clear();
    if(n > 0) in.append((char *)b, (size_t)n);
    size_t len;
    while(in.size() >= 3 && in.size() >= 3 + (len = (uint8_t)in[1] | (uint8_t)in[2] << 8)) { mc_write(in.substr(3, len)); in.erase(0, 3 + len); }
    for(const std::string &s : g_told) {
        std::string f = { '>', (char)s.size(), 0 };
        f += s;
        if(g_app >= 0) send(g_app, f.data(), f.size(), 0);
    }
    g_told.clear();
}

extern "C" char sim_mc_did[];
extern "C" uint32_t lz_mtc_pair_pin(void);
static bool ble(const char *what)
{
    static uint16_t conn;
    if(!strcmp(what, "on") || !strcmp(what, "off")) { lz_mtc_ble_set_enabled(what[1] == 'n'); return true; }
    if(!strcmp(what, "mc")) { lz_ble_set_app(LZ_BLE_MC); return lz_ble_app() == LZ_BLE_MC; }
    if(!strcmp(what, "name")) { printf("%s|%s|%s\n", g_adv.name.c_str(), g_adv.uuid.c_str(), g_adv.name_apart ? "apart" : "together"); return true; }
    if(!strncmp(what, "deaf ", 5)) { g_deaf = atoi(what + 5); return true; }
    if(!strncmp(what, "mcwrite ", 8)) return mc_write(unhex(what + 8));
    if(!strncmp(what, "lax ", 4)) { g_ble_lax = atoi(what + 4) != 0; return true; }
    if(!strcmp(what, "connect")) {
        g_phone = { ++conn, false };
        g_ble_calls->onConnect(&g_ble_srv, g_phone);
        return true;
    }
    if(!g_phone.conn) return false;                          /* we hung up, or there was none */
    if(!strcmp(what, "pin")) { g_ble_calls->onPassKeyDisplay(); printf("%06u\n", (unsigned)lz_mtc_pair_pin()); return true; }
    if(!strcmp(what, "pair") || !strcmp(what, "nopair")) {
        g_phone.paired = what[0] == 'p';
        g_ble_calls->onAuthenticationComplete(g_phone);
        return g_phone.conn != 0;
    }
    if(!strcmp(what, "leave")) { g_ble_srv.disconnect(g_phone.conn); return true; }
    if(!strcmp(what, "read") || !strcmp(what, "read other")) {        /* another one next to it, not paired */
        NimBLECharacteristic &c = g_chr[0];
        NimBLEConnInfo other = { (uint16_t)(conn + 100), false };
        if(!ble_let(c.props, NIMBLE_PROPERTY::READ_ENC, NIMBLE_PROPERTY::READ_AUTHEN)) return false;
        c.calls->onRead(&c, what[4] ? other : g_phone);
        for(unsigned char b : c.value) printf("%02x", b);
        printf("\n");
        return true;
    }
    if(!strncmp(what, "write ", 6)) {
        NimBLECharacteristic &c = g_chr[1];
        if(!ble_let(c.props, NIMBLE_PROPERTY::WRITE_ENC, NIMBLE_PROPERTY::WRITE_AUTHEN)) return false;
        c.value = unhex(what + 6);
        c.calls->onWrite(&c, g_phone);
        return true;
    }
    return false;
}

static void say(const char *line) { printf("%s\n", line); }

static bool mc(const char *what)
{
    char cmd[16] = "";
    int at = 0;
    sscanf(what, "%15s %n", cmd, &at);
    const char *rest = what + at;
    if(!strcmp(cmd, "did")) { say(sim_mc_did); return true; }
    if(!strcmp(cmd, "public_chat")) { lz_thread_rt *t = lz_svc_mc_channel_thread(); if(t) say(t->last_text); return t != nullptr; }
    std::string key = unhex(rest);
    key.resize(32);
    const uint8_t *pub = (const uint8_t *)key.data();
    const char *more = strchr(rest, ' ');
    more = more ? more + 1 : "";
    mc_pkt_t p = {};
    p.route_type = MC_ROUTE_FLOOD;
    p.path_len = 2;
    if(!strcmp(cmd, "node")) { lz_core_on_mc_node(pub, strchr(more, ' ') + 1, atoi(more), 5); return true; }
    if(!strcmp(cmd, "advert")) { lz_mcp_on_advert(pub); return true; }
    if(!strcmp(cmd, "ack")) { lz_mcp_on_ack(pub, 1234); return true; }
    if(!strcmp(cmd, "raw")) { std::string s = unhex(rest); lz_mcp_on_raw((const uint8_t *)s.data(), (int)s.size(), 2.5f, -90); return true; }
    if(!strcmp(cmd, "dm")) {
        mc_dm_msg_t m = {};
        m.txt_type = (uint8_t)atoi(more);
        m.timestamp = 1700000000;
        memcpy(m.sender_prefix, "\1\2\3\4", 4);
        snprintf(m.text, sizeof m.text, "%s", strchr(more, ' ') + 1);
        lz_mcp_on_dm(pub, &m, &p, -3.25f);
        return true;
    }
    if(!strcmp(cmd, "public")) {
        mc_group_msg_t m = {};
        m.timestamp = 1700000001;
        snprintf(m.sender, sizeof m.sender, "%.*s", (int)strcspn(rest, " "), rest);
        snprintf(m.text, sizeof m.text, "%s", more);
        lz_mcp_on_public(&m, &p, 4);
        return true;
    }
    if(!strcmp(cmd, "response")) {
        char *end;
        uint32_t tag = (uint32_t)strtoul(more, &end, 16);
        std::string s = unhex(end + 1);
        lz_mcp_on_response(pub, tag, (const uint8_t *)s.data(), (int)s.size());
        return true;
    }
    if(!strcmp(cmd, "chat")) {
        lz_node_rt *n = lz_svc_node_by_num((uint32_t)pub[0] << 24 | pub[1] << 16 | pub[2] << 8 | pub[3]);
        lz_thread_rt *t = n ? lz_svc_thread_for_node(n) : nullptr;
        if(t) { const lz_msg_rt *m; lz_svc_open_thread(t); printf("%d|%s\n", lz_svc_tail(&m), t->last_text); }
        return t != nullptr;
    }
    return false;
}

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
    if(!strncmp(line, "dm ", 3) || !strncmp(line, "sent ", 5)) {
        char *text;
        lz_node_rt *n = lz_svc_node_by_num((uint32_t)strtoul(strchr(line, ' '), &text, 16));
        lz_thread_rt *t = n ? lz_svc_thread_for_node(n) : nullptr;
        const lz_msg_rt *m;
        if(!t) return false;
        lz_svc_open_thread(t);
        if(line[0] == 'd') return lz_svc_send_text(t, text + 1);
        int k = lz_svc_tail(&m);
        if(k) printf("%d %d\n", m[k - 1].status, m[k - 1].fail_reason);
        return k > 0;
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
    if(!strncmp(line, "fail ", 5)) { int n = atoi(line + 5); puts(cf_plan_hit() ? "hit" : "-"); cf_plan(n ? CF_WRITE : CF_NONE, n); return true; }
    if(!strncmp(line, "place ", 6)) return (strcmp(line + 6, "off") ? lz_pos_type(line + 6) : lz_pos_forget()) == LZ_POS_OK;
    if(!strcmp(line, "where")) {
        lz_pos_t p;
        printf(lz_pos_get(&p) ? "%d %d %d |" : "0 0 0 |", p.src, p.lat_i, p.lon_i);
        for(int i = 0; i < MT_CHANNELS; i++) printf(" %d", mt_channel_get(i) ? lz_pos_share(mt_channel_get(i)->id) : 0);
        printf(" | %d\n", g_set.gps);
        return true;
    }
    if(!strncmp(line, "gps ", 4)) { g_set.gps = atoi(line + 4) != 0; lz_gps_set(g_set.gps); return true; }
    if(!strncmp(line, "ble ", 4)) return ble(line + 4);
    if(!strncmp(line, "mc ", 3)) return mc(line + 3);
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
    sim_no_acks = true;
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
        if(lz_ble_app() == LZ_BLE_MC) mc_phone();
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
