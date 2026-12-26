/** Private Meshtastic channels — see mt_channels.h. */
#include "mt_channels.h"
#include "mt_trace.h"
#include "mt_position.h"
#include "mt_preset.h"
#include "mesh.h"
#include "mc_crypto.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

typedef bool (*lz_line_fn)(const char *line, void *out);
int  lz_store_load_channels(lz_line_fn parse, void *out);        /* store.c: 1 read, 0 nothing (usable) there, -1 cannot be read */
bool lz_store_save_channels(const char *text, lz_line_fn parse);

static bool g_known;

static void wipe(void *p, size_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    while(n--) *b++ = 0;
}

/* ---------- base64: both alphabets are read, padding is optional ---------- */

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
static int b64_val(char c)
{
    if(c == '-' || c == '+') return 62;
    if(c == '_' || c == '/') return 63;
    const char *p = c ? strchr(B64, c) : NULL;
    return p ? (int)(p - B64) : -1;
}

/* bytes, or -1 */
static int b64_read(const char *s, int len, uint8_t *out, int cap)
{
    while(len && s[len - 1] == '=') len--;
    if(len % 4 == 1) return -1;
    uint32_t acc = 0;
    int bits = 0, n = 0;
    for(int i = 0; i < len; i++) {
        int v = b64_val(s[i]);
        if(v < 0) return -1;
        acc = (acc << 6) | (uint32_t)v;
        if((bits += 6) < 8) continue;
        bits -= 8;
        if(n >= cap) return -1;
        out[n++] = (uint8_t)(acc >> bits);
    }
    return n;
}

static int b64_write(const uint8_t *b, int len, bool url, char *out)
{
    int n = 0;
    for(int i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)b[i] << 16 | (i + 1 < len ? (uint32_t)b[i + 1] << 8 : 0) | (i + 2 < len ? b[i + 2] : 0);
        for(int k = 0; k < 4; k++) {
            if(i + k > len) { if(!url) out[n++] = '='; continue; }
            int d = (v >> (18 - 6 * k)) & 63;
            out[n++] = d < 62 ? B64[d] : d == 62 ? (url ? '-' : '+') : (url ? '_' : '/');
        }
    }
    out[n] = 0;
    return n;
}

/* ---------- one channel ---------- */

/* For the id. On the air a channel without a name is called like the preset in use, but its
 * chat must be found again after the preset was changed. */
static const char *id_name(const mt_channel_t *c) { return c->name[0] ? c->name : "LongFast"; }

static int real_key(const mt_channel_t *c, uint8_t out[32])
{
    static const uint8_t DEFAULT_KEY = 1;         /* without a key: that of the public channel */
    return c->psk_len ? mt_key_expand(c->psk, c->psk_len, out) : mt_key_expand(&DEFAULT_KEY, 1, out);
}

static void hash_of(const mt_channel_t *c, const char *what, uint8_t out[32])
{
    uint8_t key[32], n = (uint8_t)real_key(c, key), l = (uint8_t)strlen(id_name(c));
    lz_sha256_ctx h;
    lz_sha256_init(&h);
    lz_sha256_update(&h, (const uint8_t *)what, strlen(what));
    lz_sha256_update(&h, &l, 1);
    lz_sha256_update(&h, (const uint8_t *)id_name(c), l);
    lz_sha256_update(&h, &n, 1);
    lz_sha256_update(&h, key, n);
    lz_sha256_final(&h, out);
    wipe(key, sizeof key);
    wipe(&h, sizeof h);
}

/* The same name and key are the same channel, however the key was written down. The id is
 * also in the name of the file with the messages: who joins again finds them. */
static void set_id(mt_channel_t *c)
{
    uint8_t h[32];
    hash_of(c, "lz mt channel", h);
    c->id = (uint32_t)h[0] << 24 | (uint32_t)h[1] << 16 | (uint32_t)h[2] << 8 | h[3];
    if(!c->id) c->id = 1;
}

