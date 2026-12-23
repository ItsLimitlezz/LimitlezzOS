/* debug_trace: implementation — see debug_trace.h for the contract. */
#include "debug_trace.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>

/* ---- state ------------------------------------------------------------- */

static lz_dbg_sink_fn  g_sink  = NULL;
static lz_dbg_clock_fn g_clock = NULL;
static uint32_t        g_mask  = LZ_DBG_ERR | LZ_DBG_SYS;   /* default */
static lz_dbg_sink_fn  g_tap   = NULL;
static const char     *g_src   = "?";

static char g_ring[LZ_DBG_RING_LINES][LZ_DBG_LINE_MAX];
static int  g_head;    /* next write slot (oldest kept line while full) */
static int  g_count;   /* lines kept, <= LZ_DBG_RING_LINES */

/* ---- init / mask ------------------------------------------------------- */

void lz_dbg_init(lz_dbg_sink_fn sink, lz_dbg_clock_fn clock)
{
    g_sink  = sink;    /* either may be NULL: NULL clock = time 0 */
    g_clock = clock;
}

void lz_dbg_set_mask(uint32_t mask)
{
    g_mask = (mask & (uint32_t)LZ_DBG_ALL) | LZ_DBG_ERR;
}

uint32_t lz_dbg_mask(void)
{
    return g_mask;
}

bool lz_dbg_on(uint32_t cat)
{
    return (g_mask & cat) != 0;
}

/* ---- logging ----------------------------------------------------------- */

static const char *tag_for(uint32_t cat)
{
    switch(cat) {
        case LZ_DBG_UI:    return "UI  ";
        case LZ_DBG_INPUT: return "KEY ";
        case LZ_DBG_RADIO: return "RF  ";
        case LZ_DBG_PERF:  return "PERF";
        case LZ_DBG_MEM:   return "MEM ";
        case LZ_DBG_ERR:   return "ERR ";
        case LZ_DBG_SYS:   return "SYS ";
        default:           return "??? ";
    }
}

void lz_dbg_log(uint32_t cat, const char *tag, const char *fmt, ...)
{
    char line[LZ_DBG_LINE_MAX];
    va_list ap;

    uint32_t ms = g_clock ? g_clock() : 0;
    const char *t = tag ? tag : tag_for(cat);
    int n = snprintf(line, sizeof line, "%lu %s ", (unsigned long)ms, t);
    if(n < 0) n = 0;
    if((size_t)n >= sizeof line) n = (int)sizeof line - 1;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);

    /* ring: always recorded, overwrite oldest when full */
    strncpy(g_ring[g_head], line, LZ_DBG_LINE_MAX - 1);
    g_ring[g_head][LZ_DBG_LINE_MAX - 1] = '\0';
    g_head = (g_head + 1) % LZ_DBG_RING_LINES;
    if(g_count < LZ_DBG_RING_LINES) g_count++;

    /* sink: only when the category is on */
    if(g_sink && (g_mask & cat) != 0) g_sink(line);
    if(g_tap) g_tap(line);
}

void lz_dbg_raw(const char *line)
{
    if(g_sink && line) g_sink(line);
}

void lz_ui_out_of_memory(void);          /* LV_ASSERT_HANDLER, see lz_tick.h */
void lz_ui_out_of_memory(void)
{
    lz_dbg_log(LZ_DBG_ERR, NULL, "ui memory full, restarting");
    abort();                             /* the T-Deck reboots; 'dbg last' tells what was open */
}

void lz_dbg_set_tap(lz_dbg_sink_fn fn) { g_tap = fn; }

void lz_dbg_set_input_src(const char *src) { g_src = src ? src : "?"; }

const char *lz_dbg_input_src(void) { return g_src; }

/* ---- ring access ------------------------------------------------------- */

int lz_dbg_ring_count(void)
{
    return g_count;
}

const char *lz_dbg_ring_line(int i)
{
    if(i < 0 || i >= g_count) return NULL;
    int start = (g_head - g_count + LZ_DBG_RING_LINES) % LZ_DBG_RING_LINES;
    return g_ring[(start + i) % LZ_DBG_RING_LINES];
}

void lz_dbg_ring_clear(void)
{
    g_head = 0;
    g_count = 0;
}

/* ---- mask <-> words ---------------------------------------------------- */

static int word_eq(const char *s, size_t n, const char *w)
{
    size_t i = 0;
    while(i < n) {
        if(tolower((unsigned char)s[i]) != w[i]) return 0;
        i++;
    }
    return w[i] == '\0';
}

long lz_dbg_parse_mask(const char *words)
{
    uint32_t m = 0;
    const char *p = words;
    if(!p) return 0;

    while(*p) {
        while(*p == ' ' || *p == ',') p++;
        if(!*p) break;
        const char *s = p;
        while(*p && *p != ' ' && *p != ',') p++;
        size_t len = (size_t)(p - s);

        if      (word_eq(s, len, "ui"))    m |= LZ_DBG_UI;
        else if (word_eq(s, len, "input")) m |= LZ_DBG_INPUT;
        else if (word_eq(s, len, "radio")) m |= LZ_DBG_RADIO;
        else if (word_eq(s, len, "perf"))  m |= LZ_DBG_PERF;
        else if (word_eq(s, len, "mem"))   m |= LZ_DBG_MEM;
        else if (word_eq(s, len, "err"))   m |= LZ_DBG_ERR;
        else if (word_eq(s, len, "sys"))   m |= LZ_DBG_SYS;
        else if (word_eq(s, len, "all"))   m |= LZ_DBG_ALL;
        else if (word_eq(s, len, "none"))  m |= 0u;
        else return -1;
    }
    return (long)m;
}

