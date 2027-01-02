/* MeshCore wire codec — see mcproto.h for the layout references. */
#include "mcproto.h"
#include "mc_crypto.h"
#include <string.h>
#include <stdio.h>

/* "Public" channel PSK izOH6cXN6mrJ5e26oRXNcg== (base64) -> 16 bytes */
const uint8_t MC_PUBLIC_SECRET[16] = {
    0x8b,0x33,0x87,0xe9,0xc5,0xcd,0xea,0x6a,0xc9,0xe5,0xed,0xba,0xa1,0x15,0xcd,0x72 };

bool mc_parse(const uint8_t *buf, int len, mc_pkt_t *o)
{
    if(len < 2) return false;
    uint8_t h = buf[0];
    o->route_type   = h & MC_ROUTE_MASK;
    o->payload_type = (h >> MC_TYPE_SHIFT) & MC_TYPE_MASK;
    o->version      = (h >> MC_VER_SHIFT) & MC_ROUTE_MASK;

    int i = 1;
    bool transport = (o->route_type == MC_ROUTE_TRANSPORT_FLOOD ||
                      o->route_type == MC_ROUTE_TRANSPORT_DIRECT);
    if(transport) { if(i + 4 > len) return false; i += 4; }  /* 2x uint16 codes */

    if(i >= len) return false;
    uint8_t path_len = buf[i++];
    if(!mc_path_len_valid(path_len)) return false;
    o->path_len = path_len;
    int size = (path_len >> 6) + 1, path = (path_len & 63) * size;
    i += path;
    if(i >= len) return false;                                /* path overruns, or empty payload */
    /* every repeater adds itself at the end; in a direct packet the path is the way still to go */
    bool flood = o->route_type == MC_ROUTE_FLOOD || o->route_type == MC_ROUTE_TRANSPORT_FLOOD;
    o->relay = 0;
    if(flood && path) for(int k = i - size; k < i; k++) o->relay = o->relay << 8 | buf[k];
    o->payload = buf + i;
    o->payload_len = len - i;
    return true;
}

void mc_set_path_mode(uint8_t *frame, int mode)
{
    if((frame[0] & MC_ROUTE_MASK) == MC_ROUTE_FLOOD && !frame[1]) frame[1] = (uint8_t)(mode << 6);
}

uint32_t mc_payload_hash(const mc_pkt_t *p)
{
    uint32_t h = 2166136261u;                                 /* FNV-1a */
    for(int i = 0; i < p->payload_len; i++) { h ^= p->payload[i]; h *= 16777619u; }
    h ^= (uint32_t)p->payload_len;
    return h ? h : 1;
}

bool mc_advert_decode(const mc_pkt_t *p, mc_advert_t *o)
{
    if(p->payload_type != MC_PAYLOAD_ADVERT) return false;
    if(p->payload_len < 32 + 4 + 64) return false;            /* pubkey+ts+sig */

    memset(o, 0, sizeof *o);
    memcpy(o->pubkey, p->payload, 32);
    memcpy(&o->timestamp, p->payload + 32, 4);                /* LE */

    const uint8_t *app = p->payload + 100;
    int app_len = p->payload_len - 100;
    if(app_len < 1) return true;                              /* valid, no app data */

    uint8_t flags = app[0];
    o->adv_type = flags & 0x0F;
    int i = 1;
    if(flags & 0x10) i += 8;                                  /* lat/lon */
    if(flags & 0x20) i += 2;                                  /* feat1 */
    if(flags & 0x40) i += 2;                                  /* feat2 */
    if((flags & 0x80) && app_len > i) {                       /* name = remainder */
        int nlen = app_len - i;
        if(nlen > (int)sizeof o->name - 1) nlen = sizeof o->name - 1;
        uint8_t tmp[32];
        memcpy(tmp, app + i, nlen);
        tmp[nlen] = 0;
        nlen = mc_utf8_prefix_len((char *)tmp, sizeof o->name - 1);
        memcpy(o->name, tmp, nlen);
        o->name[nlen] = 0;
        o->has_name = nlen > 0;
    }
    return true;
}

uint8_t mc_group_channel_hash(const mc_pkt_t *p)
{
    return p->payload_len >= 1 ? p->payload[0] : 0;
}