bool lz_chan_is_public(const mt_channel_t *c)
{
    static const uint8_t ONE = 1;
    uint8_t key[32], known[32];
    if(c->name[0] && strcmp(c->name, mt_radio().p->air) != 0) return false;
    int n = real_key(c, key);
    bool same = n == mt_key_expand(&ONE, 1, known) && !memcmp(key, known, (size_t)n);
    wipe(key, sizeof key);
    return same;
}

/* a name is part of what is on the air, so it is taken as it is or not at all */
static bool name_ok(const char *s, int len)
{
    if(len > MT_CHAN_NAME_MAX) return false;
    for(int i = 0; i < len; i++) if((uint8_t)s[i] < 32 || s[i] == 127) return false;
    return true;
}

bool lz_chan_make(mt_channel_t *c, const char *name, int name_len, const uint8_t *psk, int psk_len)
{
    memset(c, 0, sizeof *c);
    if(!name_ok(name, name_len) || psk_len < 0 || psk_len > (int)sizeof c->psk) return false;
    memcpy(c->name, name, name_len);
    if(psk_len) memcpy(c->psk, psk, psk_len);
    c->psk_len = (uint8_t)psk_len;
    set_id(c);
    return true;
}

const char *lz_chan_name(const mt_channel_t *c) { return c && c->name[0] ? c->name : "No name"; }

bool lz_chan_is_open(const mt_channel_t *c)
{
    static const uint8_t ONE = 1;
    uint8_t key[32], known[32];
    if(!real_key(c, key)) return true;
    mt_key_expand(&ONE, 1, known);
    bool open = !memcmp(key, known, 15) && !memcmp(key + 16, known + 16, 16);   /* the numbered keys differ in byte 16 */
    wipe(key, sizeof key);
    return open;
}

/* ---------- the file ----------
 * One line: 1|key|name|key|name|...|#checksum, both base64. */

typedef struct { mt_channel_t c[MT_CHANNELS - 1]; int n; } table_t;
#define LINE_MAX_CH 520

