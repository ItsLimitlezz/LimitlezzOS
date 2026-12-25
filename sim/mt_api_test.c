/* Selftest for services/mt_api.c and the routing rules in mtproto.c. The expected
 * bytes in mt_vectors.h were serialized by the official Meshtastic protobufs. */
#include "services/mt_api.h"
#include "mt_vectors.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static int s_fails;
#define CHECK(cond, msg) do { if(!(cond)) { printf("FAIL: %s\n", msg); s_fails++; } \
                              else printf("ok  : %s\n", msg); } while(0)
#define SAME(buf, n, vec) ((n) == (int)sizeof vec && memcmp(buf, vec, sizeof vec) == 0)

#define ME   0xA1B2C3D4u
#define PEER 0x11223344u

static const uint8_t *key_from(uint8_t *k, int first)
{
    for(int i = 0; i < 32; i++) k[i] = (uint8_t)(first + i);
    return k;
}

static void test_data(void)
{
    mt_data_t d, back;
    memset(&d, 0, sizeof d);
    d.portnum = 257;
    memcpy(d.payload, "hi", 2); d.plen = 2;
    d.want_response = true;
    d.dest = PEER; d.source = ME;
    d.request_id = 0x12345678u; d.reply_id = 0x9ABCDEF0u; d.emoji = 1;
    d.has_bitfield = true; d.bitfield = 1;
    uint8_t b[300];
    int n = mt_data_encode(b, sizeof b, &d);
    CHECK(SAME(b, n, mtv_data_full), "Data with every field matches official encoding");
    bool all_short = true;
    for(int cap = 0; cap < n; cap++) if(mt_data_encode(b, cap, &d) >= 0) all_short = false;
    CHECK(all_short, "Data encode fails cleanly in any shorter buffer");
    CHECK(mt_data_decode(mtv_data_full, sizeof mtv_data_full, &back) &&
          back.portnum == 257 && back.want_response && back.dest == PEER && back.source == ME &&
          back.request_id == d.request_id && back.reply_id == d.reply_id && back.emoji == 1 &&
          back.has_bitfield && back.bitfield == 3, "Data with every field decodes (port > 255 kept)");
    static const uint8_t bits_only[] = { 0x08, 0x04, 0x48, 0x02 };
    CHECK(mt_data_decode(bits_only, sizeof bits_only, &back) && back.want_response,
          "want_response is also read from the bitfield");

    memset(&d, 0, sizeof d);
    d.portnum = MT_PORT_TEXT; d.plen = LZ_TEXT_MAX;
    memset(d.payload, 'x', d.plen);
    d.has_bitfield = true;
    CHECK(mt_data_encode(b, sizeof b, &d) + MT_HEADER_LEN + 12 <= MT_LORA_MAX,
          "longest message we can write fits a LoRa frame, PKI overhead included");
}

static void test_routing(void)
{
    uint8_t b[8];
    int n = mt_routing_encode(b, sizeof b, MT_ROUTE_NONE);
    CHECK(SAME(b, n, mtv_routing_ok), "Routing ACK matches official encoding");
    n = mt_routing_encode(b, sizeof b, MT_ROUTE_PKI_UNKNOWN_PUBKEY);
    CHECK(SAME(b, n, mtv_routing_nokey), "Routing error matches official encoding");
    CHECK(mt_routing_error(mtv_routing_ok, sizeof mtv_routing_ok) == 0 &&
          mt_routing_error(NULL, 0) == 0 &&
          mt_routing_error(mtv_routing_nokey, sizeof mtv_routing_nokey) == 35 &&
          mt_routing_error((const uint8_t *)"\x18", 1) == -1, "Routing errors are told from ACKs");

    CHECK(mt_relay_id(ME) == 0xD4 && mt_relay_id(0x500) == 0xFF, "relay byte is never 0");

    mt_frame_t f;
    memset(&f, 0, sizeof f);
    f.from = PEER; f.to = 0x99; f.id = 1; f.hop_start = 3; f.hop_limit = 2;
    CHECK(mt_should_relay(&f, ME), "flooded packet is relayed");
    f.next_hop = 0x12;
    CHECK(!mt_should_relay(&f, ME), "packet routed to another next hop is not relayed");
    f.next_hop = 0xD4;
    CHECK(mt_should_relay(&f, ME), "packet routed through us is relayed");
    f.hop_limit = 0;
    CHECK(!mt_should_relay(&f, ME), "exhausted packet is not relayed");
    f.hop_limit = 2; f.to = ME;
    CHECK(!mt_should_relay(&f, ME), "packet for us is not relayed");

    f.hop_start = 3; f.hop_limit = 3;
    CHECK(mt_hops_away(&f, true) == 0 && mt_reply_hop_limit(&f, true) == 2, "direct neighbour: 2 hop reply");
    f.hop_start = 7; f.hop_limit = 1;
    CHECK(mt_hops_away(&f, true) == 6 && mt_reply_hop_limit(&f, true) == 6, "far node: reply covers the distance");
    f.hop_start = 0; f.hop_limit = 0;
    CHECK(mt_hops_away(&f, false) == -1 && mt_reply_hop_limit(&f, false) == 3 &&
          mt_reply_hop_limit(&f, true) == 0, "hop_start 0: unknown on old firmware, direct-only on new");
    CHECK(mt_port_uses_pki(MT_PORT_TEXT) && mt_port_uses_pki(MT_PORT_ADMIN) &&
          !mt_port_uses_pki(MT_PORT_NODEINFO) && !mt_port_uses_pki(MT_PORT_TRACEROUTE) &&
          !mt_port_uses_pki(MT_PORT_POSITION) && !mt_port_uses_pki(MT_PORT_ROUTING),
          "ports that stay on the channel key");
}

