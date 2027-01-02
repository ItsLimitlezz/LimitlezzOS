/* Standalone MeshCore codec tests (v1.19 sync). No SDL/PlatformIO needed:
 *   gcc -std=c11 -Wall -Wextra -I src -I src/services \
 *       tests/mcproto_test.c src/services/mcproto.c src/services/mc_x25519.c src/services/mc_fe.c \
 *       -o /tmp/mcproto_test && /tmp/mcproto_test
 */
#include "services/mcproto.h"
#include "services/mc_crypto.h"
#include "services/mc_x25519.h"
#include <stdio.h>
#include <string.h>

static int g_fail, g_pass;
#define CHECK(c, msg) do { if(c) g_pass++; else { g_fail++; printf("FAIL: %s (line %d)\n", msg, __LINE__); } } while(0)

/* MeshCore Utils::encryptThenMAC: [mac2][AES-128-ECB(key=secret[0..15]) zero-padded] */
static int etm(const uint8_t secret32[32], uint8_t *dest, const uint8_t *src, int len)
{
    uint8_t pt[256]; memset(pt, 0, sizeof pt); memcpy(pt, src, len);
    int padded = (len + 15) & ~15;
    lz_aes128_ecb_encrypt(secret32, pt, dest + 2, padded / 16);
    uint8_t mac[32]; lz_hmac_sha256(secret32, 32, dest + 2, padded, mac);
    dest[0] = mac[0]; dest[1] = mac[1];
    return 2 + padded;
}

/* build a TXT_MSG frame from an arbitrary plaintext */
static int dm_frame(uint8_t *f, const uint8_t sh[32], uint8_t dst, uint8_t src, const uint8_t *pt, int ptl)
{
    int n = 0;
    f[n++] = (MC_PAYLOAD_TXT_MSG << MC_TYPE_SHIFT) | MC_ROUTE_FLOOD;
    f[n++] = 0; f[n++] = dst; f[n++] = src;
    n += etm(sh, f + n, pt, ptl);
    return n;
}

static int grp_frame(uint8_t *f, const uint8_t secret16[16], const uint8_t *pt, int ptl)
{
    uint8_t k32[32]; memset(k32, 0, 32); memcpy(k32, secret16, 16);
    int n = 0;
    f[n++] = (MC_PAYLOAD_GRP_TXT << MC_TYPE_SHIFT) | MC_ROUTE_FLOOD;
    f[n++] = 0; f[n++] = MC_PUBLIC_CHANNEL_HASH;
    n += etm(k32, f + n, pt, ptl);
    return n;
}

/* the copy of a frame that came through these repeaters, `pl` is its path_len */
static bool came(const uint8_t *f, int n, int route, uint8_t pl, const uint8_t *path, mc_pkt_t *p)
{
    static uint8_t c[256];
    int k = 0, len = (pl & 63) * ((pl >> 6) + 1);
    c[k++] = (uint8_t)((f[0] & ~MC_ROUTE_MASK) | route);
    if(route == MC_ROUTE_TRANSPORT_FLOOD || route == MC_ROUTE_TRANSPORT_DIRECT) { memset(c + k, 0x77, 4); k += 4; }
    c[k++] = pl;
    memcpy(c + k, path, len);
    memcpy(c + k + len, f + 2, n - 2);
    return mc_parse(c, k + len + n - 2, p) && p->payload_len == n - 2;
}

