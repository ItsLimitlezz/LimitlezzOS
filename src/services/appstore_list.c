#include "appstore_list.h"
#include "appstore_store.h"
#include "ed25519.h"
#include "lzpkg.h"
#include "mc_crypto.h"
#include <stdlib.h>
#include <string.h>

#define MAGIC   "LZCAT1\n"
#define MAGIC_N 7
#define HEAD_N  (MAGIC_N + 128 + 1)         /* magic, signature in hex, newline */

static int hex_digit(char c)
{
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool lz_as_unhex(const char *s, uint8_t *out, int n)
{
    for(int i = 0; i < n; i++) {
        int a = hex_digit(s[i * 2]), b = a < 0 ? -1 : hex_digit(s[i * 2 + 1]);
        if(b < 0) return false;
        out[i] = (uint8_t)(a << 4 | b);
    }
    return true;
}

/* next key of the list; 0 = no more, -1 = not a key */
int lz_as_next_key(const char **p, uint8_t key[32])
{
    while(**p == ' ' || **p == '\r' || **p == '\n') (*p)++;
    if(!**p) return 0;
    if(!lz_as_unhex(*p, key, 32)) return -1;
    *p += 64;
    if(**p && !strchr(" \r\n", **p)) return -1;
    uint8_t any = 0;
    for(int i = 0; i < 32; i++) any |= key[i];
    return any ? 1 : -1;
}

bool lz_as_keys_ok(const char *keys)
{
    uint8_t key[32];
    int r, n = 0;
    while((r = lz_as_next_key(&keys, key)) > 0) n++;
    return r == 0 && n > 0;
}

/* The same key as before, or one that replaced it: whoever changes keys lists both
 * for a while. The firmware's own source is the firmware maker's, whatever the key,
 * and may take over an app that was copied by hand. */
bool lz_as_list_may_replace(const lz_as_catalog_t *c, const lz_app_origin_t *have)
{
    if(have->source == LZ_APP_SOURCE_UNKNOWN) return false;
    if(c->from.source == LZ_APP_SOURCE_OFFICIAL) return have->source != LZ_APP_SOURCE_COMMUNITY;
    if(have->source != c->from.source) return false;
    for(int i = 0; i < c->key_n; i++)
        if(memcmp(c->keys[i], have->key, sizeof have->key) == 0) return true;
    return false;
}

static void key_print(const uint8_t key[32], uint8_t out[16])
{
    uint8_t sum[32];
    lz_sha256(key, 32, sum);
    memcpy(out, sum, 16);
}

/* ---- JSON, read front to back ---- */

typedef struct { const char *p, *end; bool bad, cut; } js_t;       /* cut: the last string did not fit */

static char peek(js_t *j)
{
    while(j->p < j->end && (*j->p == ' ' || *j->p == '\n' || *j->p == '\r' || *j->p == '\t')) j->p++;
    return j->p < j->end ? *j->p : 0;
}

static bool eat(js_t *j, char c)
{
    if(peek(j) != c) return false;
    j->p++;
    return true;
}

static void put(char *out, int cap, int *n, const char *bytes, int k)
{
    if(*n + k < cap) { memcpy(out + *n, bytes, (size_t)k); *n += k; }
    else if(*n < cap) *n = cap;             /* full: later short characters must not slip in */
}

/* cut at a whole character when it does not fit; false = not a string */
static bool js_string(js_t *j, char *out, int cap)
{
    int n = 0, last = 0;
    if(cap) out[0] = 0;
    if(!eat(j, '"')) { j->bad = true; return false; }
    while(j->p < j->end && *j->p != '"') {
        unsigned c = (unsigned char)*j->p++;
        char u[4];
        int k = 1;
        if(c == '\\') {
            if(j->p >= j->end) break;
            char e = *j->p++;
            c = e == 'n' || e == 't' || e == 'r' || e == 'b' || e == 'f' ? ' ' : (unsigned char)e;
            if(e == 'u') {
                uint8_t h[2];
                if(j->end - j->p < 4 || !lz_as_unhex(j->p, h, 2)) { if(cap) out[0] = 0; j->bad = true; return false; }
                j->p += 4;
                c = (unsigned)h[0] << 8 | h[1];
                if(c >= 0xD800 && c < 0xE000) c = '?';      /* outside our fonts anyway */
            }
            if(c < ' ') c = ' ';
            if(c < 0x80 || e != 'u') u[0] = (char)c;
            else if(c < 0x800) { u[0] = (char)(0xC0 | c >> 6); u[1] = (char)(0x80 | (c & 63)); k = 2; }
            else { u[0] = (char)(0xE0 | c >> 12); u[1] = (char)(0x80 | (c >> 6 & 63)); u[2] = (char)(0x80 | (c & 63)); k = 3; }
        } else {
            u[0] = c < ' ' ? ' ' : (char)c;
            if(c >= 0xC0) {
                int want = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
                while(k < want && j->p < j->end && ((unsigned char)*j->p & 0xC0) == 0x80) u[k++] = *j->p++;
            }
        }
        if(cap) { put(out, cap, &n, u, k); if(n < cap) last = n; }
    }
    if(!eat(j, '"')) { if(cap) out[0] = 0; j->bad = true; return false; }
    if(cap) out[last] = 0;
    j->cut = cap && n >= cap;
    return true;
}

static uint32_t js_number(js_t *j)          /* whole and positive, else 0 */
{
    peek(j);
    uint64_t v = 0;
    bool plain = true, any = false;
    for(; j->p < j->end && strchr("+-.eE0123456789", *j->p); j->p++) {
        any = true;
        if(*j->p < '0' || *j->p > '9') plain = false;
        else if(v <= UINT32_MAX) v = v * 10 + (uint64_t)(*j->p - '0');
    }
    if(!any) j->bad = true;
    return plain && v <= UINT32_MAX ? (uint32_t)v : 0;
}

/* any value we do not care about */
static void js_skip(js_t *j)
{
    int depth = 0;
    do {
        char c = peek(j);
        if(c == '"') js_string(j, NULL, 0);
        else if(c == '{' || c == '[') { depth++; j->p++; }
        else if(c == '}' || c == ']') { depth--; j->p++; }
        else if(c == ',' || c == ':') { if(!depth) j->bad = true; j->p++; }
        else if(c) {
            const char *s = j->p;
            while(j->p < j->end && !strchr(",:]}[{\" \n\r\t", *j->p)) j->p++;
            if(s == j->p) j->bad = true;
        } else j->bad = true;
        if(depth < 0) j->bad = true;
    } while(depth > 0 && !j->bad);
}

/* for(bool first = true; js_next(j, '}', &first); ) one member */
static bool js_next(js_t *j, char close, bool *first)
{
    if(j->bad || eat(j, close)) return false;
    if(!*first && !eat(j, ',')) { j->bad = true; return false; }
    *first = false;
    return true;
}

static bool js_key(js_t *j, char *key, int cap)
{
    if(!js_string(j, key, cap) || !eat(j, ':')) { j->bad = true; return false; }
    return true;
}

static void js_permissions(js_t *j, lz_as_app_t *a)
{
    if(!eat(j, '[')) { j->bad = true; return; }
    for(bool first = true; js_next(j, ']', &first); ) {
        char name[24];
        js_string(j, name, sizeof name);
        uint16_t bit = lz_store_permission_bit(name);
        if(!bit) a->too_new = true;
        a->permissions |= bit;
    }
}

/* false = leave this one out of the list */
static bool js_app(js_t *j, lz_as_app_t *a)
{
    char key[16], text[68], glyph[20] = "";
    int color = -2;
    memset(a, 0, sizeof *a);
    a->hue = -1;
    memcpy(a->api, "0.1", 4);
    memcpy(a->icon, "description", 12);     /* as in store.c: what a manifest without one gets */
    bool sha = false, cut = false;
    if(!eat(j, '{')) { j->bad = true; return false; }
    for(bool first = true; js_next(j, '}', &first); ) {
        if(!js_key(j, key, sizeof key)) return false;
#define TEXT(name, field) else if(strcmp(key, name) == 0) js_string(j, a->field, sizeof a->field)
        if(0) {}
        TEXT("id", id);
        TEXT("name", name);
        TEXT("version", version);
        TEXT("author", author);
        TEXT("entry", entry);
        TEXT("summary", summary);
        TEXT("description", about);
        TEXT("icon", icon);
        TEXT("url", url);
#undef TEXT
        else if(strcmp(key, "glyph") == 0) js_string(j, glyph, sizeof glyph);
        else if(strcmp(key, "color") == 0) { js_string(j, text, sizeof text); color = lz_app_color_hue(text); }
        else if(strcmp(key, "hue") == 0) { a->hue = peek(j) == '-' ? (js_skip(j), -1) : (int)js_number(j); }
        else if(strcmp(key, "api_version") == 0) {
            js_string(j, a->api, sizeof a->api);
            if(!lz_store_api_supported(a->api)) a->too_new = true;
        }
        else if(strcmp(key, "sha256") == 0) {
            js_string(j, text, sizeof text);
            sha = strlen(text) == 64 && lz_as_unhex(text, a->sha256, 32);
        }
        else if(strcmp(key, "bytes") == 0) a->bytes = js_number(j);
        else if(strcmp(key, "unpacked") == 0) a->unpacked = js_number(j);
        else if(strcmp(key, "files") == 0) a->files = (int)js_number(j);
        else if(strcmp(key, "permissions") == 0) js_permissions(j, a);
        else js_skip(j);
        /* a shortened text still reads well; a shortened id or address is a different one */
        if(j->cut && (strcmp(key, "id") == 0 || strcmp(key, "version") == 0 || strcmp(key, "url") == 0)) cut = true;
    }
    if(glyph[0]) memcpy(a->icon, glyph, sizeof glyph);
    if(color != -2) a->hue = color;
    if(a->hue < -1 || a->hue > 359) a->hue = -1;
    return !j->bad && sha && !cut && a->name[0] && a->version[0] && a->url[0] && lz_store_safe_app_id(a->id) &&
           a->bytes >= 1024 && a->bytes <= LZPKG_MAX_BYTES && a->unpacked < a->bytes &&
           a->files > 0 && a->files <= LZPKG_MAX_FILES;
}

lz_as_catalog_t *lz_as_list_parse(const char *json, int len)
{
    js_t j = { json, json + len, false, false };
    lz_as_catalog_t *c = calloc(1, sizeof *c + LZ_AS_MAX_APPS * sizeof(lz_as_app_t));
    if(!c) return NULL;
    char key[16], schema[32] = "";
    bool apps = false;
    if(!eat(&j, '{')) j.bad = true;
    for(bool first = true; js_next(&j, '}', &first); ) {
        if(!js_key(&j, key, sizeof key)) break;
        if(strcmp(key, "schema") == 0) js_string(&j, schema, sizeof schema);
        else if(strcmp(key, "serial") == 0) c->serial = js_number(&j);
        else if(strcmp(key, "apps") == 0 && !apps && eat(&j, '[')) {
            apps = true;
            for(bool f = true; js_next(&j, ']', &f); ) {
                if(c->n == LZ_AS_MAX_APPS) { js_skip(&j); continue; }
                lz_as_app_t *a = &c->apps[c->n];
                bool good = js_app(&j, a);
                for(int i = 0; i < c->n && good; i++) good = strcmp(c->apps[i].id, a->id) != 0;
                if(good) c->n++;
            }
        }
        else js_skip(&j);
    }
    if(j.bad || peek(&j) || !apps || !c->serial || strcmp(schema, "limitlezz.app.catalog.v2") != 0) {
        free(c);
        return NULL;
    }
    return c;
}

lz_as_catalog_t *lz_as_list_open(const char *raw, int len, const char *keys, int source, lz_as_err_t *err)
{
    uint8_t sig[64], key[32], print[16];
    const char *all = keys;
    bool good = false;
    *err = LZ_AS_E_SIGNATURE;
    if(len <= HEAD_N || memcmp(raw, MAGIC, MAGIC_N) != 0 || !lz_as_unhex(raw + MAGIC_N, sig, 64) ||
       raw[HEAD_N - 1] != '\n') return NULL;
    while(!good && lz_as_next_key(&keys, key) > 0)
        good = lz_ed25519_verify(sig, (uint8_t *)raw + HEAD_N, (size_t)(len - HEAD_N), key);
    if(!good) return NULL;
    lz_as_catalog_t *c = lz_as_list_parse(raw + HEAD_N, len - HEAD_N);
    *err = c ? LZ_AS_OK : LZ_AS_E_LIST;
    if(!c) return NULL;
    c->from.source = (uint8_t)source;
    key_print(key, c->from.key);                    /* the one that signed */
    while(c->key_n < LZ_AS_MAX_KEYS && lz_as_next_key(&all, key) > 0) {
        key_print(key, print);
        memcpy(c->keys[c->key_n++], print, sizeof print);
    }
    return c;
}