static mt_api_self_t s_self;
static lz_node_rt s_nodes[4];

static void setup(void)
{
    static uint8_t k[32];
    static const uint8_t session[8] = { 9, 8, 7, 6, 5, 4, 3, 2 };
    memset(&s_self, 0, sizeof s_self);
    s_self.num = ME;
    s_self.long_name = "Limitlezz \xC3\xA9\xC3";      /* last character cut in half */
    s_self.short_name = "LZ01";
    s_self.pubkey = key_from(k, 1);
    s_self.now = 1700000000u;
    s_self.batt = 87; s_self.voltage = 4.0f; s_self.uptime_s = 3600;
    s_self.nodeinfo_secs = MT_NODEINFO_SECS;
    s_self.tx_dbm = 17;
    memcpy(s_self.session_key, session, sizeof session);

    memset(s_nodes, 0, sizeof s_nodes);
    for(int i = 0; i < 4; i++) { s_nodes[i].net = LZ_NET_MT; s_nodes[i].snr = NAN; s_nodes[i].batt = -1; }
    s_nodes[0].num = ME;                                  /* our own entry must not repeat */
    s_nodes[1].num = 0x77; s_nodes[1].net = LZ_NET_MC;    /* nor MeshCore nodes appear */
    lz_node_rt *n = &s_nodes[2];
    n->num = PEER;
    snprintf(n->name, sizeof n->name, "Peer One");
    snprintf(n->shortcode, sizeof n->shortcode, "P1");
    snprintf(n->hw, sizeof n->hw, "%s", lz_svc_mt_hw_label(4));
    snprintf(n->role, sizeof n->role, "%s", lz_svc_mt_role_label(2));
    key_from(n->pubkey, 101); n->has_key = true;
    n->snr = -7.25f; n->batt = 55; n->last_heard = 1699999999u; n->contact = true;
    n->pos_flags = LZ_NODE_POS_VALID | LZ_NODE_POS_ALT | LZ_NODE_POS_PREC;
    n->lat_i = -123456789; n->lon_i = 987654321; n->alt_m = -12;
    n->pos_time = 1699999000u; n->precision_bits = 13;
    n->telem_flags = LZ_NODE_TEL_VOLT | LZ_NODE_TEL_UPTIME;
    n->voltage_mv = 3500; n->uptime_s = 77;
    s_nodes[3].num = 0x500;                               /* heard, but no NodeInfo yet */
}

/* run a sync and keep it as <len_hi> <len_lo> <frame>...; returns bytes, -1 on error */
static int run_sync(uint32_t nonce, uint8_t *out, int cap, int *frames)
{
    mt_api_sync_t s;
    int used = 0;
    mt_api_sync_start(&s, nonce);
    for(*frames = 0; *frames < 100; (*frames)++) {
        uint8_t b[MT_API_FRAME_MAX];
        int n = mt_api_sync_next(&s, (uint32_t)*frames + 1, &s_self, s_nodes, 4, b, sizeof b);
        if(n == 0) return used;
        if(n < 0 || used + 2 + n > cap) return -1;
        out[used++] = (uint8_t)(n >> 8); out[used++] = (uint8_t)n;
        memcpy(out + used, b, (size_t)n);
        used += n;
    }
    return -1;
}