/* group payload layout: [channel_hash:1][cipher_mac:2][AES-128-ECB ciphertext] */
bool mc_group_decode(const mc_pkt_t *p, const uint8_t secret16[16], mc_group_msg_t *o)
{
    if(p->payload_type != MC_PAYLOAD_GRP_TXT) return false;
    int ctlen = p->payload_len - 3;                       /* minus hash + mac */
    if(ctlen <= 0 || ctlen % 16 != 0 || ctlen > 240) return false;
    const uint8_t *mac = p->payload + 1;
    const uint8_t *ct  = p->payload + 3;

    /* MAC = HMAC-SHA256(secret zero-padded to 32, ciphertext)[:2] */
    uint8_t k32[32]; memset(k32, 0, sizeof k32); memcpy(k32, secret16, 16);
    uint8_t full[32];
    lz_hmac_sha256(k32, sizeof k32, ct, ctlen, full);
    if(full[0] != mac[0] || full[1] != mac[1]) return false;   /* wrong channel / corrupt */

    uint8_t pt[240];
    lz_aes128_ecb_decrypt(secret16, ct, pt, ctlen / 16);
    if(ctlen < 5) return false;

    memset(o, 0, sizeof *o);
    memcpy(&o->timestamp, pt, 4);                          /* LE */
    o->flags = pt[4];
    if((pt[4] >> 2) != 0) return false;                  /* only TXT_TYPE_PLAIN */
    if(!mc_utf8_text_valid(pt + 5, ctlen - 5)) return false;

    char body[208];
    int blen = ctlen - 5;
    if(blen > (int)sizeof body - 1) blen = sizeof body - 1;
    memcpy(body, pt + 5, blen);
    body[blen] = 0;                                        /* zero-pad is also the NUL terminator */

    char *colon = strstr(body, ": ");
    if(colon && colon - body > 0 && colon - body < (int)sizeof o->sender) {
        int sl = (int)(colon - body);
        memcpy(o->sender, body, sl);
        o->sender[sl] = 0;
        snprintf(o->text, sizeof o->text, "%s", colon + 2);
    } else {
        snprintf(o->text, sizeof o->text, "%.*s", (int)sizeof o->text - 1, body);
    }
    return true;
}

int mc_group_encode(uint8_t *frame, int cap, const uint8_t secret16[16],
                    uint32_t timestamp, const char *sender, const char *text)
{
    char body[192];
    int bl = snprintf(body, sizeof body, "%s: %s", sender ? sender : "", text ? text : "");
    if(bl < 0) return -1;
    if(bl > (int)sizeof body - 1) bl = (int)sizeof body - 1;

    /* plaintext = [timestamp:4 LE][flags:1][body], zero-padded to a 16B multiple */
    uint8_t pt[224]; int pl = 0;
    memcpy(pt + pl, &timestamp, 4); pl += 4;
    pt[pl++] = 0;                                          /* flags */
    memcpy(pt + pl, body, bl); pl += bl;
    int padded = (pl + 15) & ~15;
    if(padded > (int)sizeof pt) return -1;
    memset(pt + pl, 0, padded - pl);

    uint8_t ct[224];
    lz_aes128_ecb_encrypt(secret16, pt, ct, padded / 16);
    uint8_t k32[32]; memset(k32, 0, sizeof k32); memcpy(k32, secret16, 16);
    uint8_t mac[32]; lz_hmac_sha256(k32, sizeof k32, ct, padded, mac);
    uint8_t chash[32]; lz_sha256(secret16, 16, chash);

    int need = 2 + 1 + 2 + padded;                        /* header + path_len + hash + mac + ct */
    if(need > cap) return -1;
    int fl = 0;
    frame[fl++] = (MC_PAYLOAD_GRP_TXT << MC_TYPE_SHIFT) | MC_ROUTE_FLOOD;
    frame[fl++] = 0;                                       /* path_len = 0 */
    frame[fl++] = chash[0];
    frame[fl++] = mac[0];
    frame[fl++] = mac[1];
    memcpy(frame + fl, ct, padded); fl += padded;
    return fl;
}

