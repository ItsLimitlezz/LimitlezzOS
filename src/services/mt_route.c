#include "mt_route.h"
#include <string.h>

static bool varint(const uint8_t *b, int len, int *at, uint64_t *v)
{
    *v = 0;
    for(int shift = 0; shift < 64; shift += 7) {
        if(*at >= len) return false;
        uint8_t c = b[(*at)++];
        *v |= (uint64_t)(c & 0x7F) << shift;
        if(!(c & 0x80)) return true;
    }
    return false;
}

static bool one_node(const uint8_t *b, int len, int *at, mt_way_t *w)
{
    if(len - *at < 4 || w->nodes == MT_ROUTE_MAX) return false;
    const uint8_t *p = b + *at;
    w->node[w->nodes++] = p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    *at += 4;
    return true;
}

static bool one_snr(const uint8_t *b, int len, int *at, mt_way_t *w)
{
    uint64_t v;
    if(!varint(b, len, at, &v) || w->snrs == MT_ROUTE_MAX) return false;
    int32_t s = (int32_t)(uint32_t)v;
    if(s < -128 || s > 127) return false;
    w->snr[w->snrs++] = (int8_t)s;
    return true;
}

/* fields 1 and 3: node numbers (fixed32), 2 and 4: signals (int32); packed or one by one */
bool mt_route_decode(const uint8_t *b, int len, mt_route_t *r)
{
    memset(r, 0, sizeof *r);
    for(int at = 0; at < len;) {
        uint64_t tag, n;
        if(!varint(b, len, &at, &tag) || tag < 8) return false;
        int wire = (int)(tag & 7);
        uint64_t field = tag >> 3;
        if(field <= 4) {
            mt_way_t *w = field <= 2 ? &r->there : &r->back;
            bool (*one)(const uint8_t *, int, int *, mt_way_t *) = field & 1 ? one_node : one_snr;
            if(wire == (field & 1 ? 5 : 0)) { if(!one(b, len, &at, w)) return false; continue; }
            if(wire != 2 || !varint(b, len, &at, &n) || n > (uint64_t)(len - at)) return false;
            for(int end = at + (int)n; at < end;) if(!one(b, end, &at, w)) return false;
            continue;
        }
        if(wire == 0) { if(!varint(b, len, &at, &n)) return false; continue; }      /* unknown: skip */
        if(wire == 1) n = 8;
        else if(wire == 5) n = 4;
        else if(wire != 2 || !varint(b, len, &at, &n)) return false;
        if(n > (uint64_t)(len - at)) return false;
        at += (int)n;
    }
    return true;
}

int mt_route_encode(uint8_t *b, int cap, const mt_route_t *r)
{
    int n = 0;
    for(int k = 0; k < 2; k++) {
        const mt_way_t *w = k ? &r->back : &r->there;
        int size = 0;
        for(int i = 0; i < w->snrs; i++) size += w->snr[i] < 0 ? 10 : 1;     /* below 0: always ten bytes */
        if(n + (w->nodes ? 2 + 4 * w->nodes : 0) + (size ? 2 + size : 0) > cap) return -1;
        if(w->nodes) {
            b[n++] = (uint8_t)((2 * k + 1) << 3 | 2);
            b[n++] = (uint8_t)(4 * w->nodes);
            for(int i = 0; i < w->nodes; i++) for(int j = 0; j < 4; j++) b[n++] = (uint8_t)(w->node[i] >> 8 * j);
        }
        if(size) {
            b[n++] = (uint8_t)((2 * k + 2) << 3 | 2);
            b[n++] = (uint8_t)size;
            for(int i = 0; i < w->snrs; i++) {
                uint64_t v = (uint64_t)(int64_t)w->snr[i];
                while(v > 0x7F) { b[n++] = (uint8_t)(v | 0x80); v >>= 7; }
                b[n++] = (uint8_t)v;
            }
        }
    }
    return n;
}