static void test_sync(void)
{
    static uint8_t b[4096];
    int frames = 0;
    int n = run_sync(0x1234ABCDu, b, sizeof b, &frames);
    CHECK(SAME(b, n, mtv_sync), "full config sync matches official encoding frame by frame");
    CHECK(frames == 38, "full sync: 38 frames for two known nodes");
    n = run_sync(MT_API_NONCE_CONFIG, b, sizeof b, &frames);
    CHECK(n > 0 && frames == 36, "config-only sync leaves the other nodes out");
    n = run_sync(MT_API_NONCE_NODES, b, sizeof b, &frames);
    CHECK(n > 0 && frames == 4 && b[4] == ((4 << 3) | 2), "nodes-only sync: own node, others, complete");

    mt_api_sync_t s;
    uint8_t tiny[4];
    mt_api_sync_start(&s, 5);
    CHECK(mt_api_sync_next(&s, 1, &s_self, s_nodes, 4, tiny, sizeof tiny) == -1,
          "sync frame that does not fit is an error");
}

static void test_frames(void)
{
    uint8_t b[MT_API_FRAME_MAX], k[32];
    mt_api_packet_t p;
    memset(&p, 0, sizeof p);
    p.from = PEER; p.to = ME; p.id = 0xCAFEBABEu;
    p.hop_limit = 2; p.hop_start = 3; p.relay_node = 0x44;
    p.want_ack = true; p.pki = true; p.pubkey = key_from(k, 101); p.over_lora = true;
    p.rx_time = 1700000001u; p.snr = 6.5f; p.rssi = -91;
    p.data.portnum = MT_PORT_TEXT;
    memcpy(p.data.payload, "hello", 5); p.data.plen = 5;
    p.data.reply_id = 0x77; p.data.has_bitfield = true; p.data.bitfield = 1;
    int n = mt_api_packet(7, &p, b, sizeof b);
    CHECK(SAME(b, n, mtv_fr_packet), "received packet matches official encoding");
    p.data.plen = MT_DATA_PAYLOAD_MAX;
    p.data.request_id = p.data.emoji = p.data.dest = p.data.source = 1;
    CHECK(mt_api_packet(0xFFFFFFFFu, &p, b, sizeof b) > 0, "largest packet fits one FromRadio");
    n = mt_api_queue_status(8, 33, 9, 0xCAFEBABEu, b, sizeof b);
    CHECK(SAME(b, n, mtv_fr_queue), "queueStatus matches official encoding");
    n = mt_api_rebooted(1, b, sizeof b);
    CHECK(SAME(b, n, mtv_fr_reboot), "rebooted matches official encoding");

    n = mt_api_notice(9, 0xCAFEBABEu, 1700000001u, "Not possible", b, sizeof b);
    CHECK(SAME(b, n, mtv_fr_notice), "a text for the user matches official encoding");
    n = mt_api_show(3, MT_SHOW_OWNER, &s_self, b, sizeof b);
    bool one = SAME(b, n, mtv_fr_owner);
    n = mt_api_show(4, MT_SHOW_CONFIG(6), &s_self, b, sizeof b);
    one = one && SAME(b, n, mtv_fr_lora);
    n = mt_api_show(5, MT_SHOW_MODULE(6), &s_self, b, sizeof b);
    CHECK(one && SAME(b, n, mtv_fr_module) && mt_api_show(6, MT_SHOW_MODULE(20), &s_self, b, sizeof b) == 0,
          "one part of the settings by itself matches official encoding");
    CHECK(mt_api_text_ok((const uint8_t *)"caf\xC3\xA9 \xF0\x9F\x99\x82", 10) && !mt_api_text_ok((const uint8_t *)"caf\xC3\xA9", 4) &&
          !mt_api_text_ok((const uint8_t *)"a\nb", 3) && !mt_api_text_ok((const uint8_t *)"\xFF", 1), "text from the app: valid UTF-8 without control characters");

    mt_api_toradio_t t;
    CHECK(mt_api_toradio(mtv_to_packet, sizeof mtv_to_packet, &t) && t.kind == MT_TORADIO_PACKET &&
          t.packet.to == PEER && t.packet.id == 0x01020304u && t.packet.want_ack &&
          t.packet.hop_limit == 4 && t.packet.pki && t.packet.has_data &&
          t.packet.data.portnum == MT_PORT_TEXT && t.packet.data.plen == 4 &&
          t.packet.data.reply_id == 0x55 && t.packet.data.emoji == 1,
          "app packet keeps id, ack, hops, reply and emoji");
    CHECK(mt_api_toradio(mtv_to_config, sizeof mtv_to_config, &t) &&
          t.kind == MT_TORADIO_WANT_CONFIG && t.nonce == MT_API_NONCE_CONFIG, "want_config_id decodes");
    CHECK(mt_api_toradio(mtv_to_disconnect, sizeof mtv_to_disconnect, &t) &&
          t.kind == MT_TORADIO_DISCONNECT, "disconnect decodes");
    CHECK(mt_api_toradio(mtv_to_heartbeat, sizeof mtv_to_heartbeat, &t) &&
          t.kind == MT_TORADIO_HEARTBEAT && t.nonce == 1, "heartbeat decodes");
    bool cut_ok = false;
    for(int i = 1; i < (int)sizeof mtv_to_packet; i++)
        if(mt_api_toradio(mtv_to_packet, i, &t)) cut_ok = true;
    CHECK(!cut_ok, "truncated app packet is rejected at every length");
}