void mc_dm_ack4(uint8_t out4[4], uint32_t ts, uint8_t type_byte,
                const char *text, const uint8_t sender_pub[32])
{
    uint8_t pre[5 + 192]; int n = 0;
    pre[n++] = (uint8_t)(ts);
    pre[n++] = (uint8_t)(ts >> 8);
    pre[n++] = (uint8_t)(ts >> 16);
    pre[n++] = (uint8_t)(ts >> 24);
    pre[n++] = type_byte;
    int tl = (int)strlen(text);
    if(tl > (int)sizeof pre - 5) tl = (int)sizeof pre - 5;
    memcpy(pre + n, text, tl); n += tl;
    /* SHA256( ts||typebyte||text  ||  sender_pub[32] )[:4] */
    lz_sha256_ctx c; lz_sha256_init(&c);
    lz_sha256_update(&c, pre, n);
    lz_sha256_update(&c, sender_pub, 32);
    uint8_t d[32]; lz_sha256_final(&c, d);
    memcpy(out4, d, 4);
}

void mc_dm_ack4_signed(uint8_t out4[4], uint32_t ts, uint8_t type_byte,
                       const uint8_t prefix4[4], const char *text, const uint8_t self_pub[32])
{
    uint8_t pre[9 + 192]; int n = 0;
    pre[n++] = (uint8_t)(ts);
    pre[n++] = (uint8_t)(ts >> 8);
    pre[n++] = (uint8_t)(ts >> 16);
    pre[n++] = (uint8_t)(ts >> 24);
    pre[n++] = type_byte;
    memcpy(pre + n, prefix4, 4); n += 4;
    int tl = (int)strlen(text);
    if(tl > (int)sizeof pre - 9) tl = (int)sizeof pre - 9;
    memcpy(pre + n, text, tl); n += tl;
    /* SHA256( ts||typebyte||prefix:4||text  ||  self_pub[32] )[:4] */
    lz_sha256_ctx c; lz_sha256_init(&c);
    lz_sha256_update(&c, pre, n);
    lz_sha256_update(&c, self_pub, 32);
    uint8_t d[32]; lz_sha256_final(&c, d);
    memcpy(out4, d, 4);
}

/* DM payload layout: [dest_hash:1][src_hash:1][cipher_mac:2][AES-128-ECB ciphertext] */
bool mc_dm_decode(const mc_pkt_t *p, const uint8_t shared32[32], mc_dm_msg_t *o)
{
    if(p->payload_type != MC_PAYLOAD_TXT_MSG) return false;
    if(p->version != 0) return false;                     /* v1 framing only */
    int ctlen = p->payload_len - 4;                       /* minus dest+src+mac */
    if(ctlen <= 0 || ctlen % 16 != 0 || ctlen > 224) return false;
    uint8_t dest_hash = p->payload[0];
    uint8_t src_hash  = p->payload[1];
    const uint8_t *mac = p->payload + 2;
    const uint8_t *ct  = p->payload + 4;
    (void)dest_hash;

    /* MAC = HMAC-SHA256(full 32B shared secret, ciphertext)[:2] — Encrypt-then-MAC */
    uint8_t full[32];
    lz_hmac_sha256(shared32, 32, ct, ctlen, full);
    if(full[0] != mac[0] || full[1] != mac[1]) return false;

    uint8_t pt[224];
    lz_aes128_ecb_decrypt(shared32, ct, pt, ctlen / 16); /* AES key = shared32[0..15] */
    if(ctlen < 6) return false;

    memset(o, 0, sizeof *o);
    memcpy(&o->timestamp, pt, 4);                          /* LE */
    if(ctlen >= 9 && (pt[4] >> 2) == MC_TXT_TYPE_SIGNED_PLAIN)
        memcpy(o->sender_prefix, pt + 5, 4);
    o->txt_type = (uint8_t)(pt[4] >> 2);
    o->attempt  = (uint8_t)(pt[4] & 3);
    o->src_hash = src_hash;
    int body_off = 5;
    if(o->txt_type == MC_TXT_TYPE_SIGNED_PLAIN) body_off = 9;   /* 4B sender-pub prefix */
    if(ctlen < body_off) return false;
    if(!mc_utf8_text_valid(pt + body_off, ctlen - body_off)) return false;
    int blen = ctlen - body_off;
    if(blen > (int)sizeof o->text - 1) blen = sizeof o->text - 1;
    memcpy(o->text, pt + body_off, blen);
    o->text[blen] = 0;                                     /* zero-pad doubles as NUL */
    return true;
}