static uint32_t checksum(const char *s, int n)
{
    uint32_t h = 2166136261u;
    for(int i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

static bool table_parse(const char *line, void *out)
{
    table_t *t = (table_t *)out;
    const char *end = strrchr(line, '#');
    if(strncmp(line, "1|", 2) || !end || end[-1] != '|' || strlen(end) != 9) return false;
    char *rest;
    if(strtoul(end + 1, &rest, 16) != checksum(line, (int)(end - line)) || *rest) return false;
    if(t) t->n = 0;
    int n = 0;
    for(const char *p = line + 2; p < end; n++) {
        const char *b1 = strchr(p, '|'), *b2 = b1 ? strchr(b1 + 1, '|') : NULL;
        uint8_t psk[32], name[MT_CHAN_NAME_MAX];
        mt_channel_t c;
        if(!b2 || b2 >= end || n >= MT_CHANNELS - 1) return false;
        int kn = b64_read(p, (int)(b1 - p), psk, sizeof psk), nn = b64_read(b1 + 1, (int)(b2 - b1 - 1), name, sizeof name);
        bool ok = nn >= 0 && lz_chan_make(&c, (const char *)name, nn, psk, kn);
        if(ok && t) t->c[t->n++] = c;
        wipe(psk, sizeof psk);
        wipe(&c, sizeof c);
        if(!ok) return false;
        p = b2 + 1;
    }
    return true;
}

static void table_now(table_t *t)
{
    t->n = 0;
    for(int i = 1; i < MT_CHANNELS; i++) if(mt_channel_get(i)) t->c[t->n++] = *mt_channel_get(i);
}

/* A channel keeps its slot as long as it is there: the phone app goes by the number. */
static void table_use(const table_t *t)
{
    for(int i = 1; i < MT_CHANNELS; i++) {
        const mt_channel_t *c = mt_channel_get(i);
        bool stays = false;
        for(int k = 0; c && k < t->n; k++) stays |= t->c[k].id == c->id;
        if(c && !stays) mt_channel_set(i, NULL);
    }
    for(int k = 0; k < t->n; k++) {
        if(mt_channel_slot(t->c[k].id) > 0) continue;
        for(int i = 1; i < MT_CHANNELS; i++) if(!mt_channel_get(i)) { mt_channel_set(i, &t->c[k]); break; }
    }
}

static lz_chan_result_t no_card(void) { return lz_store_held() & LZ_FILE_CHANNELS ? LZ_CHAN_HELD : LZ_CHAN_CARD; }

static lz_chan_result_t table_write(const table_t *t)
{
    if(!g_known) return no_card();
    char *line = (char *)malloc(LINE_MAX_CH);
    if(!line) return LZ_CHAN_CARD;
    int n = snprintf(line, LINE_MAX_CH, "1|");
    for(int i = 0; i < t->n; i++) {
        n += b64_write(t->c[i].psk, t->c[i].psk_len, true, line + n);
        line[n++] = '|';
        n += b64_write((const uint8_t *)t->c[i].name, (int)strlen(t->c[i].name), true, line + n);
        line[n++] = '|';
    }
    snprintf(line + n, LINE_MAX_CH - n, "#%08x\n", (unsigned)checksum(line, n));
    bool ok = lz_store_save_channels(line, table_parse);
    wipe(line, LINE_MAX_CH);
    free(line);
    return ok ? LZ_CHAN_OK : no_card();
}

/* Saved first, used afterwards: a channel that is not on the card would be gone, with its
 * key, after the next restart. */
static lz_chan_result_t table_save(const table_t *t)
{
    lz_chan_result_t r = table_write(t);
    if(r != LZ_CHAN_OK) return r;
    table_use(t);
    lz_svc_chan_changed();
    return LZ_CHAN_OK;
}

void lz_chan_load(void)
{
    table_t t = { .n = 0 };
    int r = lz_store_load_channels(table_parse, &t);
    if(r <= 0) t.n = 0;                           /* also when it broke off in the middle */
    g_known = r >= 0;
    table_use(&t);
    wipe(&t, sizeof t);
}

bool lz_chan_known(void) { return g_known; }

int lz_chan_count(void)
{
    int n = 0;
    while(lz_chan_at(n)) n++;
    return n;
}

const mt_channel_t *lz_chan_at(int n)
{
    for(int i = 1; i < MT_CHANNELS; i++) if(mt_channel_get(i) && n-- == 0) return mt_channel_get(i);
    return NULL;
}

const mt_channel_t *lz_chan_by_id(uint32_t id)
{
    int s = mt_channel_slot(id);
    return s > 0 ? mt_channel_get(s) : NULL;
}

/* ---------- adding ---------- */

static lz_chan_result_t add_one(const mt_channel_t *c, uint32_t *id)
{
    if(id) *id = c->id;
    if(lz_chan_is_public(c)) { if(id) *id = 0; return LZ_CHAN_PUBLIC; }
    if(lz_chan_by_id(c->id)) return LZ_CHAN_THERE;
    table_t t;
    table_now(&t);
    lz_chan_result_t r = LZ_CHAN_FULL;
    if(t.n < MT_CHANNELS - 1) {
        t.c[t.n++] = *c;
        r = table_save(&t);
    }
    wipe(&t, sizeof t);
    return r;
}

/* without the blanks around it */
static const char *trim(const char *s, int *len)
{
    while(*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    int n = (int)strlen(s);
    while(n && strchr(" \t\r\n", s[n - 1])) n--;
    *len = n;
    return s;
}

lz_chan_result_t lz_chan_new(const char *name, uint32_t *id)
{
    int n;
    name = trim(name, &n);
    if(!n || !name_ok(name, n)) return LZ_CHAN_BAD_NAME;
    uint8_t raw[64], key[32];
    lz_svc_random(raw, sizeof raw);
    lz_sha256_ctx h;
    lz_sha256_init(&h);
    lz_sha256_update(&h, (const uint8_t *)"lz channel key", 14);
    lz_sha256_update(&h, raw, sizeof raw);
    lz_sha256_final(&h, key);
    mt_channel_t c;
    lz_chan_make(&c, name, n, key, sizeof key);
    lz_chan_result_t r = add_one(&c, id);
    wipe(raw, sizeof raw); wipe(key, sizeof key); wipe(&c, sizeof c); wipe(&h, sizeof h);
    return r;
}

lz_chan_result_t lz_chan_join(const char *name, const char *key, uint32_t *id)
{
    int n, kn;
    name = trim(name, &n);
    key = trim(key, &kn);
    if(!n || !name_ok(name, n)) return LZ_CHAN_BAD_NAME;
    uint8_t psk[32];
    int pn = b64_read(key, kn, psk, sizeof psk);
    if(pn != 1 && pn != 16 && pn != 32) return LZ_CHAN_BAD_KEY;     /* anything else is a typing error */
    mt_channel_t c;
    lz_chan_make(&c, name, n, psk, pn);
    lz_chan_result_t r = add_one(&c, id);
    wipe(psk, sizeof psk); wipe(&c, sizeof c);
    return r;
}

/* ---------- share links: https://meshtastic.org/e/?add=true#<ChannelSet> ---------- */

typedef struct { const uint8_t *b; int n, pos; } pbr_t;
typedef struct { int field, wire; uint64_t v; const uint8_t *p; } pbf_t;       /* wire 2: v bytes at p */

static bool r_varint(pbr_t *r, uint64_t *v)
{
    *v = 0;
    for(int sh = 0; r->pos < r->n && sh < 64; sh += 7) {
        uint8_t x = r->b[r->pos++];
        *v |= (uint64_t)(x & 0x7F) << sh;
        if(!(x & 0x80)) return true;
    }
    return false;
}

/* 1 = a field, 0 = end, -1 = malformed */
static int r_field(pbr_t *r, pbf_t *f)
{
    uint64_t tag;
    if(r->pos >= r->n) return 0;
    if(!r_varint(r, &tag) || tag < 8 || tag > 0xFFFFFFFFu) return -1;
    f->field = (int)(tag >> 3); f->wire = (int)(tag & 7); f->v = 0;
    if(f->wire == 0) return r_varint(r, &f->v) ? 1 : -1;
    uint64_t len = f->wire == 5 ? 4 : f->wire == 1 ? 8 : 0;
    if(f->wire == 2) { if(!r_varint(r, &len)) return -1; }
    else if(!len) return -1;
    if(len > (uint64_t)(r->n - r->pos)) return -1;
    f->p = r->b + r->pos;
    if(f->wire != 2) for(int i = 0; i < 4; i++) f->v |= (uint64_t)f->p[i] << (8 * i);
    else f->v = len;
    r->pos += (int)len;
    return 1;
}

/* the ChannelSettings we can use: name and key */
static bool read_settings(const uint8_t *b, int n, mt_channel_t *c)
{
    pbr_t r = { b, n, 0 };
    pbf_t f;
    const uint8_t *psk = NULL, *name = NULL;
    int kn = 0, nn = 0, k;
    while((k = r_field(&r, &f)) > 0) {
        if(f.field == 2 && f.wire == 2) { psk = f.p; kn = (int)f.v; }
        else if(f.field == 3 && f.wire == 2) { name = f.p; nn = (int)f.v; }
    }
    return k == 0 && lz_chan_make(c, name ? (const char *)name : "", nn, psk, kn);
}

/* Is the mesh of this link on another frequency than we are, or does it use another preset?
 * Then `out` says what we would have to choose. `primary`: the channel its frequency comes
 * from when the link does not name one, NULL = not known. */
static bool other_radio(const uint8_t *b, int n, const mt_channel_t *primary, lz_chan_added_t *out)
{
    pbr_t r = { b, n, 0 };
    pbf_t f;
    uint64_t preset = 0, use = 0, region = 0, slot = 0;
    float freq = 0;
    while(r_field(&r, &f) > 0) {
        if(f.field == 1) use = f.v;
        else if(f.field == 2) preset = f.v;
        else if(f.field == 7) region = f.v;
        else if(f.field == 11) slot = f.v;
        else if(f.field == 14 && f.wire == 5) { uint32_t u = (uint32_t)f.v; memcpy(&freq, &u, 4); }
    }
    if(!n) return false;                          /* says nothing */
    const mt_preset_t *p = use && region <= 1 && preset < 100 ? mt_preset_by((int)preset) : NULL;
    out->preset = -1;
    if(!p) return true;
    int at = 0;                                   /* 0 = the link does not say */
    if(freq > 0) { if(!(at = mt_preset_slot_at(p, freq))) return true; }
    else if(slot) at = (int)((slot - 1) % (uint64_t)mt_preset_slots(p)) + 1;
    else if(primary) at = mt_preset_auto_slot(p, primary->name);
    out->preset = p->num;
    out->slot = at == mt_preset_auto_slot(p, "") ? 0 : at;
    return p != mt_radio().p || (at && at != mt_radio_slot());
}

/* where the data begins, and whether the link says "add" */
static const char *link_data(const char *s, int *len, bool *add)
{
    static const char ADD[] = "add=true";
    int n;
    s = trim(s, &n);
    const char *hash = (const char *)memchr(s, '#', n);
    if(!hash && (memchr(s, ':', n) || memchr(s, '.', n))) return NULL;     /* a link, but not one of these */
    *add = false;
    for(int i = 0; i + (int)sizeof ADD - 1 <= n; i++) if(!memcmp(s + i, ADD, sizeof ADD - 1)) *add = true;
    const char *d = hash ? hash + 1 : s;          /* the part after the # alone will do */
    n -= (int)(d - s);
    const char *q = (const char *)memchr(d, '?', n);       /* old iOS versions put it at the end */
    if(q) n = (int)(q - d);
    *len = n;
    return n ? d : NULL;
}

lz_chan_result_t lz_chan_add_link(const char *link, lz_chan_added_t *out)
{
    lz_chan_added_t none;
    if(!out) out = &none;
    memset(out, 0, sizeof *out);
    int n = 0, slots = 0, k;
    bool add = false, open_radio = false;
    const char *d = link && strlen(link) < LZ_CHAN_INPUT_MAX ? link_data(link, &n, &add) : NULL;
    if(!d) return LZ_CHAN_BAD_LINK;
    typedef struct { uint8_t set[LZ_CHAN_INPUT_MAX]; table_t t; mt_channel_t first; } work_t;
    work_t *w = (work_t *)calloc(1, sizeof *w);
    if(!w) return LZ_CHAN_CARD;
    lz_chan_result_t res = LZ_CHAN_BAD_LINK;
    bool only_public = true, full = false;
    pbr_t r = { w->set, b64_read(d, n, w->set, sizeof w->set), 0 };
    pbf_t f;
    const uint8_t *lora = NULL;
    int lora_n = 0;
    if(r.n <= 0) goto end;
    table_now(&w->t);
    while((k = r_field(&r, &f)) > 0) {
        if(f.field == 2 && f.wire == 2) { lora = f.p; lora_n = (int)f.v; }
        if(f.field != 1 || f.wire != 2) continue;
        mt_channel_t c;
        if(!read_settings(f.p, (int)f.v, &c)) goto end;
        if(slots++ == 0) w->first = c;
        /* In a link that is not for adding, the first is the main channel of that mesh. There
         * "no key" means not encrypted, and for the others: the key of the main one. */
        if(!add && !c.psk_len) {
            if(slots == 1 || !w->first.psk_len) { c.psk[0] = 0; c.psk_len = 1; }
            else { memcpy(c.psk, w->first.psk, sizeof c.psk); c.psk_len = w->first.psk_len; }
            set_id(&c);
        }
        if(lz_chan_is_public(&c)) continue;
        only_public = false;
        bool there = false;
        for(int i = 0; i < w->t.n; i++) there |= w->t.c[i].id == c.id;
        if(!out->id) out->id = c.id;
        if(there) out->there++;
        else if(w->t.n == MT_CHANNELS - 1) full = true;
        else { w->t.c[w->t.n++] = c; out->added++; }
        wipe(&c, sizeof c);
    }
    if(k < 0 || !slots) goto end;
    open_radio = lora && other_radio(lora, lora_n, add ? NULL : &w->first, out);
    res = only_public ? LZ_CHAN_PUBLIC : full ? LZ_CHAN_FULL : !out->added ? LZ_CHAN_THERE : table_save(&w->t);
end:
    if(res != LZ_CHAN_OK) out->added = 0;
    if(res != LZ_CHAN_OK && res != LZ_CHAN_THERE) { out->id = 0; out->there = 0; }
    out->other_radio = open_radio;
    wipe(w, sizeof *w);
    free(w);
    return res;
}

bool lz_chan_link(uint32_t id, char *buf, int n)
{
    static const char HEAD[] = "https://meshtastic.org/e/?add=true#";
    const mt_channel_t *c = lz_chan_by_id(id);
    if(!c || n < LZ_CHAN_LINK_MAX) return false;
    uint8_t set[80];
    int kn = c->psk_len ? c->psk_len : 1, nn = (int)strlen(c->name), i = 0;
    set[i++] = 0x0A;
    set[i++] = (uint8_t)(2 + kn + (nn ? 2 + nn : 0));
    set[i++] = 0x12; set[i++] = (uint8_t)kn;
    if(c->psk_len) memcpy(set + i, c->psk, kn);
    else set[i] = 1;
    i += kn;
    if(nn) { set[i++] = 0x1A; set[i++] = (uint8_t)nn; memcpy(set + i, c->name, nn); i += nn; }
    /* LoRaConfig: our preset, region US, 3 hops, sending on, our frequency slot. An app that
     * replaces instead of adding needs it, and so does the one who has to choose the same. */
    int preset = mt_radio().p->num, slot = mt_radio_slot(), at = i;
    set[i++] = 0x12; i++;
    set[i++] = 0x08; set[i++] = 1;
    if(preset) { set[i++] = 0x10; set[i++] = (uint8_t)preset; }
    set[i++] = 0x38; set[i++] = 1;
    set[i++] = 0x40; set[i++] = MT_HOP_DEFAULT;
    set[i++] = 0x48; set[i++] = 1;
    set[i++] = 0x58;
    if(slot > 127) { set[i++] = (uint8_t)(slot | 0x80); set[i++] = (uint8_t)(slot >> 7); }
    else set[i++] = (uint8_t)slot;
    set[at + 1] = (uint8_t)(i - at - 2);
    memcpy(buf, HEAD, sizeof HEAD);
    b64_write(set, i, true, buf + sizeof HEAD - 1);
    wipe(set, sizeof set);
    return true;
}

bool lz_chan_key_text(uint32_t id, char *buf, int n)
{
    static const uint8_t ONE = 1;
    const mt_channel_t *c = lz_chan_by_id(id);
    if(!c || n < LZ_CHAN_KEY_TEXT) return false;
    if(c->psk_len) b64_write(c->psk, c->psk_len, false, buf);
    else b64_write(&ONE, 1, false, buf);
    return true;
}

/* ---------- leaving ---------- */

/* First the chat goes from the list on the card, then the key. If the power fails in between,
 * the channel is still there, and its chat with it. */
lz_chan_result_t lz_chan_leave(uint32_t id)
{
    if(!id) return LZ_CHAN_NONE;
    if(!g_known) return no_card();
    const mt_channel_t *c = lz_chan_by_id(id);
    int r = lz_svc_chan_left(id, true);           /* 0 = there is no such chat */
    if(r < 0) return LZ_CHAN_CARD;
    if(!c) return r ? LZ_CHAN_OK : LZ_CHAN_NONE;
    table_t t, now;
    table_now(&now);
    t.n = 0;
    for(int i = 0; i < now.n; i++) if(now.c[i].id != id) t.c[t.n++] = now.c[i];
    lz_chan_result_t res = table_save(&t);
    if(res != LZ_CHAN_OK) lz_svc_chan_left(id, false);
    wipe(&t, sizeof t); wipe(&now, sizeof now);
    return res;
}

/* ---------- the whole table, from the phone app ---------- */

static bool has_id(const mt_channel_t *t, int n, uint32_t id)
{
    for(int i = 0; i < n; i++) if(t[i].id == id) return true;
    return false;
}

lz_chan_result_t lz_chan_put(const mt_channel_t want[MT_CHANNELS])
{
    uint32_t was[MT_CHANNELS] = { 0 }, left[MT_CHANNELS];
    bool same = true;
    int gone = 0;
    for(int i = 1; i < MT_CHANNELS; i++) {
        was[i] = mt_channel_get(i) ? mt_channel_get(i)->id : 0;
        same &= was[i] == want[i].id;
        if(want[i].id && (lz_chan_is_public(&want[i]) || has_id(want + 1, i - 1, want[i].id))) return LZ_CHAN_THERE;
    }
    if(same) return LZ_CHAN_OK;
    if(!g_known) return no_card();
    table_t *t = (table_t *)calloc(1, sizeof *t);
    if(!t) return LZ_CHAN_CARD;
    lz_chan_result_t r = LZ_CHAN_OK;
    for(int i = 1; i < MT_CHANNELS; i++) {
        if(want[i].id) t->c[t->n++] = want[i];
        if(!was[i] || has_id(want + 1, MT_CHANNELS - 1, was[i])) continue;
        const lz_thread_rt *chat = lz_svc_chan_thread(was[i]);
        bool edited = want[i].id && chat && chat->last_ts;       /* one that is new here is in its place */
        for(int k = 1; k < MT_CHANNELS; k++) edited &= was[k] != want[i].id;
        if(edited || r != LZ_CHAN_OK) continue;
        if(lz_svc_chan_left(was[i], true) < 0) r = LZ_CHAN_CARD;
        else left[gone++] = was[i];
    }
    if(r == LZ_CHAN_OK) r = table_write(t);
    wipe(t, sizeof *t);
    free(t);
    if(r != LZ_CHAN_OK) {
        while(gone) lz_svc_chan_left(left[--gone], false);
        return r;
    }
    for(int i = 1; i < MT_CHANNELS; i++) if(want[i].id != was[i]) mt_channel_set(i, NULL);
    for(int i = 1; i < MT_CHANNELS; i++) if(want[i].id && want[i].id != was[i]) mt_channel_set(i, &want[i]);
    lz_svc_chan_changed();
    return LZ_CHAN_OK;
}

const char *lz_chan_result_text(lz_chan_result_t r)
{
    switch(r) {
        case LZ_CHAN_OK:       return "Done";
        case LZ_CHAN_THERE:    return "You already have this channel";
        case LZ_CHAN_PUBLIC:   return "That is the public channel";
        case LZ_CHAN_FULL:     return "No room: 7 private channels at most";
        case LZ_CHAN_NONE:     return "There is no such channel";
        case LZ_CHAN_BAD_NAME: return "The name needs 1 to 11 characters";
        case LZ_CHAN_BAD_KEY:  return "This is not a valid key";
        case LZ_CHAN_BAD_LINK: return "This is not a channel link";
        case LZ_CHAN_HELD:     return "The SD card cannot be read";
        case LZ_CHAN_CARD:     return "The SD card cannot save it";
    }
    return "";
}

/* ---------- console ---------- */

int lz_chan_secret_at(const char *line)
{
    static const char *const WORDS[] = { "mt", "channel", "add" };
    const char *p = line;
    for(int i = 0; i < 3; i++) {
        size_t n = strlen(WORDS[i]);
        while(*p == ' ') p++;
        if(strncmp(p, WORDS[i], n) != 0 || p[n] != ' ') return -1;
        p += n;
    }
    return (int)(p - line);
}

static const char *word(char **p)
{
    while(**p == ' ') (*p)++;
    char *w = *p;
    while(**p && **p != ' ') (*p)++;
    if(**p) *(*p)++ = 0;
    return w;
}

void lz_chan_command(char *args, void (*print)(const char *line))
{
    char line[96];
    const char *what = word(&args);
    if(!strcmp(what, "trace")) { lz_trace_command(args, print); return; }
    if(!strcmp(what, "position")) { lz_pos_command(print); return; }
    if(strcmp(what, "channel") != 0) { print("usage: mt channel [add <link> | remove <n>] | mt preset [name] | mt slot [n] | mt trace <name or !id> | mt position"); return; }
    what = word(&args);
    if(!what[0]) {
        snprintf(line, sizeof line, "  0  %-11s  public", mt_radio_name());
        print(line);
        for(int slot = 1; slot < MT_CHANNELS; slot++) {
            const mt_channel_t *c = mt_channel_get(slot);
            if(!c) continue;
            char name[MT_CHAN_NAME_MAX + 1];
            snprintf(name, sizeof name, "%s", lz_chan_name(c));
            for(char *k = name; *k; k++) if((unsigned char)*k < 32 || *k == 127) *k = '?';     /* it came with a link */
            const lz_thread_rt *t = lz_svc_chan_thread(c->id);
            snprintf(line, sizeof line, "  %d  %-11s  %s, %d unread%s", slot, name,
                     lz_chan_is_open(c) ? "public key" : "private", t ? t->unread : 0, t && t->muted ? ", muted" : "");
            print(line);
        }
        if(!lz_chan_known()) print("[err] the private channels cannot be read from the SD card");
        return;
    }
    if(!strcmp(what, "add")) {
        char *link = args;
        while(*link == ' ') link++;
        lz_chan_added_t got = { 0 };          /* without a link nobody fills it */
        lz_chan_result_t r = *link ? lz_chan_add_link(link, &got) : LZ_CHAN_BAD_LINK;
        wipe(link, strlen(link));
        if(r != LZ_CHAN_OK) snprintf(line, sizeof line, "[err] %s", lz_chan_result_text(r));
        else snprintf(line, sizeof line, "[ok] %d channel%s added", got.added, got.added == 1 ? "" : "s");
        print(line);
        if(!got.other_radio) return;
        if(got.preset < 0) { print("that mesh has radio settings this device does not have: it is not heard"); return; }
        snprintf(line, sizeof line, "that mesh is not heard until you type: mt preset %s", mt_preset_by(got.preset)->name);
        if(got.slot) snprintf(line + strlen(line), sizeof line - strlen(line), ", then: mt slot %d", got.slot);
        print(line);
        return;
    }
    if(!strcmp(what, "remove")) {
        const char *w = word(&args);
        char *end;
        long n = strtol(w, &end, 10);
        const mt_channel_t *c = *w && !*end && n > 0 && n < MT_CHANNELS ? mt_channel_get((int)n) : NULL;
        lz_chan_result_t r = c ? lz_chan_leave(c->id) : LZ_CHAN_NONE;
        if(r == LZ_CHAN_OK) snprintf(line, sizeof line, "[ok] channel %ld removed", n);
        else snprintf(line, sizeof line, "[err] %s", *w && !*end && n == 0 ? "the public channel stays" : lz_chan_result_text(r));
        print(line);
        return;
    }
    print("usage: mt channel [add <link> | remove <n>] | mt preset [name] | mt slot [n]");
}