static mt_api_local_t s_r;
static void ask(uint16_t port, const uint8_t *b, int n)
{
    mt_data_t q;
    memset(&q, 0, sizeof q);
    q.portnum = port; q.want_response = true;
    memcpy(q.payload, b, (size_t)n); q.plen = (uint8_t)n;
    mt_api_local_request(&s_self, &q, &s_r);
}
#define ANSWERS(port, req, rep) (ask(port, req, sizeof req), s_r.error == 0 && s_r.has_reply && \
    s_r.reply.portnum == (port) && SAME(s_r.reply.payload, s_r.reply.plen, rep))
#define REFUSES(port, req, err) (ask(port, req, sizeof req), s_r.error == (err) && !s_r.has_reply)

static void test_local(void)
{
    CHECK(ANSWERS(MT_PORT_ADMIN, mtv_ad_get_device, mtv_ad_device), "admin: device config");
    CHECK(ANSWERS(MT_PORT_ADMIN, mtv_ad_get_lora, mtv_ad_lora), "admin: LoRa config");
    CHECK(ANSWERS(MT_PORT_ADMIN, mtv_ad_get_channel, mtv_ad_channel), "admin: primary channel");
    CHECK(ANSWERS(MT_PORT_ADMIN, mtv_ad_get_owner, mtv_ad_owner), "admin: owner");
    CHECK(ANSWERS(MT_PORT_ADMIN, mtv_ad_get_module, mtv_ad_module), "admin: module config");
    CHECK(ANSWERS(MT_PORT_ADMIN, mtv_ad_get_metadata, mtv_ad_metadata), "admin: metadata");
#define CHANGES(req) (ask(MT_PORT_ADMIN, req, sizeof req), s_r.change && !s_r.has_reply)
    CHECK(CHANGES(mtv_ad_set_time) && CHANGES(mtv_ad_favorite) && CHANGES(mtv_ad_mute) && CHANGES(mtv_ad_set_owner) && CHANGES(mtv_ad_reboot),
          "admin: what is no question goes to mt_admin.c");
    static const uint8_t ringtone[] = { 0x70, 0x01 };
    CHECK(REFUSES(MT_PORT_ADMIN, ringtone, MT_ROUTE_NOT_AUTHORIZED) && !s_r.change, "admin: a question about what we do not have");
    static const uint8_t bad_channel[] = { 0x08, 0x09 }, cut[] = { 0x08 };
    CHECK(REFUSES(MT_PORT_ADMIN, bad_channel, MT_ROUTE_BAD_REQUEST), "admin: channel out of range");
    CHECK(REFUSES(MT_PORT_ADMIN, cut, MT_ROUTE_BAD_REQUEST), "admin: malformed request");
    CHECK(ANSWERS(MT_PORT_TELEMETRY, mtv_te_request, mtv_te_reply), "telemetry: device metrics");
    CHECK(REFUSES(MT_PORT_TELEMETRY, mtv_te_request_env, MT_ROUTE_NO_RESPONSE), "telemetry: no environment sensor");
}

int mt_api_selftest(void)
{
    s_fails = 0;
    setup();
    test_data();
    test_routing();
    test_sync();
    test_frames();
    test_local();
    return s_fails;
}