void mt_way_add(mt_way_t *w, int hops, float snr, uint32_t me)
{
    if(hops >= 0) {
        while(w->nodes < hops && w->nodes < MT_ROUTE_MAX) w->node[w->nodes++] = MT_ROUTE_UNKNOWN;
        while(w->snrs < w->nodes) w->snr[w->snrs++] = MT_SNR_UNKNOWN;
    }
    float q = snr * 4;
    if(w->snrs < MT_ROUTE_MAX) w->snr[w->snrs++] = q > 127 ? 127 : q > -127 ? (int8_t)q : -127;     /* also if it is no number */
    if(me && w->nodes < MT_ROUTE_MAX) w->node[w->nodes++] = me;
}

/* bytes made by the official Python package */
bool mt_route_selftest(void)
{
    static const uint8_t THEIRS[] = {
        0x0a, 0x08, 0x78, 0x56, 0x34, 0x12, 0xff, 0xff, 0xff, 0xff,
        0x12, 0x15, 0x18, 0x80, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01,
                    0xe7, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01,
        0x1a, 0x04, 0x01, 0x00, 0x00, 0x00, 0x22, 0x01, 0x05 };
    static const uint8_t ONE_BY_ONE[] = { 0x0d, 0x78, 0x56, 0x34, 0x12, 0x10, 0x18, 0x28, 0x01 };
    uint8_t b[MT_ROUTE_BYTES];
    mt_route_t r;
    if(!mt_route_decode(THEIRS, sizeof THEIRS, &r) || r.there.nodes != 2 || r.there.snrs != 3 || r.there.node[0] != 0x12345678u ||
       r.there.node[1] != MT_ROUTE_UNKNOWN || r.there.snr[0] != 24 || r.there.snr[1] != MT_SNR_UNKNOWN || r.there.snr[2] != -25 ||
       r.back.nodes != 1 || r.back.node[0] != 1 || r.back.snrs != 1 || r.back.snr[0] != 5) return false;
    if(mt_route_encode(b, sizeof b, &r) != (int)sizeof THEIRS || memcmp(b, THEIRS, sizeof THEIRS)) return false;
    if(mt_route_encode(b, sizeof THEIRS - 1, &r) != -1) return false;
    for(int cut = 1; cut < 10; cut++) if(mt_route_decode(THEIRS, cut, &r)) return false;
    if(!mt_route_decode(ONE_BY_ONE, sizeof ONE_BY_ONE, &r) || r.there.nodes != 1 || r.there.snrs != 1 || r.there.snr[0] != 24) return false;
    if(mt_route_decode((const uint8_t *)"\x10\x80\x01", 3, &r)) return false;       /* 128 is no signal */
    if(!mt_route_decode(b, 0, &r) || mt_route_encode(b, sizeof b, &r) != 0) return false;

    mt_way_add(&r.there, 0, 6.25f, 7);                                    /* the first relay */
    if(r.there.nodes != 1 || r.there.node[0] != 7 || r.there.snrs != 1 || r.there.snr[0] != 25) return false;
    mt_way_add(&r.there, 3, -10, 9);                                      /* two before us did not say so */
    if(r.there.nodes != 4 || r.there.node[1] != MT_ROUTE_UNKNOWN || r.there.node[2] != MT_ROUTE_UNKNOWN || r.there.node[3] != 9 ||
       r.there.snrs != 4 || r.there.snr[2] != MT_SNR_UNKNOWN || r.there.snr[3] != -40) return false;
    mt_way_add(&r.there, 4, 40, 0);                                       /* the end of the way */
    if(r.there.nodes != 4 || r.there.snrs != 5 || r.there.snr[4] != 127) return false;
    for(int i = 0; i < 6; i++) { mt_way_add(&r.there, 7, -20, 9); mt_way_add(&r.back, 7, -20, 9); }
    return r.there.nodes == 8 && r.there.snrs == 8 && mt_route_encode(b, sizeof b, &r) <= MT_ROUTE_BYTES;
}
