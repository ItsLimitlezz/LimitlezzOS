/**
 * Ed25519 verification on top of the field arithmetic we already carry for
 * MeshCore (mc_fe.c, public domain). About 4000 field multiplications and
 * under 1.5 KB of stack.
 */
#include "ed25519.h"
#include "mc_fe.h"
#include "mc_crypto.h"
#include <string.h>

typedef struct { fe x, y, z, t; } point;        /* extended: x = X/Z, y = Y/Z, xy = T/Z */

static const uint8_t D_[32] = {
    0xa3,0x78,0x59,0x13,0xca,0x4d,0xeb,0x75,0xab,0xd8,0x41,0x41,0x4d,0x0a,0x70,0x00,
    0x98,0xe8,0x79,0x77,0x79,0x40,0xc7,0x8c,0x73,0xfe,0x6f,0x2b,0xee,0x6c,0x03,0x52 };
static const uint8_t D2[32] = {                 /* 2d */
    0x59,0xf1,0xb2,0x26,0x94,0x9b,0xd6,0xeb,0x56,0xb1,0x83,0x82,0x9a,0x14,0xe0,0x00,
    0x30,0xd1,0xf3,0xee,0xf2,0x80,0x8e,0x19,0xe7,0xfc,0xdf,0x56,0xdc,0xd9,0x06,0x24 };
static const uint8_t SQRTM1[32] = {
    0xb0,0xa0,0x0e,0x4a,0x27,0x1b,0xee,0xc4,0x78,0xe4,0x2f,0xad,0x06,0x18,0x43,0x2f,
    0xa7,0xd7,0xfb,0x3d,0x99,0x00,0x4d,0x2b,0x0b,0xdf,0xc1,0x4f,0x80,0x24,0x83,0x2b };
static const uint8_t BASE[32] = {
    0x58,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,
    0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66 };
static const uint32_t L[8] = {                  /* order of the base point */
    0x5cf5d3ed,0x5812631a,0xa2f79cd6,0x14def9de,0x00000000,0x00000000,0x00000000,0x10000000 };

/* r = a + b; also right for a == b, so it doubles too */
static void add(point *r, const point *a, const point *b, const fe d2)
{
    fe A, B, C, D, u, v;
    fe_sub(u, a->y, a->x); fe_sub(v, b->y, b->x); fe_mul(A, u, v);
    fe_add(u, a->y, a->x); fe_add(v, b->y, b->x); fe_mul(B, u, v);
    fe_mul(C, a->t, b->t); fe_mul(C, C, d2);
    fe_mul(D, a->z, b->z); fe_add(D, D, D);
    fe E, F, G, H;
    fe_sub(E, B, A); fe_sub(F, D, C); fe_add(G, D, C); fe_add(H, B, A);
    fe_mul(r->x, E, F); fe_mul(r->y, G, H); fe_mul(r->z, F, G); fe_mul(r->t, E, H);
}

static bool load(point *p, const uint8_t s[32])
{
    uint8_t canon[32];
    fe one, u, v, v3, chk, k;
    fe_frombytes(p->y, s);
    fe_tobytes(canon, p->y);
    canon[31] |= s[31] & 0x80;
    if(memcmp(canon, s, 32) != 0) return false; /* y >= p */
    fe_1(one); fe_1(p->z);
    fe_sq(u, p->y);
    fe_frombytes(k, D_); fe_mul(v, u, k);
    fe_sub(u, u, one); fe_add(v, v, one);       /* x^2 = u / v */
    fe_sq(v3, v); fe_mul(v3, v3, v);
    fe_sq(p->x, v3); fe_mul(p->x, p->x, v); fe_mul(p->x, p->x, u);
    fe_pow22523(p->x, p->x);
    fe_mul(p->x, p->x, v3); fe_mul(p->x, p->x, u);
    fe_sq(chk, p->x); fe_mul(chk, chk, v);
    fe diff;
    fe_sub(diff, chk, u);
    if(fe_isnonzero(diff)) {
        fe_add(diff, chk, u);
        if(fe_isnonzero(diff)) return false;    /* not on the curve */
        fe_frombytes(k, SQRTM1); fe_mul(p->x, p->x, k);
    }
    if(!fe_isnonzero(p->x) && (s[31] >> 7)) return false;
    if(fe_isnegative(p->x) != (s[31] >> 7)) fe_neg(p->x, p->x);
    fe_mul(p->t, p->x, p->y);
    return true;
}

static bool below_L(const uint32_t a[8])
{
    for(int i = 7; i >= 0; i--) if(a[i] != L[i]) return a[i] < L[i];
    return false;
}

/* 512-bit little-endian number mod L, one bit at a time */
static void reduce(uint32_t r[8], const uint8_t h[64])
{
    memset(r, 0, 32);
    for(int bit = 511; bit >= 0; bit--) {
        for(int i = 7; i > 0; i--) r[i] = r[i] << 1 | r[i - 1] >> 31;
        r[0] = r[0] << 1 | (h[bit >> 3] >> (bit & 7) & 1);
        if(below_L(r)) continue;
        uint64_t borrow = 0;
        for(int i = 0; i < 8; i++) {
            uint64_t d = (uint64_t)r[i] - L[i] - borrow;
            r[i] = (uint32_t)d; borrow = d >> 63;
        }
    }
}

bool lz_ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t len, const uint8_t pub[32])
{
    uint32_t s[8], k[8];
    for(int i = 0; i < 8; i++)
        s[i] = sig[32 + i*4] | (uint32_t)sig[33 + i*4] << 8 | (uint32_t)sig[34 + i*4] << 16 |
               (uint32_t)sig[35 + i*4] << 24;
    if(!below_L(s)) return false;

    point t[4], r;                              /* t[1] = B, t[2] = -A, t[3] = B - A */
    if(!load(&t[1], BASE) || !load(&t[2], pub)) return false;
    fe_neg(t[2].x, t[2].x); fe_neg(t[2].t, t[2].t);
    fe d2;
    fe_frombytes(d2, D2);
    add(&t[3], &t[1], &t[2], d2);

    {
        lz_sha512_ctx c;
        uint8_t h[64];
        lz_sha512_init(&c);
        lz_sha512_update(&c, sig, 32);
        lz_sha512_update(&c, pub, 32);
        lz_sha512_update(&c, msg, len);
        lz_sha512_final(&c, h);
        reduce(k, h);
    }

    /* r = sB - kA, both scalars in one pass; must be the R of the signature */
    fe_0(r.x); fe_1(r.y); fe_1(r.z); fe_0(r.t);
    for(int bit = 252; bit >= 0; bit--) {
        add(&r, &r, &r, d2);
        int i = (s[bit >> 5] >> (bit & 31) & 1) | (k[bit >> 5] >> (bit & 31) & 1) << 1;
        if(i) add(&r, &r, &t[i], d2);
    }
    fe zi;
    uint8_t out[32];
    fe_invert(zi, r.z);
    fe_mul(r.x, r.x, zi); fe_mul(r.y, r.y, zi);
    fe_tobytes(out, r.y);
    out[31] ^= (uint8_t)(fe_isnegative(r.x) << 7);
    return memcmp(out, sig, 32) == 0;
}