int mc_dm_encode(uint8_t *frame, int cap, const uint8_t shared32[32],
                 uint8_t dest_hash, uint8_t src_hash, uint32_t ts,
                 uint8_t txt_type, uint8_t attempt, const char *text,
                 const uint8_t sender_pub[32], uint8_t out_ack4[4])
{
    int tl = (int)strlen(text);
    if(tl > 180) tl = 180;
    uint8_t type_byte = (uint8_t)((txt_type << 2) | (attempt & 3));

    /* plaintext = [ts:4 LE][type_byte:1][text + NUL], zero-padded to 16B (NO name prefix) */
    uint8_t pt[224]; int pl = 0;
    pt[pl++] = (uint8_t)(ts);       pt[pl++] = (uint8_t)(ts >> 8);
    pt[pl++] = (uint8_t)(ts >> 16); pt[pl++] = (uint8_t)(ts >> 24);
    pt[pl++] = type_byte;
    memcpy(pt + pl, text, tl); pl += tl;
    pt[pl++] = 0;                                          /* NUL */
    if(attempt > 3) pt[pl++] = attempt;
    int padded = (pl + 15) & ~15;
    if(padded > (int)sizeof pt) return -1;
    memset(pt + pl, 0, padded - pl);

    if(out_ack4) mc_dm_ack4(out_ack4, ts, type_byte, text, sender_pub);

    uint8_t ct[224];
    lz_aes128_ecb_encrypt(shared32, pt, ct, padded / 16);
    uint8_t mac[32]; lz_hmac_sha256(shared32, 32, ct, padded, mac);

    int need = 2 + 1 + 1 + 2 + padded;                    /* hdr+path + dest+src + mac + ct */
    if(need > cap) return -1;
    int fl = 0;
    frame[fl++] = (MC_PAYLOAD_TXT_MSG << MC_TYPE_SHIFT) | MC_ROUTE_FLOOD;
    frame[fl++] = 0;                                       /* path_len = 0 (flood) */
    frame[fl++] = dest_hash;
    frame[fl++] = src_hash;
    frame[fl++] = mac[0];
    frame[fl++] = mac[1];
    memcpy(frame + fl, ct, padded); fl += padded;
    return fl;
}

const char *mc_type_name(uint8_t t)
{
    switch(t) {
        case MC_PAYLOAD_REQ:            return "REQ";
        case MC_PAYLOAD_RESPONSE:       return "RESP";
        case MC_PAYLOAD_TXT_MSG:        return "TXT";
        case MC_PAYLOAD_ACK:            return "ACK";
        case MC_PAYLOAD_ADVERT:         return "ADVERT";
        case MC_PAYLOAD_GRP_TXT:        return "GRP_TXT";
        case MC_PAYLOAD_GRP_DATA:       return "GRP_DATA";
        case MC_PAYLOAD_ANON_REQ:       return "ANON_REQ";
        case MC_PAYLOAD_PATH:           return "PATH";
        case MC_PAYLOAD_TRACE:          return "TRACE";
        case MC_PAYLOAD_MULTIPART:      return "MULTIPART";
        case MC_PAYLOAD_CONTROL:        return "CONTROL";
        case MC_PAYLOAD_RAW_CUSTOM:     return "RAW_CUSTOM";
        default:                        return "?";
    }
}

bool mc_path_len_valid(uint8_t pl)
{
    uint8_t hash_count = pl & 63;
    uint8_t hash_size  = (pl >> 6) + 1;
    if(hash_size == 4) return false;
    return hash_count * hash_size <= MC_MAX_PATH_SIZE;
}

bool mc_is_zeroes(const uint8_t *buf, int n)
{
    for(int i = 0; i < n; i++)
        if(buf[i] != 0) return false;
    return true;
}

int mc_utf8_prefix_len(const char *text, int max_bytes)
{
    if(!text) return 0;
    int offset = 0;
    while(text[offset] != 0) {
        uint8_t first = (uint8_t)text[offset];
        int len;
        if(first <= 0x7F) len = 1;
        else if(first >= 0xC2 && first <= 0xDF) len = 2;
        else if(first >= 0xE0 && first <= 0xEF) len = 3;
        else if(first >= 0xF0 && first <= 0xF4) len = 4;
        else break;
        if(offset + len > max_bytes) break;
        for(int k = 1; k < len; k++) {
            uint8_t b = (uint8_t)text[offset + k];
            if(b == 0 || (b & 0xC0) != 0x80) goto done;
        }
        if(len == 3) {
            uint8_t second = (uint8_t)text[offset + 1];
            if((first == 0xE0 && second < 0xA0) || (first == 0xED && second > 0x9F)) break;
        }
        if(len == 4) {
            uint8_t second = (uint8_t)text[offset + 1];
            if((first == 0xF0 && second < 0x90) || (first == 0xF4 && second > 0x8F)) break;
        }
        offset += len;
    }
done:
    return offset;
}

