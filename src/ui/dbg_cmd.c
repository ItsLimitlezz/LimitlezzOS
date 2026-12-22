/* dbg_cmd: the `dbg ...` command, shared by the T-Deck's serial console and the
 * simulator. Everything is printed through the trace's own output. */
#include "ui_debug.h"
#include "../services/debug_trace.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* only the device keeps breadcrumbs across a reset */
__attribute__((weak)) void lz_dbg_crash_dump(void) { lz_dbg_raw("[--] crash breadcrumbs not available"); }

static void out(const char *fmt, ...)
{
    char b[LZ_DBG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    lz_dbg_raw(b);
}

/* "word" or "word rest": returns rest (maybe ""), or NULL if it's another word */
static const char *arg_of(const char *s, const char *word)
{
    size_t n = strlen(word);
    if(strncmp(s, word, n) || (s[n] && s[n] != ' ')) return NULL;
    s += n;
    while(*s == ' ') s++;
    return s;
}

static void usage(void)
{
    out("usage: dbg on|off <cats> | all | none | dump | clear | screen | hud [on|off] | last");
    out("cats: ui input radio perf mem err sys all");
}

void lz_dbg_command(const char *args)
{
    char m[64];
    const char *w;
    if(!*args) {
        out("debug: %s  (ring %d/%d)", lz_dbg_mask_str(lz_dbg_mask(), m, sizeof m), lz_dbg_ring_count(), LZ_DBG_RING_LINES);
        usage();
        return;
    }
    bool on = (w = arg_of(args, "on")) != NULL;
    if(on || (w = arg_of(args, "off")) != NULL) {
        long bits = lz_dbg_parse_mask(w);
        if(bits < 0) { out("[err] unknown category in '%s'", w); usage(); return; }
        lz_dbg_set_mask(on ? lz_dbg_mask() | (uint32_t)bits : lz_dbg_mask() & ~(uint32_t)bits);
    }
    else if(arg_of(args, "all"))  lz_dbg_set_mask(LZ_DBG_ALL);
    else if(arg_of(args, "none")) lz_dbg_set_mask(0);
    else if(arg_of(args, "dump")) {
        int n = lz_dbg_ring_count();
        for(int i = 0; i < n; i++) lz_dbg_raw(lz_dbg_ring_line(i));
        out("(%d lines)", n);
        return;
    }
    else if(arg_of(args, "clear"))  { lz_dbg_ring_clear(); out("[ok] debug ring cleared"); return; }
    else if(arg_of(args, "screen")) { lz_dbg_screen_dump(); return; }
    else if(arg_of(args, "last"))   { lz_dbg_crash_dump(); return; }
    else if((w = arg_of(args, "hud")) != NULL) {
        if(!strcmp(w, "on") || !strcmp(w, "off")) lz_dbg_hud_set(!strcmp(w, "on"));
        else if(*w) { usage(); return; }
        out("hud: %s", lz_dbg_hud_on() ? "on" : "off");
        return;
    }
    else { usage(); return; }
    out("debug: %s", lz_dbg_mask_str(lz_dbg_mask(), m, sizeof m));
}