const char *lz_dbg_mask_str(uint32_t mask, char *out, size_t cap)
{
    static const struct { uint32_t bit; const char *name; } names[] = {
        { LZ_DBG_UI,    "ui"    },
        { LZ_DBG_INPUT, "input" },
        { LZ_DBG_RADIO, "radio" },
        { LZ_DBG_PERF,  "perf"  },
        { LZ_DBG_MEM,   "mem"   },
        { LZ_DBG_ERR,   "err"   },
        { LZ_DBG_SYS,   "sys"   },
    };
    char buf[64];
    int n = 0;
    for(size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if(mask & names[i].bit) {
            int w = snprintf(buf + n, sizeof buf - (size_t)n, n ? " %s" : "%s", names[i].name);
            if(w < 0 || (size_t)n + (size_t)w >= sizeof buf) break;
            n += w;
        }
    }
    if(!n) snprintf(buf, sizeof buf, "none");
    if(out && cap) snprintf(out, cap, "%s", buf);
    return out;
}

/* ---- selftest ---------------------------------------------------------- */

static char  st_last[LZ_DBG_LINE_MAX];
static int   st_calls;

static void st_sink(const char *line)
{
    strncpy(st_last, line, sizeof st_last - 1);
    st_last[sizeof st_last - 1] = '\0';
    st_calls++;
}

static uint32_t st_clock(void) { return 1234; }

int lz_dbg_selftest(char *err, int cap)
{
    lz_dbg_sink_fn  sv_sink  = g_sink;
    lz_dbg_clock_fn sv_clock = g_clock;
    uint32_t        sv_mask  = g_mask;
    int fails = 0;

#define ST(cond, msg) do { \
        if(!(cond)) { \
            fails++; \
            if(err && cap > 0) snprintf(err, (size_t)cap, "%s", (msg)); \
        } \
    } while(0)

    st_last[0] = '\0';
    st_calls = 0;
    lz_dbg_init(st_sink, st_clock);
    lz_dbg_set_mask(LZ_DBG_UI);
    ST(g_mask == (LZ_DBG_UI | LZ_DBG_ERR), "mask: ERR forced on");

    lz_dbg_log(LZ_DBG_UI, NULL, "hello %d", 7);
    ST(st_calls == 1, "sink: not called once for enabled UI log");
    ST(strcmp(st_last, "1234 UI   hello 7") == 0, "sink: wrong line format");

    int c0 = lz_dbg_ring_count();
    lz_dbg_log(LZ_DBG_RADIO, NULL, "x");
    ST(st_calls == 1, "sink: called for disabled RADIO log");
    ST(lz_dbg_ring_count() == (c0 < LZ_DBG_RING_LINES ? c0 + 1 : c0), "ring: disabled line not recorded");

    lz_dbg_log(LZ_DBG_ERR, NULL, "boom");
    ST(st_calls == 2, "sink: ERR not always on");

    for(int i = 1; i <= LZ_DBG_RING_LINES + 5; i++)
        lz_dbg_log(LZ_DBG_UI, NULL, "fill %d", i);
    ST(lz_dbg_ring_count() == LZ_DBG_RING_LINES, "ring: overflow did not cap at RING_LINES");
    char expect[LZ_DBG_LINE_MAX];
    snprintf(expect, sizeof expect, "1234 UI   fill %d", LZ_DBG_RING_LINES + 5);
    const char *newest = lz_dbg_ring_line(LZ_DBG_RING_LINES - 1);
    ST(newest && strcmp(newest, expect) == 0, "ring: last slot is not the newest line");

    ST(lz_dbg_parse_mask("ui RADIO,mem") == (long)(LZ_DBG_UI | LZ_DBG_RADIO | LZ_DBG_MEM),
       "parse: mixed-case comma-separated words");
    ST(lz_dbg_parse_mask("bogus") == -1, "parse: unknown word must return -1");
    ST(lz_dbg_parse_mask("all") == (long)LZ_DBG_ALL, "parse: 'all'");
    ST(lz_dbg_parse_mask("") == 0, "parse: empty string -> 0");

    char ms[40];
    lz_dbg_mask_str(LZ_DBG_UI | LZ_DBG_PERF, ms, sizeof ms);
    ST(strcmp(ms, "ui perf") == 0, "mask_str: wrong joined names");

    {   /* tap sees disabled lines too; raw skips ring and mask */
        lz_dbg_sink_fn sv_tap = g_tap;
        int calls0 = st_calls, ring0 = lz_dbg_ring_count();
        lz_dbg_set_tap(st_sink);
        lz_dbg_set_mask(0);
        lz_dbg_log(LZ_DBG_RADIO, NULL, "tapped");
        ST(st_calls == calls0 + 1 && strcmp(st_last, "1234 RF   tapped") == 0, "tap: not called for a disabled line");
        lz_dbg_set_tap(sv_tap);
        lz_dbg_raw("raw line");
        ST(st_calls == calls0 + 2 && strcmp(st_last, "raw line") == 0 && lz_dbg_ring_count() == ring0,
           "raw: must reach the sink and skip the ring");
    }

    lz_dbg_init(sv_sink, sv_clock);
    lz_dbg_set_mask(sv_mask);
    lz_dbg_ring_clear();
    return fails ? 1 : 0;
#undef ST
}