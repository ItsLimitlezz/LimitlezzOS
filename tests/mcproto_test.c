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

    printf("mcproto_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