int main(void)
{
    uint8_t sh[32]; for(int i = 0; i < 32; i++) sh[i] = (uint8_t)(i * 7 + 3);

    /* ---- path_len validity (Packet::isValidPathLen) ---- */
    CHECK(mc_path_len_valid(0x00), "path_len 0 valid");
    CHECK(mc_path_len_valid(63) && !mc_path_len_valid(0xC0 | 1), "1-byte x63 ok, hash size 4 reserved");
    CHECK(mc_path_len_valid(0x40 | 32) && !mc_path_len_valid(0x40 | 33), "2-byte hashes: 64B ok, 66B rejected");
    CHECK(mc_path_len_valid(0x80 | 21) && !mc_path_len_valid(0x80 | 22), "3-byte hashes: 63B ok, 66B rejected");

    /* ---- mc_parse: readFrom rejects an empty payload ---- */
    { uint8_t f[] = { 0x15, 0x00 }; mc_pkt_t p; CHECK(!mc_parse(f, 2, &p), "parse rejects empty payload"); }
    { uint8_t f[] = { 0x15, 0x00, 0x11 }; mc_pkt_t p; CHECK(mc_parse(f, 3, &p) && p.payload_len == 1, "parse 1-byte payload"); }
    { uint8_t f[] = { 0x15, 0xC1, 0, 0, 0, 0, 9 }; mc_pkt_t p; CHECK(!mc_parse(f, 7, &p), "parse rejects reserved hash size"); }

    /* ---- copies of one packet: the last repeater, and the same hash whatever the way ---- */
    {
        const uint8_t way[] = { 0x31, 0x32, 0x41, 0x42, 0x43, 0x44, 0x51, 0x52, 0x53 };
        uint8_t ours[200], other[200];
        mc_pkt_t p;
        int n = mc_group_encode(ours, sizeof ours, MC_PUBLIC_SECRET, 1766534400u, "Me", "net check");
        CHECK(mc_group_encode(other, sizeof other, MC_PUBLIC_SECRET, 1766534401u, "Me", "net check") == n, "the same text a second later");
        CHECK(mc_parse(ours, n, &p) && p.relay == 0, "as it was sent: no repeater");
        uint32_t h = mc_payload_hash(&p);
        CHECK(h && mc_parse(other, n, &p) && mc_payload_hash(&p) != h, "the hash tells packets apart");
        CHECK(came(ours, n, MC_ROUTE_FLOOD, 1, way, &p) && p.relay == 0x31 && mc_payload_hash(&p) == h, "one repeater");
        CHECK(came(ours, n, MC_ROUTE_FLOOD, 3, way, &p) && p.relay == 0x41 && mc_payload_hash(&p) == h, "three repeaters: the last one");
        CHECK(came(ours, n, MC_ROUTE_FLOOD, 0x40 | 2, way, &p) && p.relay == 0x4142 && mc_payload_hash(&p) == h, "two bytes each: both of the last one");
        CHECK(came(ours, n, MC_ROUTE_FLOOD, 0x80 | 3, way, &p) && p.relay == 0x515253 && mc_payload_hash(&p) == h, "three bytes each: 0x83, nine bytes of path");
        CHECK(came(ours, n, MC_ROUTE_DIRECT, 0x80 | 3, way, &p) && p.relay == 0, "the same, direct");
        CHECK(came(ours, n, MC_ROUTE_TRANSPORT_FLOOD, 2, way, &p) && p.relay == 0x32 && mc_payload_hash(&p) == h, "with transport codes");
        CHECK(came(ours, n, MC_ROUTE_DIRECT, 2, way, &p) && p.relay == 0, "direct: the path is the way to go");
        CHECK(came(ours, n, MC_ROUTE_TRANSPORT_DIRECT, 2, way, &p) && p.relay == 0, "direct, with transport codes");
    }

    /* ---- the path byte of what we send: how long the IDs are, and no hops yet ---- */
    for(int mode = 0; mode < 3; mode++) {
        const uint8_t want = (const uint8_t[]){ 0x00, 0x40, 0x80 }[mode];
        uint8_t f[200], was[200], near[3] = { MC_PAYLOAD_ADVERT << MC_TYPE_SHIFT | MC_ROUTE_DIRECT, 0, 1 }, passed[4] = { 0x15, 0x01, 0x31, 1 };
        mc_pkt_t p;
        mc_group_msg_t m;
        int n = mc_group_encode(f, sizeof f, MC_PUBLIC_SECRET, 1766534400u, "Me", "net check");
        memcpy(was, f, n);
        mc_set_path_mode(f, mode);
        CHECK(was[0] == 0x15 && was[1] == 0 && f[1] == want && f[0] == was[0] && !memcmp(f + 2, was + 2, n - 2), "path mode: a flood");
        CHECK(mc_parse(f, n, &p) && p.relay == 0 && p.payload == f + 2 && mc_group_decode(&p, MC_PUBLIC_SECRET, &m) && !strcmp(m.text, "net check"), "path mode: it can be read");
        mc_set_path_mode(near, mode);
        CHECK(near[1] == 0, "path mode: a direct one without a path stays");
        mc_set_path_mode(passed, mode);
        CHECK(passed[1] == 1, "path mode: one that has a path already stays");
    }

    /* ---- UTF-8 helpers ---- */
    CHECK(mc_utf8_prefix_len("hello", 32) == 5, "utf8 prefix ascii");
    CHECK(mc_utf8_prefix_len("hello", 3) == 3, "utf8 prefix clamps ascii");
    CHECK(mc_utf8_prefix_len("ab\xC3\xA9", 3) == 2, "utf8 prefix won't split 2-byte char");
    CHECK(mc_utf8_prefix_len("ab\xC3\xA9", 4) == 4, "utf8 prefix keeps whole 2-byte char");
    CHECK(mc_utf8_prefix_len("a\xF0\x9F\x93\xA1z", 4) == 1, "utf8 prefix won't split emoji");
    CHECK(mc_utf8_prefix_len("a\xF0\x9F\x93\xA1z", 6) == 6, "utf8 prefix emoji + ascii");
    CHECK(mc_utf8_prefix_len("ok\xFFno", 32) == 2, "utf8 prefix stops at invalid lead byte");
    CHECK(mc_utf8_prefix_len("ok\xC3", 32) == 2, "utf8 prefix stops at truncated seq");
    CHECK(mc_utf8_prefix_len("x\xED\xA0\x80", 32) == 1, "utf8 prefix rejects surrogate");
    CHECK(mc_utf8_prefix_len(NULL, 32) == 0, "utf8 prefix NULL");

    { const uint8_t t[] = { 'h','i',0,0,0,0 }; CHECK(mc_utf8_text_valid(t, 6), "text+zero pad valid"); }
    { const uint8_t t[] = { 'h','i',0,5,0,0 }; CHECK(mc_utf8_text_valid(t, 6), "extended attempt byte after NUL valid"); }
    { const uint8_t t[] = { 'h','i',0,0,5,0 }; CHECK(!mc_utf8_text_valid(t, 6), "non-zero padding rejected"); }
    { const uint8_t t[] = { 'h','i',0,0xFF,0 }; CHECK(!mc_utf8_text_valid(t, 5), "0xFF attempt byte rejected"); }
    { const uint8_t t[] = { 'h',0x01,'i' };     CHECK(!mc_utf8_text_valid(t, 3), "control char rejected"); }
    { const uint8_t t[] = { 'a','\t','b','\n','\r' }; CHECK(mc_utf8_text_valid(t, 5), "tab/nl/cr allowed"); }
    { const uint8_t t[] = { 0xC3,0xA9,0 };      CHECK(mc_utf8_text_valid(t, 3), "2-byte utf8 valid"); }
    { const uint8_t t[] = { 0xC3 };             CHECK(!mc_utf8_text_valid(t, 1), "truncated utf8 rejected"); }
    { const uint8_t t[] = { 0x80,'a' };         CHECK(!mc_utf8_text_valid(t, 2), "stray continuation rejected"); }

    { uint8_t z[32] = {0}; CHECK(mc_is_zeroes(z, 32), "zeroes"); z[31] = 1; CHECK(!mc_is_zeroes(z, 32), "not zeroes"); }

    /* ---- DM decode hardening ---- */
    {
        uint8_t pt[32] = { 0xA0,0xB2,0x43,0x68, 0x00, 'h','e','y',0 };
        uint8_t f[96]; int fl = dm_frame(f, sh, 0xAA, 0xBB, pt, 9);
        mc_pkt_t p; mc_dm_msg_t d;
        CHECK(mc_parse(f, fl, &p) && mc_dm_decode(&p, sh, &d) && strcmp(d.text, "hey") == 0, "DM plain decodes");

        pt[6] = 0x02;                                        /* control char in text */
        fl = dm_frame(f, sh, 0xAA, 0xBB, pt, 9);
        CHECK(mc_parse(f, fl, &p) && !mc_dm_decode(&p, sh, &d), "DM with control char rejected");

        uint8_t pt2[32] = { 1,2,3,4, 0x00, 'o','k',0, 0, 7 };  /* junk in padding */
        fl = dm_frame(f, sh, 0xAA, 0xBB, pt2, 10);
        CHECK(mc_parse(f, fl, &p) && !mc_dm_decode(&p, sh, &d), "DM with non-zero padding rejected");

        uint8_t pt3[32] = { 1,2,3,4, 0x00, 'o','k',0, 9 };    /* extended attempt (composeMsgPacket attempt>3) */
        fl = dm_frame(f, sh, 0xAA, 0xBB, pt3, 9);
        CHECK(mc_parse(f, fl, &p) && mc_dm_decode(&p, sh, &d) && strcmp(d.text, "ok") == 0, "DM extended attempt accepted");

        uint8_t pt4[32] = { 1,2,3,4, (uint8_t)(MC_TXT_TYPE_CLI_COMMAND << 2), 'v','e','r',0 };
        fl = dm_frame(f, sh, 0xAA, 0xBB, pt4, 9);
        CHECK(mc_parse(f, fl, &p) && mc_dm_decode(&p, sh, &d) && d.txt_type == MC_TXT_TYPE_CLI_COMMAND &&
              strcmp(d.text, "ver") == 0, "DM CLI_COMMAND decodes with type 3");

        uint8_t pt5[32] = { 1,2,3,4, (uint8_t)(MC_TXT_TYPE_SIGNED_PLAIN << 2), 0xDE,0xAD,0xBE,0xEF, 'r','m',0 };
        fl = dm_frame(f, sh, 0xAA, 0xBB, pt5, 12);
        CHECK(mc_parse(f, fl, &p) && mc_dm_decode(&p, sh, &d) && strcmp(d.text, "rm") == 0, "DM signed plain skips prefix");
        CHECK(d.sender_prefix[0] == 0xDE && d.sender_prefix[1] == 0xAD && d.sender_prefix[2] == 0xBE && d.sender_prefix[3] == 0xEF,
              "DM signed plain extracts prefix");

        uint8_t pre2[11]; pre2[0] = 1; pre2[1] = 2; pre2[2] = 3; pre2[3] = 4;
        pre2[4] = (uint8_t)((MC_TXT_TYPE_SIGNED_PLAIN << 2));
        pre2[5] = 0xDE; pre2[6] = 0xAD; pre2[7] = 0xBE; pre2[8] = 0xEF;
        pre2[9] = 'r'; pre2[10] = 'm';
        uint8_t self[32]; memset(self, 0x77, 32);
        lz_sha256_ctx c2; lz_sha256_init(&c2);
        lz_sha256_update(&c2, pre2, sizeof pre2);
        lz_sha256_update(&c2, self, 32);
        uint8_t dg[32]; lz_sha256_final(&c2, dg);
        uint8_t a4[4]; mc_dm_ack4_signed(a4, d.timestamp, (uint8_t)((d.txt_type << 2) | d.attempt), d.sender_prefix, d.text, self);
        CHECK(memcmp(a4, dg, 4) == 0, "signed DM ack matches MeshCore");
    }

    /* ---- group decode: txt_type must be PLAIN, text must be valid UTF-8 ---- */
    {
        uint8_t pt[32] = { 1,2,3,4, 0x00 }; memcpy(pt + 5, "Al: yo", 7);
        uint8_t f[96]; int fl = grp_frame(f, MC_PUBLIC_SECRET, pt, 12);
        mc_pkt_t p; mc_group_msg_t g;
        CHECK(mc_parse(f, fl, &p) && mc_group_decode(&p, MC_PUBLIC_SECRET, &g) && strcmp(g.text, "yo") == 0 &&
              strcmp(g.sender, "Al") == 0, "group plain decodes");
        pt[4] = 1 << 2;
        fl = grp_frame(f, MC_PUBLIC_SECRET, pt, 12);
        CHECK(mc_parse(f, fl, &p) && !mc_group_decode(&p, MC_PUBLIC_SECRET, &g), "group non-plain txt_type rejected");
        pt[4] = 0; pt[6] = 0x03;
        fl = grp_frame(f, MC_PUBLIC_SECRET, pt, 12);
        CHECK(mc_parse(f, fl, &p) && !mc_group_decode(&p, MC_PUBLIC_SECRET, &g), "group control char rejected");
        /* attempt bits (low 2) are allowed */
        pt[6] = ':'; pt[4] = 0x01;
        uint8_t pt6[32] = { 1,2,3,4, 0x01 }; memcpy(pt6 + 5, "Al: yo", 7);
        fl = grp_frame(f, MC_PUBLIC_SECRET, pt6, 12);
        CHECK(mc_parse(f, fl, &p) && mc_group_decode(&p, MC_PUBLIC_SECRET, &g), "group attempt bits tolerated");
    }

    /* ---- advert: name truncation must keep valid UTF-8 ---- */
    {
        uint8_t f[160]; int n = 0;
        f[n++] = (MC_PAYLOAD_ADVERT << MC_TYPE_SHIFT) | MC_ROUTE_FLOOD; f[n++] = 0;
        memset(f + n, 0x42, 32); n += 32;        /* pubkey */
        memset(f + n, 0, 4); n += 4;             /* ts */
        memset(f + n, 0, 64); n += 64;           /* sig */
        f[n++] = 0x81;
        /* 30 ASCII + one 2-byte char straddling the 31-byte name buffer limit */
        for(int i = 0; i < 30; i++) f[n++] = 'a';
        f[n++] = 0xC3; f[n++] = 0xA9;
        mc_pkt_t p; mc_advert_t a;
        CHECK(mc_parse(f, n, &p) && mc_advert_decode(&p, &a), "advert decodes");
        CHECK(strlen(a.name) == 30, "advert name trimmed to UTF-8 boundary");
        CHECK(a.adv_type == MC_ADV_TYPE_CHAT, "advert type");
    }

    /* ---- PATH decode (returned path + piggy-backed ACK) ---- */
    {
        uint8_t data[64]; int dl = 0;
        data[dl++] = 0x40 | 2;                   /* 2 hops of 2-byte hashes */
        data[dl++] = 0x11; data[dl++] = 0x22; data[dl++] = 0x33; data[dl++] = 0x44;
        data[dl++] = MC_PAYLOAD_ACK;
        data[dl++] = 0xCA; data[dl++] = 0xFE; data[dl++] = 0xBA; data[dl++] = 0xBE; data[dl++] = 0x00; data[dl++] = 0x5A;
        uint8_t f[96]; int n = 0;
        f[n++] = (MC_PAYLOAD_PATH << MC_TYPE_SHIFT) | MC_ROUTE_FLOOD; f[n++] = 0;
        f[n++] = 0xAA; f[n++] = 0xBB;
        n += etm(sh, f + n, data, dl);
        mc_pkt_t p; mc_path_msg_t pm;
        CHECK(mc_parse(f, n, &p) && mc_path_decode(&p, sh, &pm), "PATH decodes");
        CHECK(pm.dest_hash == 0xAA && pm.src_hash == 0xBB, "PATH hashes");
        CHECK(pm.path_len == (0x40 | 2) && pm.path_bytes == 4 && pm.path[0] == 0x11 && pm.path[3] == 0x44, "PATH route");
        CHECK(pm.extra_type == MC_PAYLOAD_ACK && pm.extra_len >= 4 && pm.extra[0] == 0xCA && pm.extra[3] == 0xBE, "PATH ACK extra");

        uint8_t bad[32]; memcpy(bad, sh, 32); bad[0] ^= 1;
        CHECK(!mc_path_decode(&p, bad, &pm), "PATH wrong key rejected");

        /* the answer to a flooded request comes in a PATH, whole */
        uint8_t d3[2 + 120] = { 0x00, MC_PAYLOAD_RESPONSE }, f3[180];
        for(int i = 2; i < (int)sizeof d3; i++) d3[i] = (uint8_t)i;
        memcpy(f3, f, 4);
        n = 4; n += etm(sh, f3 + n, d3, sizeof d3);
        CHECK(mc_parse(f3, n, &p) && mc_path_decode(&p, sh, &pm) && pm.extra_type == MC_PAYLOAD_RESPONSE && pm.extra_len >= 120 &&
              !memcmp(pm.extra, d3 + 2, 120), "PATH with a long RESPONSE");

        uint8_t hops[8] = { (MC_PAYLOAD_ACK << MC_TYPE_SHIFT) | MC_ROUTE_FLOOD, 0x40 | 1, 0xAB, 0xCD, 1, 2, 3, 4 };
        CHECK(mc_parse(hops, 8, &p) && p.path_len == (0x40 | 1) && p.payload_len == 4, "the path length is kept as sent");

        data[0] = 0xC0 | 1;                      /* reserved hash size */
        n = 4; n += etm(sh, f + n, data, dl);
        CHECK(mc_parse(f, n, &p) && !mc_path_decode(&p, sh, &pm), "PATH bad path_len rejected");

        /* no-extra form: dummy type 0xFF + 4 random bytes */
        uint8_t d2[8] = { 0x00, 0xFF, 1, 2, 3, 4 };
        n = 4; n += etm(sh, f + n, d2, 6);
        CHECK(mc_parse(f, n, &p) && mc_path_decode(&p, sh, &pm) && pm.path_bytes == 0 && pm.extra_type == 0xFF,
              "PATH dummy extra");

        /* not block aligned ciphertext -> rejected */
        mc_pkt_t q = p; q.payload_len -= 1;
        CHECK(!mc_path_decode(&q, sh, &pm), "PATH non-aligned ciphertext rejected");
    }

    CHECK(strcmp(mc_type_name(MC_PAYLOAD_MULTIPART), "MULTIPART") == 0, "type name MULTIPART");
    CHECK(strcmp(mc_type_name(MC_PAYLOAD_CONTROL), "CONTROL") == 0, "type name CONTROL");
    CHECK(strcmp(mc_type_name(MC_PAYLOAD_RAW_CUSTOM), "RAW_CUSTOM") == 0, "type name RAW_CUSTOM");

    /* ---- remote admin: login encode / decode + login_reply_ok ---- */
    {
        uint8_t shared32[32];
        for(int i = 0; i < 32; i++) shared32[i] = (uint8_t)(i * 7 + 3);

        uint8_t sender_pub[32];
        for(int i = 0; i < 32; i++) sender_pub[i] = (uint8_t)(0xA0 + i);

        uint8_t frame[256];
        uint8_t dest_hash = 0xAA;
        uint8_t src_hash = 0xBB;
        uint32_t ts = 0x01020304;

        /* a. mc_login_encode repeater, password "hunter2" */
        int n = mc_login_encode(frame, sizeof frame, shared32, dest_hash, sender_pub, ts, false, 0, "hunter2");
        CHECK(n > 0, "login_encode returns n > 0");

        mc_pkt_t p;
        CHECK(mc_parse(frame, n, &p), "parse login frame");
        CHECK(p.payload_type == MC_PAYLOAD_ANON_REQ, "ANON_REQ payload type");

        /* p.payload = [dest_hash][sender_pub][mac0][mac1][ct...] */
        CHECK(p.payload[0] == dest_hash, "dest_hash matches");
        CHECK(memcmp(p.payload + 1, sender_pub, 32) == 0, "sender_pub matches");

        /* ciphertext length */
        int ctlen = p.payload_len - 35;
        CHECK(ctlen == 16, "ciphertext length == 16");

        /* recompute HMAC over ct */
        uint8_t mac[32];
        lz_hmac_sha256(shared32, 32, p.payload + 35, ctlen, mac);
        CHECK(p.payload[33] == mac[0] && p.payload[34] == mac[1], "MAC matches");

        /* decrypt and check plaintext: ts(4) + password(7) + pad(5) = 16 */
        {
            uint8_t ct16[16];
            memcpy(ct16, p.payload + 35, 16);
            uint8_t pt16[16];
            lz_aes128_ecb_decrypt(shared32, ct16, pt16, 1);
            CHECK(pt16[0] == 0x04 && pt16[1] == 0x03 && pt16[2] == 0x02 && pt16[3] == 0x01,
                  "pt ts bytes match LE");
            CHECK(pt16[4] == 'h' && pt16[5] == 'u' && pt16[6] == 'n' && pt16[7] == 't' &&
                  pt16[8] == 'e' && pt16[9] == 'r' && pt16[10] == '2',
                  "pt password bytes match");
            CHECK(pt16[11] == 0 && pt16[12] == 0 && pt16[13] == 0 && pt16[14] == 0 && pt16[15] == 0,
                  "zero padding");
        }

        /* b. room login with sync_since */
        uint32_t sync_since = 0x0A0B0C0D;
        int n2 = mc_login_encode(frame, sizeof frame, shared32, dest_hash, sender_pub, ts, true, sync_since, "pw");
        CHECK(n2 > 0, "room login encode returns > 0");
        {
            mc_pkt_t p2;
            CHECK(mc_parse(frame, n2, &p2), "parse room login frame");
            CHECK(p2.payload_type == MC_PAYLOAD_ANON_REQ, "room login is ANON_REQ");
            int ctlen2 = p2.payload_len - 35;
            CHECK(ctlen2 == 16, "room login ct length == 16");
            uint8_t pt2[16];
            lz_aes128_ecb_decrypt(shared32, p2.payload + 35, pt2, ctlen2 / 16);
            CHECK(pt2[0] == 0x04 && pt2[1] == 0x03 && pt2[2] == 0x02 && pt2[3] == 0x01,
                  "room login pt ts bytes");
            CHECK(pt2[4] == 0x0D && pt2[5] == 0x0C && pt2[6] == 0x0B && pt2[7] == 0x0A,
                  "pt sync_since bytes");
            CHECK(pt2[8] == 'p' && pt2[9] == 'w', "pt room password bytes");
        }

        /* c. 20-char password cut to 15: ct length should be 32 (4+15=19 -> 32) */
        {
            const char *long_pw = "12345678901234567890";
            int n3 = mc_login_encode(frame, sizeof frame, shared32, dest_hash, sender_pub, ts, false, 0, long_pw);
            CHECK(n3 > 0, "long pw encode ok");
            mc_pkt_t p3;
            CHECK(mc_parse(frame, n3, &p3) && p3.payload_type == MC_PAYLOAD_ANON_REQ, "parse long pw");
            int ctlen3 = p3.payload_len - 35;
            CHECK(ctlen3 == 32, "20-char password ct length == 32");
        }

        /* d. 12-char password: 4+12 = 16, ct length == 16 */
        {
            const char *pw12 = "123456789012";
            int n4 = mc_login_encode(frame, sizeof frame, shared32, dest_hash, sender_pub, ts, false, 0, pw12);
            CHECK(n4 > 0, "12-char pw encode ok");
            mc_pkt_t p4;
            CHECK(mc_parse(frame, n4, &p4) && p4.payload_type == MC_PAYLOAD_ANON_REQ, "parse 12-char pw");
            int ctlen4 = p4.payload_len - 35;
            CHECK(ctlen4 == 16, "12-char password ct length == 16");
        }

        /* e. mc_response_encode -> parse -> mc_response_decode round-trip */
        {
            uint8_t data[9] = { 0x00, 0x00, 0x01, 0x07, 0xAA, 0xBB, 0xCC, 0xDD, 0x05 };
            uint32_t tag = 0x11223344;
            int n5 = mc_response_encode(frame, sizeof frame, shared32, dest_hash, src_hash, tag, data, 9);
            CHECK(n5 > 0, "response_encode returns > 0");

            mc_pkt_t p5;
            CHECK(mc_parse(frame, n5, &p5) && p5.payload_type == MC_PAYLOAD_RESPONSE,
                  "parse response frame");

            mc_response_t r;
            memset(&r, 0, sizeof r);
            CHECK(mc_response_decode(&p5, shared32, &r), "response decode true");
            CHECK(r.tag == 0x11223344, "tag matches");
            CHECK(r.dest_hash == dest_hash, "dest_hash matches");
            CHECK(r.src_hash == src_hash, "src_hash matches");
            CHECK(r.data_len == 16 - 4, "data_len == 12 (16 ct - 4 tag)");
            CHECK(memcmp(r.data, data, 9) == 0, "first 9 data bytes match");

            bool adm = false; uint8_t perm = 0;
            CHECK(mc_login_reply_ok(r.data, r.data_len, &adm, &perm), "login_reply_ok true");
            CHECK(adm == true, "is_admin true");
            CHECK(perm == 7, "perms == 7");
        }

        /* a request: the same layout, and another type */
        {
            uint8_t data[9] = { 0x01, 0, 0, 0, 0, 9, 8, 7, 6 };
            mc_pkt_t q;
            mc_response_t r;
            int nq = mc_request_encode(frame, sizeof frame, shared32, dest_hash, src_hash, 0x55667788, data, 9);
            CHECK(nq > 0 && mc_parse(frame, nq, &q) && q.payload_type == MC_PAYLOAD_REQ, "request frame");
            CHECK(!mc_response_decode(&q, shared32, &r), "a request is no response");
            q.payload_type = MC_PAYLOAD_RESPONSE;
            CHECK(mc_response_decode(&q, shared32, &r) && r.tag == 0x55667788 && !memcmp(r.data, data, 9), "its tag and data");
            CHECK(mc_request_encode(frame, 20, shared32, dest_hash, src_hash, 1, data, 9) == -1, "request_encode cap too small");
        }

        /* repeats of a message: each another packet, also those whose number does not fit in its two bits */
        {
            uint8_t f1[200], f5[200], a1[4], a5[4];
            mc_pkt_t q;
            mc_dm_msg_t m;
            int n1 = mc_dm_encode(f1, sizeof f1, shared32, dest_hash, src_hash, ts, MC_TXT_TYPE_PLAIN, 1, "hi", sender_pub, a1);
            int n5 = mc_dm_encode(f5, sizeof f5, shared32, dest_hash, src_hash, ts, MC_TXT_TYPE_PLAIN, 5, "hi", sender_pub, a5);
            CHECK(n1 == n5 && memcmp(f1, f5, (size_t)n1) != 0 && !memcmp(a1, a5, 4), "attempt 5: another packet, acknowledged like 1");
            CHECK(mc_parse(f5, n5, &q) && mc_dm_decode(&q, shared32, &m) && !strcmp(m.text, "hi") && m.attempt == 1, "and it reads the same");
        }

        /* f. decode with different shared secret -> false */
        {
            uint8_t bad_key[32]; memcpy(bad_key, shared32, 32); bad_key[0] ^= 0xFF;
            int n5 = mc_response_encode(frame, sizeof frame, shared32, dest_hash, src_hash, 0x11223344, NULL, 0);
            mc_pkt_t p5;
            CHECK(mc_parse(frame, n5, &p5), "parse response for bad-key test");
            mc_response_t r2;
            CHECK(!mc_response_decode(&p5, bad_key, &r2), "decode wrong key false");
        }

        /* g. flip one ciphertext byte -> decode false */
        {
            uint8_t frame2[256];
            mc_pkt_t p7;
            int n6 = mc_login_encode(frame2, sizeof frame2, shared32, dest_hash, sender_pub, ts, false, 0, "hunter2");
            CHECK(mc_parse(frame2, n6, &p7), "parse login for flip test");
            /* flip a byte in the ciphertext region (frame2 is mutable) */
            frame2[2 + 1 + 32 + 2 + 16] ^= 0xFF; /* flip first byte of ct */
            mc_response_t r3;
            CHECK(!mc_response_decode(&p7, shared32, &r3), "flip ct byte -> decode false");
        }

        /* h. TXT_MSG packet passed to mc_response_decode -> false */
        {
            uint8_t dpt[16] = { 1,2,3,4, 0x00, 'o','k',0, 0, 0, 0, 0, 0, 0, 0, 0 };
            uint8_t ftxt[64];
            int ntxt = dm_frame(ftxt, shared32, dest_hash, src_hash, dpt, 16);
            mc_pkt_t p8;
            CHECK(mc_parse(ftxt, ntxt, &p8) && p8.payload_type == MC_PAYLOAD_TXT_MSG,
                  "TXT_MSG parse ok");
            mc_response_t r4;
            CHECK(!mc_response_decode(&p8, shared32, &r4), "TXT_MSG to response_decode false");
        }

        /* i. mc_login_reply_ok edge cases */
        {
            uint8_t d_ok[1] = { MC_RESP_SERVER_LOGIN_OK };
            CHECK(!mc_login_reply_ok(d_ok, 0, NULL, NULL), "login_reply len 0 false");
            CHECK(!mc_login_reply_ok(NULL, 0, NULL, NULL), "login_reply NULL data false");
            uint8_t d_wrong[1] = { 0x01 };
            CHECK(!mc_login_reply_ok(d_wrong, 1, NULL, NULL), "wrong code false");

            uint8_t d_noadm[1] = { 0x00 };
            bool adm2 = true; uint8_t perm2 = 0xFF;
            CHECK(mc_login_reply_ok(d_noadm, 1, &adm2, &perm2), "1-byte reply true");
            CHECK(adm2 == false, "is_admin false for short reply");
            CHECK(perm2 == 0, "perms 0 for short reply");

            uint8_t d_full[4] = { 0x00, 0x00, 0x00, 0x03 };
            bool adm3 = false; uint8_t perm3 = 0xFF;
            CHECK(mc_login_reply_ok(d_full, 4, &adm3, &perm3), "full reply true");
            CHECK(adm3 == false, "is_admin false when data[2]==0");
            CHECK(perm3 == 3, "perms == 3");
        }

        /* j. mc_login_encode with cap too small */
        CHECK(mc_login_encode(frame, 20, shared32, dest_hash, sender_pub, ts, false, 0, "hunter2") == -1,
              "login_encode cap too small returns -1");
    }

    printf("mcproto_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