bool mc_utf8_text_valid(const uint8_t *data, int len)
{
    int offset = 0;
    bool seen_null = false;
    int null_pos = 0;
    while(offset < len) {
        uint8_t b = data[offset];
        if(seen_null) {
            if(b == 0) { offset++; }
            else if(offset == null_pos + 1 && b >= 4 && b != 0xFF) { offset++; }
            else return false;
        } else {
            if(b == 0) { seen_null = true; null_pos = offset; offset++; }
            else {
                if(b < 0x20 && b != 0x09 && b != 0x0A && b != 0x0D) return false;
                int elen;
                if(b <= 0x7F) elen = 1;
                else if(b >= 0xC2 && b <= 0xDF) elen = 2;
                else if(b >= 0xE0 && b <= 0xEF) elen = 3;
                else if(b >= 0xF0 && b <= 0xF4) elen = 4;
                else return false;
                if(offset + elen > len) return false;
                for(int k = 1; k < elen; k++) {
                    if((data[offset + k] & 0xC0) != 0x80) return false;
                }
                offset += elen;
            }
        }
    }
    return true;
}

/* PATH decode: [dest_hash:1][src_hash:1][mac:2][ciphertext] */
bool mc_path_decode(const mc_pkt_t *p, const uint8_t shared32[32], mc_path_msg_t *o)
{
    if(p->payload_type != MC_PAYLOAD_PATH) return false;
    int ctlen = p->payload_len - 4;
    if(ctlen <= 0 || ctlen % 16 != 0 || ctlen > 240) return false;

    const uint8_t *payload = p->payload;
    uint8_t dest_hash = payload[0];
    uint8_t src_hash  = payload[1];
    const uint8_t *mac = payload + 2;
    const uint8_t *ct  = payload + 4;

    uint8_t full[32];
    lz_hmac_sha256(shared32, 32, ct, ctlen, full);
    if(full[0] != mac[0] || full[1] != mac[1]) return false;

    uint8_t pt[240];
    lz_aes128_ecb_decrypt(shared32, ct, pt, ctlen / 16);

    memset(o, 0, sizeof *o);
    o->dest_hash = dest_hash;
    o->src_hash  = src_hash;

    int k = 0;
    o->path_len = pt[k++];
    if(!mc_path_len_valid(o->path_len)) return false;
    int bytes = (o->path_len & 63) * ((o->path_len >> 6) + 1);
    if(k + bytes + 1 > ctlen) return false;
    memcpy(o->path, pt + k, bytes);
    o->path_bytes = bytes;
    k += bytes;
    if(k < ctlen) {
        o->extra_type = pt[k++];
        int extra_remaining = ctlen - k;
        int extra_len = extra_remaining < (int)sizeof o->extra ? extra_remaining : (int)sizeof o->extra;
        if(extra_len > 0) memcpy(o->extra, pt + k, extra_len);
        o->extra_len = extra_len;
    }
    return true;
}

/* ANON_REQ login frame: [dest_hash:1][sender_pub:32][mac:2][ct] */
int mc_login_encode(uint8_t *frame, int cap, const uint8_t shared32[32],
                    uint8_t dest_hash, const uint8_t sender_pub[32], uint32_t ts,
                    bool room, uint32_t sync_since, const char *password)
{
    uint8_t pt[256]; int pl = 0;
    memcpy(pt + pl, &ts, 4); pl += 4;
    if(room) { memcpy(pt + pl, &sync_since, 4); pl += 4; }
    if(password) {
        int plen = (int)strlen(password);
        if(plen > MC_MAX_PASSWORD) plen = MC_MAX_PASSWORD;
        memcpy(pt + pl, password, plen); pl += plen;
    }
    int padded = (pl + 15) & ~15;
    if(padded > (int)sizeof pt) return -1;
    memset(pt + pl, 0, padded - pl);

    uint8_t ct[256];
    lz_aes128_ecb_encrypt(shared32, pt, ct, padded / 16);
    uint8_t mac[32]; lz_hmac_sha256(shared32, 32, ct, padded, mac);

    int need = 2 + 1 + 32 + 2 + padded;
    if(need > cap) return -1;
    int fl = 0;
    frame[fl++] = (MC_PAYLOAD_ANON_REQ << MC_TYPE_SHIFT) | MC_ROUTE_FLOOD;
    frame[fl++] = 0;
    frame[fl++] = dest_hash;
    memcpy(frame + fl, sender_pub, 32); fl += 32;
    frame[fl++] = mac[0];
    frame[fl++] = mac[1];
    memcpy(frame + fl, ct, padded); fl += padded;
    return fl;
}

