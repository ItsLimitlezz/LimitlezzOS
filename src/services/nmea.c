/** NMEA 0183 — see nmea.h. */
#include "nmea.h"
#include <string.h>

void nmea_init(nmea_t *p) { memset(p, 0, sizeof *p); }

static int hex(char c)
{
    if(c >= '0' && c <= '9') return c - '0';
    c &= ~0x20;
    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* field k of the sentence ("" when it is missing), ends at ',' or the end */
static const char *field(const char *s, int k)
{
    while(k && *s) if(*s++ == ',') k--;
    return k ? "" : s;
}

static bool end(char c) { return !c || c == ','; }

/* "4722.6140" + "N": whole numbers all the way, a float has too few digits */
static bool degrees(const char *v, const char *half, int max, char pos, char neg, int32_t *out)
{
    int64_t whole = 0, part = 0, unit = 1;
    int n = 0;
    for(; *v >= '0' && *v <= '9'; v++, n++) whole = whole * 10 + (*v - '0');
    if(n < 3 || n > 5) return false;
    if(*v == '.') for(v++; *v >= '0' && *v <= '9'; v++) if(unit < 10000000) { part = part * 10 + (*v - '0'); unit *= 10; }
    if(!end(*v) || (*half != pos && *half != neg)) return false;
    int64_t deg = whole / 100, min = whole % 100;
    if(min >= 60) return false;
    int64_t r = deg * 10000000 + ((min * unit + part) * 10000000 + 30 * unit) / (60 * unit);
    if(r > (int64_t)max * 10000000) return false;
    *out = (int32_t)(*half == neg ? -r : r);
    return true;
}

static bool number(const char *v, int32_t *out)            /* "-12.6" rounded */
{
    bool neg = *v == '-';
    if(neg) v++;
    int32_t r = 0;
    int n = 0;
    for(; *v >= '0' && *v <= '9' && n < 7; v++, n++) r = r * 10 + (*v - '0');
    if(!n) return false;
    if(*v == '.') {
        v++;
        if(*v >= '5' && *v <= '9') r++;
        while(*v >= '0' && *v <= '9') v++;
    }
    if(!end(*v)) return false;
    *out = neg ? -r : r;
    return true;
}

static bool sentence(nmea_t *p)
{
    char *s = p->line;                                      /* without $; the talker (GP, GN, BD, ...) does not matter */
    char *star = strrchr(s, '*');
    int hi, lo;
    if(!star || star - s < 6 || (hi = hex(star[1])) < 0 || (lo = hex(star[2])) < 0 || star[3]) return false;
    uint8_t sum = 0;
    for(const char *c = s; c < star; c++) sum ^= (uint8_t)*c;
    if(sum != (hi << 4 | lo)) return false;
    *star = 0;
    p->good++;
    nmea_fix_t f;
    memset(&f, 0, sizeof f);
    if(!strncmp(s + 2, "GGA,", 4)) {
        p->gga = true;
        char q = *field(s, 6);
        int32_t sats = 0;
        number(field(s, 7), &sats);
        f.sats = (int)sats;
        /* 1-5: a real one. 6 is estimated, 7 typed in, 8 made up */
        f.fix = q >= '1' && q <= '5' && degrees(field(s, 2), field(s, 3), 90, 'N', 'S', &f.lat_i) &&
                degrees(field(s, 4), field(s, 5), 180, 'E', 'W', &f.lon_i);
        f.has_alt = f.fix && number(field(s, 9), &f.alt_m);
    } else if(!strncmp(s + 2, "RMC,", 4) && !p->gga) {
        f.fix = *field(s, 2) == 'A' && degrees(field(s, 3), field(s, 4), 90, 'N', 'S', &f.lat_i) &&
                degrees(field(s, 5), field(s, 6), 180, 'E', 'W', &f.lon_i);
    } else return false;
    if(f.fix && !f.lat_i && !f.lon_i) f.fix = false;
    if(!f.fix) f.lat_i = f.lon_i = 0;
    p->now = f;
    return true;
}

bool nmea_byte(nmea_t *p, uint8_t c)
{
    if(c == '$') { p->in = true; p->n = 0; return false; }
    if(!p->in) return false;
    if(c == '\r' || c == '\n') {
        p->in = false;
        p->line[p->n] = 0;
        bool news = sentence(p);
        memset(p->line, 0, sizeof p->line);
        return news;
    }
    if(c < 32 || c > 126 || p->n >= sizeof p->line - 1) { p->in = false; return false; }   /* not text: wait for the next */
    p->line[p->n++] = (char)c;
    return false;
}