/* RESPONSE frame: [dest_hash:1][src_hash:1][mac:2][ct] */
static int tagged_encode(int type, uint8_t *frame, int cap, const uint8_t shared32[32],
                         uint8_t dest_hash, uint8_t src_hash, uint32_t tag,
                         const uint8_t *data, int data_len)
{
    if(data_len < 0 || 4 + data_len > 176) return -1;

    uint8_t pt[176]; int pl = 0;
    memcpy(pt + pl, &tag, 4); pl += 4;
    memcpy(pt + pl, data, data_len); pl += data_len;
    int padded = (pl + 15) & ~15;
    memset(pt + pl, 0, padded - pl);

    uint8_t ct[176];
    lz_aes128_ecb_encrypt(shared32, pt, ct, padded / 16);
    uint8_t mac[32]; lz_hmac_sha256(shared32, 32, ct, padded, mac);

    int need = 2 + 1 + 1 + 2 + padded;
    if(need > cap) return -1;
    int fl = 0;
    frame[fl++] = (uint8_t)(type << MC_TYPE_SHIFT) | MC_ROUTE_FLOOD;
    frame[fl++] = 0;
    frame[fl++] = dest_hash;
    frame[fl++] = src_hash;
    frame[fl++] = mac[0];
    frame[fl++] = mac[1];
    memcpy(frame + fl, ct, padded); fl += padded;
    return fl;
}

int mc_response_encode(uint8_t *frame, int cap, const uint8_t shared32[32],
                       uint8_t dest_hash, uint8_t src_hash, uint32_t tag,
                       const uint8_t *data, int data_len)
{
    return tagged_encode(MC_PAYLOAD_RESPONSE, frame, cap, shared32, dest_hash, src_hash, tag, data, data_len);
}

int mc_request_encode(uint8_t *frame, int cap, const uint8_t shared32[32],
                      uint8_t dest_hash, uint8_t src_hash, uint32_t tag,
                      const uint8_t *data, int data_len)
{
    return tagged_encode(MC_PAYLOAD_REQ, frame, cap, shared32, dest_hash, src_hash, tag, data, data_len);
}

/* decode a RESPONSE payload: [dest_hash][src_hash][mac:2][ct...] */
bool mc_response_decode(const mc_pkt_t *p, const uint8_t shared32[32], mc_response_t *out)
{
    if(p->payload_type != MC_PAYLOAD_RESPONSE) return false;
    int ctlen = p->payload_len - 4;
    if(ctlen <= 0 || ctlen % 16 != 0 || ctlen > 176) return false;

    const uint8_t *payload = p->payload;
    uint8_t dest_hash = payload[0];
    uint8_t src_hash  = payload[1];
    const uint8_t *mac = payload + 2;
    const uint8_t *ct  = payload + 4;

    uint8_t full[32];
    lz_hmac_sha256(shared32, 32, ct, ctlen, full);
    if(full[0] != mac[0] || full[1] != mac[1]) return false;

    uint8_t pt[176];
    lz_aes128_ecb_decrypt(shared32, ct, pt, ctlen / 16);

    memset(out, 0, sizeof *out);
    out->dest_hash = dest_hash;
    out->src_hash  = src_hash;
    memcpy(&out->tag, pt, 4);
    out->data_len = ctlen - 4;
    if(out->data_len > (int)sizeof out->data) out->data_len = sizeof out->data;
    memcpy(out->data, pt + 4, out->data_len);
    return true;
}

/* data = response bytes AFTER the 4-byte tag */
bool mc_login_reply_ok(const uint8_t *data, int len, bool *is_admin, uint8_t *perms)
{
    if(is_admin) *is_admin = false;
    if(perms) *perms = 0;
    if(!data || len < 1 || data[0] != MC_RESP_SERVER_LOGIN_OK) return false;
    if(len >= 3 && is_admin) *is_admin = (data[2] != 0);
    if(len >= 4 && perms) *perms = data[3];
    return true;
}
