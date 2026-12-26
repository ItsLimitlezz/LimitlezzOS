/**
 * Persistent message store — long-term chat history that stays fast.
 *
 * Layout (under the data dir; SD card on the T-Deck, ./lzdata in the sim):
 *   threads.idx        one line per thread (tiny, rewritten atomically)
 *   m_<addr>.log       per-conversation append-only binary log
 *   nodes.db           one line per heard node (rewritten on change)
 *
 * Design: appends are O(1) — a message write touches one file, once. The
 * UI never reads whole histories: opening a conversation streams the file
 * once and keeps only the last LZ_TAIL_MAX messages in a ring. The thread
 * index carries everything list screens need (last line, unread, time) so
 * the Messages screen renders without opening any log.
 *
 * Uses POSIX stdio so the exact same code runs in the simulator and on
 * ESP32 (Arduino mounts SD/LittleFS onto the VFS). datadir == NULL keeps
 * everything RAM-only.
 */
#include "mesh.h"
#include "mt_preset.h"
#include "mc_crypto.h"
#include "debug_trace.h"
#include "cold_mem.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <time.h>
#include <sys/stat.h>
#ifdef LZ_TARGET_TDECK
#include "esp_system.h"
#include "esp_heap_caps.h"
#endif
#ifdef _WIN32
#include <direct.h>
#else
#include <unistd.h>
#endif
#ifdef LZ_TARGET_SIM
#define CF_REPLACE
#include "../../sim/card_fault.h"      /* a card that fails on demand, for the selftest */
#endif
#ifdef _WIN32
#define mkdir(p, m) _mkdir(p)
#define rmdir(p)    _rmdir(p)
#endif

#if !defined(S_IFMT) && defined(_S_IFMT)
#define S_IFMT _S_IFMT
#endif
#if !defined(S_IFDIR) && defined(_S_IFDIR)
#define S_IFDIR _S_IFDIR
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#endif

static char g_dir[96];
static char g_appfs_dir[96];
static bool g_persist;
static bool g_scan_io_err;     /* the last look for apps met something that cannot be read */
static FILE *g_nodes_f;        /* nodes.db.tmp while a sliced save is running */
static int   g_nodes_i;        /* next node to write */

/* file name without its folder, for debug log lines */
static const char *dbg_base(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static bool path_is_dir(const char *path);
extern uint32_t lz_tick_ms(void);

/* the cached app list: look again; it matches the card; something could not be read */
enum { SCAN_NONE, SCAN_GOOD, SCAN_PART };
static int g_scan;

/* Forget the cached app list: call from everything that changes an apps folder. Any task. */
void lz_store_apps_changed(void) { __atomic_store_n(&g_scan, SCAN_NONE, __ATOMIC_RELAXED); }

/* ---- files that could not be read ----
 * A file that is there but was not read, or only in part, is held: nothing is
 * saved over it until a later load got all of it. Whoever loads it then has to
 * bring in what changed meanwhile, see lz_svc_storage_retry(). */
static unsigned g_held, g_damaged;     /* LZ_FILE_* */
static bool     g_aside;               /* a damaged file was found and is kept */

unsigned lz_store_held(void) { return g_held; }

/* Flash remembers that name and keys are on a card (LZ_FILE_*). Without one at the
 * start they are held as well: a new key under the same node number would lock the
 * user out of private messages with everyone who knows the old one. */
#define ON_CARD (LZ_FILE_IDENTITY | LZ_FILE_MC_KEY | LZ_FILE_MT_KEY)
static unsigned g_on_card;

static void on_card(unsigned file)
{
    unsigned now = g_on_card | (file & ON_CARD);
    if(now == g_on_card) return;
    g_on_card = now;
    lz_on_card_flash_save(now);
}

void lz_store_hold(unsigned file, bool on, const char *name)
{
    if(on && !(g_held & file)) lz_dbg_log(LZ_DBG_ERR, NULL, "store: %s cannot be read, it will not be replaced", name);
    if(!on && (g_held & file)) lz_dbg_log(LZ_DBG_SYS, NULL, "store: %s can be read again", name);
    g_held = on ? g_held | file : g_held & ~file;
}

/* the next save keeps the file that is there now as <name>.bad */
void lz_store_damaged(unsigned file, const char *name)
{
    if(!(g_damaged & file)) lz_dbg_log(LZ_DBG_ERR, NULL, "store: %s is damaged", name);
    g_damaged |= file;
    g_aside = true;
}

bool lz_store_aside_note(bool clear)
{
    bool was = g_aside;
    if(clear) g_aside = false;
    return was;
}

/* after a failed open: really no such file? Without a card everything is missing. */
static bool not_there(void) { return errno == ENOENT && lz_store_card_state() == LZ_CARD_OK; }

static void nodes_write_abort(void)
{
    if(g_nodes_f) fclose(g_nodes_f);        /* nodes.db is untouched; the .tmp is rewritten */
    g_nodes_f = NULL;
}

/* ---- files that stay open longer than one call ----
 * Starting the card again frees all that FatFs has: a file that is open then leads into
 * lost memory. What runs in loop() opens and closes its files within one call, and the
 * restart runs there too. Two do not: the installer's task, and the file that an app reads
 * or saves over several passes of loop(). They and the restart exclude each other here, in
 * one step: a look first and the restart after it would leave a gap. */
static int g_card_users;       /* -1 = the card is being started again */

bool lz_card_use(void)
{
    int n = __atomic_load_n(&g_card_users, __ATOMIC_RELAXED);
    while(n >= 0 && !__atomic_compare_exchange_n(&g_card_users, &n, n + 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {}
    return n >= 0;
}

void lz_card_done(void) { __atomic_sub_fetch(&g_card_users, 1, __ATOMIC_RELEASE); }
bool lz_card_in_use(void) { return __atomic_load_n(&g_card_users, __ATOMIC_RELAXED) != 0; }

/* Slower if that is possible. Ends a save of nodes.db that is running. */
int lz_store_card_again(void)
{
    int none = 0;
    if(!__atomic_compare_exchange_n(&g_card_users, &none, -1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return -1;
    nodes_write_abort();
    bool ok = lz_store_card_restart();
    if(ok) lz_store_apps_changed();
    __atomic_store_n(&g_card_users, 0, __ATOMIC_RELEASE);
    return ok;
}

/* <name>.bad, .bad1 ... .bad9: never over an earlier one. false = still in its place */
static bool move_aside(const char *path)
{
    char bad[180];
    struct stat st;
    for(int i = 0; i < 10; i++) {
        int n = snprintf(bad, sizeof bad, "%s.bad", path);
        if(i) snprintf(bad + n, sizeof bad - n, "%d", i);
        if(stat(bad, &st) == 0) continue;
        if(!not_there() || rename(path, bad) != 0) return false;
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: %s kept as %s", dbg_base(path), dbg_base(bad));
        return true;
    }
    return false;
}

static bool aside_full(const char *path)
{
    char bad[180];
    struct stat st;
    snprintf(bad, sizeof bad, "%s.bad9", path);
    return stat(bad, &st) == 0;
}

/* a damaged file; an empty one is not worth keeping, nor is the eleventh */
static void set_aside(const char *path)
{
    struct stat st;
    g_aside = true;
    if(stat(path, &st) != 0) return;
    if(st.st_size == 0 || (!move_aside(path) && aside_full(path))) remove(path);
}

static const struct { unsigned file; const char *name; } FILES[] = {
    { LZ_FILE_SETTINGS, "settings.cfg" }, { LZ_FILE_IDENTITY, "identity.txt" }, { LZ_FILE_MC_KEY, "mc_id.txt" },
    { LZ_FILE_MT_KEY, "mt_pki.txt" }, { LZ_FILE_THREADS, "threads.idx" }, { LZ_FILE_NODES, "nodes.db" },
    { LZ_FILE_HOME, "home.cfg" }, { LZ_FILE_CHANNELS, "mt_chan.cfg" }, { LZ_FILE_CHATS, "mt_chats.idx" },
    { LZ_FILE_POSITION, "mt_pos.cfg" },
};

const char *lz_store_file_name(unsigned file)
{
    for(size_t i = 0; i < sizeof FILES / sizeof FILES[0]; i++) if(FILES[i].file == file) return FILES[i].name;
    return "";
}

/* The user gives up on held files: they are renamed, nothing is deleted. */
bool lz_store_give_up(unsigned files)
{
    files &= g_held;
    if(!g_persist) {                     /* no card at the start: go on without what is on it */
        g_on_card &= ~files;
        lz_on_card_flash_save(g_on_card);
        g_held &= ~files;
        return true;
    }
    if(files & LZ_FILE_NODES) nodes_write_abort();
    bool ok = true;
    for(size_t i = 0; i < sizeof FILES / sizeof FILES[0]; i++) {
        if(!(files & FILES[i].file)) continue;
        bool moved = true;
        for(int t = 0; t < 2 && moved; t++) {          /* its .tmp too: it would take the place again */
            char path[140];
            struct stat st;
            snprintf(path, sizeof path, "%s/%s%s", g_dir, FILES[i].name, t ? ".tmp" : "");
            moved = stat(path, &st) == 0 ? move_aside(path) : not_there();
        }
        if(moved) g_held &= ~FILES[i].file;
        else {
            ok = false;
            lz_dbg_log(LZ_DBG_ERR, NULL, "store: %s cannot be renamed", FILES[i].name);
        }
    }
    return ok;
}

/* Before writing <path>.tmp: is that the only good copy? Then it goes into place
 * first, or nothing is saved now. */
static FILE *save_begin(const char *tmp, const char *path)
{
    struct stat st;
    bool ok = stat(path, &st) == 0;
    if(!ok && not_there()) ok = stat(tmp, &st) == 0 ? rename(tmp, path) == 0 : not_there();
    FILE *f = ok ? fopen(tmp, "wb") : NULL;
    if(!f) lz_dbg_log(LZ_DBG_ERR, NULL, ok ? "store: open failed %s" : "store: %s may be the only copy, not replaced", dbg_base(tmp));
    return f;
}

/* Swap a finished .tmp in. A failed write (card full) keeps the old file. */
static bool commit_tmp(FILE *f, const char *tmp, const char *path, unsigned file)
{
    bool ok = !ferror(f);
    if(fclose(f) != 0) ok = false;
    if(!ok) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: write failed %s", dbg_base(tmp));
        remove(tmp);
        return false;
    }
    if(g_damaged & file) set_aside(path);
    else remove(path);
    if(rename(tmp, path) != 0) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: rename failed %s", dbg_base(tmp));
        return false;
    }
    g_damaged &= ~file;
    return true;
}

/* Power lost between that remove and rename leaves only a complete .tmp. Put it
 * in place first: the next save starts by overwriting the .tmp. */
static FILE *open_or_tmp(const char *path, bool *failed)      /* failed: NULL is not "no such file" */
{
    FILE *f = fopen(path, "r");
    *failed = !f && !not_there();
    if(f || *failed) return f;                 /* a .tmp may be older than a file that is there */
    char tmp[180];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = fopen(tmp, "r");
    *failed = !f && !not_there();
    if(!f) return NULL;
    fclose(f);
    f = fopen(rename(tmp, path) == 0 ? path : tmp, "r");
    *failed = !f;
    return f;
}

/* ---- one-line files: settings, identity, keys, PIN verifier ----
 * At any moment at least one good copy is on the card, as the file or as its
 * .tmp. A damaged one is kept as <name>.bad. */
#define LZ_LINE_MAX 180
typedef bool (*lz_line_fn)(const char *line, void *out);   /* parse; out may be NULL */
/* ERROR = there, but the card fails. ODD = of no use, but an older version may have
 * written it like that: not damaged */
enum { LINE_NONE, LINE_BAD, LINE_ODD, LINE_GOOD, LINE_ERROR };
static bool identity_parse(const char *line, void *out);

#ifndef LZ_TARGET_TDECK
int lz_store_test_cut;         /* selftest: "power fails" at the n-th step of a save, 0 = never */
static bool power_cut(void) { return lz_store_test_cut > 0 && --lz_store_test_cut == 0; }
#else
static inline bool power_cut(void) { return false; }
#endif

/* The channel table is longer than the other lines. The loop task has no stack for that. */
#define LZ_WIDE_MAX 640
static char      *g_wide;                    /* two lines, kept once it was needed */
static lz_line_fn g_wide_parse;

static char *line_buf(lz_line_fn parse, int which, char *small, int *cap)
{
    bool wide = g_wide && parse == g_wide_parse;
    *cap = wide ? LZ_WIDE_MAX : LZ_LINE_MAX;
    return wide ? g_wide + which * LZ_WIDE_MAX : small;
}

static int line_read(const char *path, bool is_tmp, lz_line_fn parse, void *out)
{
    FILE *f = fopen(path, "r");
    if(!f) return not_there() ? LINE_NONE : LINE_ERROR;
    char small[LZ_LINE_MAX];
    int cap;
    char *line = line_buf(parse, 0, small, &cap);
    bool ok = fgets(line, cap, f) != NULL, failed = ferror(f) != 0;
    fclose(f);
    if(failed) return LINE_ERROR;                      /* also with half a line in hand */
    if(!ok) return LINE_BAD;
    size_t n = strcspn(line, "\r\n");
    bool whole = line[n] != 0;
    if(is_tmp && !whole) return LINE_BAD;              /* cut off while it was written */
    line[n] = 0;
    if(parse(line, out)) return LINE_GOOD;
    return whole && parse == identity_parse ? LINE_ODD : LINE_BAD;    /* a name with a line break, or none */
}

/* Read <name>; if it is missing or damaged but its .tmp is whole, a save was
 * interrupted: finish it. */
static int line_load(const char *name, lz_line_fn parse, void *out)
{
    if(!g_persist) return LINE_NONE;
    char path[128], tmp[132];
    snprintf(path, sizeof path, "%s/%s", g_dir, name);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int st = line_read(path, false, parse, out);
    if(st == LINE_GOOD || st == LINE_ERROR) return st;
    int st2 = line_read(tmp, true, parse, out);
    if(st2 == LINE_ERROR) return LINE_ERROR;           /* it may be the only good copy */
    if(st2 != LINE_GOOD) return st;
    if(st == LINE_BAD) set_aside(path);
    if(st == LINE_ODD) remove(path);
    if(rename(tmp, path) != 0) lz_dbg_log(LZ_DBG_ERR, NULL, "store: rename failed %s", dbg_base(tmp));
    else                       lz_dbg_log(LZ_DBG_SYS, NULL, "store: finished an interrupted save of %s", name);
    return LINE_GOOD;
}

static bool line_get(unsigned file, const char *name, lz_line_fn parse, void *out)
{
    if(!g_persist) return false;
    int st = line_load(name, parse, out);
    lz_store_hold(file, st == LINE_ERROR, name);
    if(st == LINE_GOOD) on_card(file);
    if(st == LINE_BAD) g_aside = true;                 /* line_save() keeps it */
    return st == LINE_GOOD;
}

/* `text` ends with a newline. The old file goes only after the new one was
 * written, closed and read back. */
static bool line_save(unsigned file, const char *name, const char *text, lz_line_fn parse)
{
    if(!g_persist || (g_held & file)) return false;
    char path[128], tmp[132], small[LZ_LINE_MAX];
    int cap;
    char *back = line_buf(parse, 1, small, &cap);
    snprintf(path, sizeof path, "%s/%s", g_dir, name);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    /* finish an interrupted save first: its .tmp may be the only good copy. And a
     * file that cannot be read right now may be fine: leave it alone */
    if(line_load(name, parse, NULL) == LINE_ERROR) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: %s cannot be read, not replaced", name);
        return false;
    }
    if(line_read(path, false, parse, NULL) != LINE_GOOD && line_read(tmp, true, parse, NULL) == LINE_GOOD) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: %s is the only copy, not replaced", dbg_base(tmp));
        return false;
    }

    FILE *f = fopen(tmp, "w");
    if(!f) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: open failed %s", dbg_base(tmp));
        return false;
    }
    if(power_cut()) { fclose(f); return false; }
    size_t len = strlen(text), half = len / 2;
    bool ok = fwrite(text, 1, half, f) == half;
    if(power_cut()) { fclose(f); return false; }
    ok = fwrite(text + half, 1, len - half, f) == len - half && ok;
    ok = !ferror(f) && ok;
    if(fclose(f) != 0) ok = false;
    if(power_cut()) return false;
    f = ok ? fopen(tmp, "r") : NULL;
    ok = f && fgets(back, cap, f) && strcmp(back, text) == 0;
    if(f) fclose(f);
    if(!ok) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: write failed %s", dbg_base(tmp));
        remove(tmp);
        return false;
    }
    if(line_read(path, false, parse, NULL) == LINE_BAD) set_aside(path);
    else remove(path);
    if(power_cut()) return false;
    if(rename(tmp, path) != 0) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: rename failed %s", dbg_base(tmp));
        return false;                                  /* the .tmp is good: the next load uses it */
    }
    on_card(file);
    return true;
}

/* ---- messages that the card has not taken ----
 * It is out, dead or full: they wait here, in the order they came, until it works again.
 * Nothing overtakes a message of the same chat, but one bad log holds up no other chat. */
#define UNSAVED_MAX 200                     /* 48 KB */
typedef struct {
    char addr[16];
    long was;                               /* length of the log before the try that failed, -1 = unknown */
    lz_msg_rt m;
} unsaved_t;
static unsaved_t *g_unsaved;
static int g_unsaved_n, g_unsaved_i;        /* i: the next one to try */

/* ---- where to start reading a chat log ----
 * Logs only ever grow, so an offset that was a record boundary stays one. These
 * RAM hints spare re-reading a whole history to open a chat or mark one DM. */
#define LZ_LOG_NAME 24
static struct { char name[LZ_LOG_NAME]; long off; } g_tail_hint[LZ_MAX_THREADS];
static struct { char name[LZ_LOG_NAME]; long off; uint32_t pkt_id; } g_sent_hint[16];
static int g_sent_hint_head;

static long *tail_hint(const char *name)        /* slot for this log, NULL = none free */
{
    for(int i = 0; i < LZ_MAX_THREADS; i++) {
        if(!g_tail_hint[i].name[0]) snprintf(g_tail_hint[i].name, LZ_LOG_NAME, "%s", name);
        if(strcmp(g_tail_hint[i].name, name) == 0) return &g_tail_hint[i].off;
    }
    return NULL;
}

static long sent_hint(const char *name, uint32_t pkt_id)      /* -1 = unknown */
{
    for(int i = 0; i < 16; i++)
        if(g_sent_hint[i].pkt_id == pkt_id && strcmp(g_sent_hint[i].name, name) == 0)
            return g_sent_hint[i].off;
    return -1;
}

static void sent_hint_put(const char *name, uint32_t pkt_id, long off)
{
    if(!pkt_id || off < 0) return;
    int s = g_sent_hint_head;
    for(int i = 0; i < 16; i++)                 /* a resend renames its record */
        if(g_sent_hint[i].off == off && strcmp(g_sent_hint[i].name, name) == 0) s = i;
    if(s == g_sent_hint_head) g_sent_hint_head = (g_sent_hint_head + 1) % 16;
    snprintf(g_sent_hint[s].name, LZ_LOG_NAME, "%s", name);
    g_sent_hint[s].pkt_id = pkt_id;
    g_sent_hint[s].off = off;
}

static void log_hints_reset(void)
{
    memset(g_tail_hint, 0, sizeof g_tail_hint);
    memset(g_sent_hint, 0, sizeof g_sent_hint);
    g_sent_hint_head = 0;
}

void lz_store_init(const char *datadir)
{
    lz_store_apps_changed();
    nodes_write_abort();
    log_hints_reset();
    g_held = g_damaged = 0;
    g_unsaved_n = g_unsaved_i = 0;
    g_aside = false;
    g_persist = datadir && datadir[0];
    g_on_card = lz_on_card_flash_load() & ON_CARD;
    if(g_persist) {
        snprintf(g_dir, sizeof g_dir, "%s", datadir);
    } else if(g_on_card) {
        g_held = g_on_card;
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: no card, but name or keys are on one: no new ones are made");
    }
}

/* as a whole; single files may still be unreadable */
bool lz_store_card_works(void)
{
    struct stat st;
    return g_persist && lz_store_card_state() == LZ_CARD_OK && stat(g_dir, &st) == 0;
}

const char *lz_store_file_root(void)
{
    if(!g_persist) return NULL;
    if(strcmp(g_dir, "/sd") == 0 || strncmp(g_dir, "/sd/", 4) == 0) return "/sd";
    if(strcmp(g_dir, "/appfs") == 0 || strncmp(g_dir, "/appfs/", 7) == 0) return "/appfs";
    return g_dir;  /* simulator/local POSIX data directory */
}

void lz_store_set_appfs_root(const char *root)
{
    lz_store_apps_changed();
    if(root && root[0] && path_is_dir(root)) snprintf(g_appfs_dir, sizeof g_appfs_dir, "%s", root);
    else g_appfs_dir[0] = 0;
}

const char *lz_store_appfs_root(void)
{
    return g_appfs_dir[0] ? g_appfs_dir : NULL;
}

int lz_store_file_roots(const char **out, int cap)
{
    if(!out || cap <= 0) return 0;
    int n = 0;
    const char *root = lz_store_file_root();
    if(root && root[0]) out[n++] = root;
    if(g_appfs_dir[0] && n < cap) {
        bool dup = false;
        for(int i = 0; i < n; i++)
            if(strcmp(out[i], g_appfs_dir) == 0) dup = true;
        if(!dup) out[n++] = g_appfs_dir;
    }
    return n;
}

static void path_for(char *out, size_t n, const char *name)
{
    snprintf(out, n, "%s/%s", g_dir, name);
}

static void path_join(char *out, size_t n, const char *base, const char *name)
{
    size_t bl = strlen(base);
    snprintf(out, n, "%s%s%s", base, (bl && base[bl - 1] == '/') ? "" : "/", name);
}

static bool on_flash(const char *path)
{
    size_t n = strlen(g_appfs_dir);
    return n && strncmp(path, g_appfs_dir, n) == 0 && (path[n] == '/' || !path[n]);
}

/* After a failed call: is there really nothing at `path`? Without the card everything
 * on it is missing. */
static bool gone(const char *path)
{
    return (errno == ENOENT || errno == ENOTDIR) && (on_flash(path) || lz_store_card_state() == LZ_CARD_OK);
}

int lz_store_look(const char *path, uint32_t *size)
{
    struct stat st;
    if(size) *size = 0;
    if(stat(path, &st) != 0) return gone(path) ? LZ_AT_NOTHING : LZ_AT_ERROR;
    if(S_ISDIR(st.st_mode)) return LZ_AT_DIR;
    if(size && st.st_size > 0) *size = (unsigned long long)st.st_size > UINT32_MAX ? UINT32_MAX : (uint32_t)st.st_size;
    return LZ_AT_FILE;
}

static int  look(const char *path)         { return lz_store_look(path, NULL); }
static bool path_is_dir(const char *path)  { return look(path) == LZ_AT_DIR; }
static bool path_is_file(const char *path) { return look(path) == LZ_AT_FILE; }

/* true = it is there now */
static bool path_mkdir(const char *path)
{
    return path_is_dir(path) || mkdir(path, 0775) == 0 || path_is_dir(path);
}

static bool path_rmdir(const char *path) { return rmdir(path) == 0 || look(path) == LZ_AT_NOTHING; }

/* The next name in a folder. NULL = that was all, or it cannot be read (*failed) */
static struct dirent *next_name(DIR *d, bool *failed)
{
    for(;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if(!e) { *failed = errno != 0; return NULL; }
        if(strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) return e;
    }
}

static const char CARD_ERR[] = "the SD card cannot be read";

#define LZ_APP_DATA_MAX_ENTRIES 96
#define LZ_APP_DATA_MAX_DEPTH 3

static void set_err(char *err, int err_cap, const char *msg)
{
    if(err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg);
}

#define LZ_SHA256_HEX_LEN 64

static int sha256_hex_val(char c)
{
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if(c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static bool sha256_expected_valid(const char *hex)
{
    if(!hex) return false;
    for(int i = 0; i < LZ_SHA256_HEX_LEN; i++) {
        if(sha256_hex_val(hex[i]) < 0) return false;
    }
    return hex[LZ_SHA256_HEX_LEN] == 0;
}

static void sha256_to_hex(const uint8_t digest[32], char *out, int out_cap)
{
    static const char H[] = "0123456789abcdef";
    if(!out || out_cap <= 0) return;
    out[0] = 0;
    if(out_cap < LZ_SHA256_HEX_LEN + 1) return;
    for(int i = 0; i < 32; i++) {
        out[i * 2] = H[digest[i] >> 4];
        out[i * 2 + 1] = H[digest[i] & 0x0f];
    }
    out[LZ_SHA256_HEX_LEN] = 0;
}

static bool sha256_hex_equal(const char *a, const char *b)
{
    if(!a || !b) return false;
    for(int i = 0; i < LZ_SHA256_HEX_LEN; i++) {
        if(sha256_hex_val(a[i]) != sha256_hex_val(b[i])) return false;
    }
    return a[LZ_SHA256_HEX_LEN] == 0 && b[LZ_SHA256_HEX_LEN] == 0;
}

bool lz_store_file_sha256(const char *path, char *out_hex, int out_cap,
                          char *err, int err_cap)
{
    if(out_hex && out_cap > 0) out_hex[0] = 0;
    set_err(err, err_cap, "");
    if(!out_hex || out_cap < LZ_SHA256_HEX_LEN + 1) {
        set_err(err, err_cap, "hash buffer small");
        return false;
    }
    if(!path || !path[0]) {
        set_err(err, err_cap, "missing path");
        return false;
    }

    FILE *f = fopen(path, "rb");
    if(!f) {
        set_err(err, err_cap, gone(path) ? "package missing" : CARD_ERR);
        return false;
    }

    lz_sha256_ctx ctx;
    lz_sha256_init(&ctx);
    uint8_t buf[256];
    size_t n = 0;
    while((n = fread(buf, 1, sizeof buf, f)) > 0) {
        lz_sha256_update(&ctx, buf, n);
    }
    if(ferror(f)) {
        fclose(f);
        set_err(err, err_cap, "package read failed");
        return false;
    }
    fclose(f);

    uint8_t digest[32];
    lz_sha256_final(&ctx, digest);
    sha256_to_hex(digest, out_hex, out_cap);
    return true;
}

bool lz_store_verify_file_sha256(const char *path, const char *expected_hex,
                                 char *err, int err_cap)
{
    set_err(err, err_cap, "");
    if(!sha256_expected_valid(expected_hex)) {
        set_err(err, err_cap, "bad sha256");
        return false;
    }

    char actual[LZ_SHA256_HEX_LEN + 1];
    if(!lz_store_file_sha256(path, actual, sizeof actual, err, err_cap)) return false;
    if(!sha256_hex_equal(actual, expected_hex)) {
        set_err(err, err_cap, "sha mismatch");
        return false;
    }
    return true;
}

static bool app_data_usage_walk(const char *dir, int depth, int *entries,
                                uint32_t *used, char *err, int err_cap)
{
    if(depth > LZ_APP_DATA_MAX_DEPTH) {
        set_err(err, err_cap, "data too deep");
        return false;
    }
    DIR *d = opendir(dir);
    bool failed = !d;
    struct dirent *e;
    while(d && (e = next_name(d, &failed)) != NULL) {
        if(++(*entries) > LZ_APP_DATA_MAX_ENTRIES) {
            closedir(d);
            set_err(err, err_cap, "data too many files");
            return false;
        }

        char path[160];
        uint32_t sz;
        path_join(path, sizeof path, dir, e->d_name);
        int at = lz_store_look(path, &sz);
        if(at <= LZ_AT_NOTHING) { failed = true; break; }
        if(at == LZ_AT_DIR && !app_data_usage_walk(path, depth + 1, entries, used, err, err_cap)) {
            closedir(d);
            return false;
        }
        *used = UINT32_MAX - *used < sz ? UINT32_MAX : *used + sz;
    }
    if(d) closedir(d);
    if(failed) set_err(err, err_cap, "data scan failed");
    return !failed;
}

static bool app_data_clear_walk(const char *dir, int depth, int *entries,
                                char *err, int err_cap)
{
    if(depth > LZ_APP_DATA_MAX_DEPTH) {
        set_err(err, err_cap, "data too deep");
        return false;
    }
    DIR *d = opendir(dir);
    bool failed = !d;
    struct dirent *e;
    while(d && (e = next_name(d, &failed)) != NULL) {
        if(++(*entries) > LZ_APP_DATA_MAX_ENTRIES) {
            closedir(d);
            set_err(err, err_cap, "data too many files");
            return false;
        }

        char path[160];
        path_join(path, sizeof path, dir, e->d_name);
        int at = look(path);
        if(at <= LZ_AT_NOTHING) { failed = true; break; }
        if(at == LZ_AT_DIR && !app_data_clear_walk(path, depth + 1, entries, err, err_cap)) {
            closedir(d);
            return false;
        }
        if(at == LZ_AT_DIR ? !path_rmdir(path) : remove(path) != 0) {
            closedir(d);
            set_err(err, err_cap, "data clear failed");
            return false;
        }
    }
    if(d) closedir(d);
    if(failed) set_err(err, err_cap, "data scan failed");
    return !failed;
}

/* a package (64 files, 16 folders at most) plus its data (96) */
#define LZ_APP_REMOVE_MAX_ENTRIES 256
#define LZ_APP_REMOVE_MAX_DEPTH 4

/* Called between two changes on the card. The installer runs in the background
 * and hands the shared SPI bus to the display and the radio here. */
static void (*g_breathe)(void);
void lz_store_set_breathe(void (*fn)(void)) { g_breathe = fn; }
static void breathe(void) { if(g_breathe) g_breathe(); }

static bool remove_tree_walk(const char *dir, int depth, int *entries,
                             char *err, int err_cap)
{
    breathe();
    if(depth > LZ_APP_REMOVE_MAX_DEPTH) {
        set_err(err, err_cap, "remove too deep");
        return false;
    }
    DIR *d = opendir(dir);
    bool failed = !d;
    struct dirent *e;
    while(d && (e = next_name(d, &failed)) != NULL) {
        if(++(*entries) > LZ_APP_REMOVE_MAX_ENTRIES) {
            closedir(d);
            set_err(err, err_cap, "remove too many files");
            return false;
        }
        breathe();

        char path[160];
        path_join(path, sizeof path, dir, e->d_name);
        int at = look(path);
        if(at <= LZ_AT_NOTHING) { failed = true; break; }
        if(at == LZ_AT_DIR && !remove_tree_walk(path, depth + 1, entries, err, err_cap)) {
            closedir(d);
            return false;
        }
        if(at == LZ_AT_DIR ? !path_rmdir(path) : remove(path) != 0) {
            closedir(d);
            set_err(err, err_cap, "remove failed");
            return false;
        }
    }
    if(d) closedir(d);
    if(failed) set_err(err, err_cap, "remove scan failed");
    return !failed;
}

static bool remove_tree(const char *path, char *err, int err_cap)
{
    int at = path && path[0] ? look(path) : LZ_AT_ERROR, entries = 0;
    if(at == LZ_AT_NOTHING) return true;
    if(at == LZ_AT_DIR && !remove_tree_walk(path, 0, &entries, err, err_cap)) return false;
    if(at != LZ_AT_ERROR && (at == LZ_AT_DIR ? path_rmdir(path) : remove(path) == 0)) return true;
    set_err(err, err_cap, "remove failed");
    return false;
}

/* ---- local app manifests ----
 *
 * First V0.95 app-platform increment: discover installable local app packages
 * without a VM/runtime yet. Each package is:
 *
 *   apps/<id>/manifest.json
 *   apps/<id>/<entry>
 *
 * The manifest parser intentionally accepts a tiny JSON subset so it stays
 * deterministic on ESP32: string fields, integer hue, and a bounded permissions
 * string array of the outermost object; no allocation, no recursion, and bounded
 * file size.
 */

static const char *skip_ws(const char *p)
{
    while(*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

/* A key of the outermost object. Keys further inside and text that looks like one
 * don't count; of two equal keys the last wins, as in every other JSON reader.
 * NULL = not there, or the object has no end. */
static const char *json_value_for(const char *json, const char *key)
{
    const char *p = strncmp(json, "\xEF\xBB\xBF", 3) == 0 ? json + 3 : json;     /* Windows Notepad */
    const char *found = NULL;
    size_t kl = strlen(key);
    int depth = 0;
    bool at_key = false;
    if(*(p = skip_ws(p)) != '{') return NULL;
    for(; *p; p++) {
        if(*p == '"') {
            const char *s = ++p;
            while(*p && *p != '"') p += *p == '\\' && p[1] ? 2 : 1;
            if(!*p) return NULL;
            if(at_key && (size_t)(p - s) == kl && memcmp(s, key, kl) == 0) {
                const char *q = skip_ws(p + 1);
                if(*q == ':') found = skip_ws(q + 1);
            }
            at_key = false;
        }
        else if(*p == '{' || *p == '[') at_key = ++depth == 1;
        else if(*p == ',') at_key = depth == 1;
        else if((*p == '}' || *p == ']') && --depth == 0) return found;
    }
    return NULL;
}

static bool json_get_string(const char *json, const char *key, char *out, size_t n)
{
    if(!out || n == 0) return false;
    const char *p = json_value_for(json, key);
    if(!p || *p != '"') return false;
    p++;
    size_t j = 0;
    while(*p && *p != '"') {
        char c = *p++;
        if(c == '\\' && *p) {
            char e = *p++;
            if(e == 'n') c = '\n';
            else if(e == 'r') c = '\r';
            else if(e == 't') c = '\t';
            else c = e;
        }
        if(j + 1 < n && (unsigned char)c >= 32) out[j++] = c;
    }
    if(*p != '"') return false;
    out[j] = 0;
    return j > 0;
}

static bool json_get_string_bounded(const char *json, const char *key, char *out, size_t n)
{
    if(!out || n == 0) return false;
    const char *p = json_value_for(json, key);
    if(!p || *p != '"') return false;
    p++;
    size_t j = 0;
    bool too_long = false;
    while(*p && *p != '"') {
        char c = *p++;
        if(c == '\\' && *p) {
            char e = *p++;
            if(e == 'n') c = '\n';
            else if(e == 'r') c = '\r';
            else if(e == 't') c = '\t';
            else c = e;
        }
        if((unsigned char)c < 32) continue;
        if(j + 1 < n) out[j++] = c;
        else too_long = true;
    }
    if(*p != '"' || too_long) return false;
    out[j] = 0;
    return j > 0;
}

static bool json_get_int(const char *json, const char *key, int *out)
{
    const char *p = json_value_for(json, key);
    if(!p) return false;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if(end == p) return false;
    *out = (int)v;
    return true;
}

static bool json_get_u32(const char *json, const char *key, uint32_t *out)
{
    const char *p = json_value_for(json, key);
    if(!p || !out) return false;
    if(*p == '-') return false;
    char *end = NULL;
    unsigned long v = strtoul(p, &end, 10);
    if(end == p) return false;
    while(*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if(*end && *end != ',' && *end != '}') return false;
    if(v > UINT32_MAX) return false;
    *out = (uint32_t)v;
    return true;
}

static uint16_t app_permission_bit(const char *name)
{
    if(strcmp(name, "display") == 0) return LZ_APP_PERM_DISPLAY;
    if(strcmp(name, "input") == 0) return LZ_APP_PERM_INPUT;
    if(strcmp(name, "storage") == 0) return LZ_APP_PERM_STORAGE;
    if(strcmp(name, "mesh_read") == 0) return LZ_APP_PERM_MESH_READ;
    if(strcmp(name, "mesh_send") == 0) return LZ_APP_PERM_MESH_SEND;
    if(strcmp(name, "system_time") == 0) return LZ_APP_PERM_SYSTEM_TIME;
    if(strcmp(name, "battery") == 0) return LZ_APP_PERM_BATTERY;
    if(strcmp(name, "notifications") == 0) return LZ_APP_PERM_NOTIFICATIONS;
    if(strcmp(name, "network_wifi") == 0) return LZ_APP_PERM_NETWORK_WIFI;
    return 0;
}

static bool json_parse_permissions_value(const char *p, uint16_t *out)
{
    if(!p || !out) return false;
    p = skip_ws(p);
    if(*p != '[') return false;
    p = skip_ws(p + 1);
    uint16_t bits = 0;
    if(*p == ']') { *out = 0; return true; }
    for(;;) {
        if(*p != '"') return false;
        p++;
        char name[24];
        size_t j = 0;
        while(*p && *p != '"') {
            char c = *p++;
            if(c == '\\' && *p) c = *p++;
            if(j + 1 < sizeof name && c >= 32) name[j++] = c;
        }
        if(*p != '"' || j == 0) return false;
        name[j] = 0;
        uint16_t bit = app_permission_bit(name);
        if(!bit) return false;
        bits |= bit;
        p = skip_ws(p + 1);
        if(*p == ',') { p = skip_ws(p + 1); continue; }
        if(*p == ']') { *out = bits; return true; }
        return false;
    }
}

/* 0.1 shows a few lines of text, 0.2 runs its entry file as a program */
static bool api_version_scripted(const char *v)
{
    return strcmp(v, "0.2") == 0 || strcmp(v, "0.2.0") == 0;
}

static bool api_version_supported(const char *v)
{
    return strcmp(v, "0.1") == 0 || strcmp(v, "0.1.0") == 0 || api_version_scripted(v);
}

/* The id is a folder name. Lower case only: "Chess" and "chess" are one folder on
 * FAT, so the second app would take over the first one's data. FAT also drops a dot
 * at the end, and one at the start is ours. ".tmp" at the end is ours as well: half
 * written files are called that. */
static bool safe_id(const char *s)
{
    if(!s || !s[0] || s[0] == '.' || s[strlen(s) - 1] == '.') return false;
    if(strstr(s, "..")) return false;
    if(strlen(s) >= 4 && strcmp(s + strlen(s) - 4, ".tmp") == 0) return false;
    for(int i = 0; s[i]; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if(!ok) return false;
    }
    return true;
}

static bool safe_entry(const char *s)
{
    if(!s || !s[0] || s[0] == '/' || s[0] == '\\') return false;
    if(strstr(s, "..")) return false;
    for(int i = 0; s[i]; i++) {
        char c = s[i];
        if(c == '\\' || c == ':' || c < 32) return false;
    }
    return true;
}

#define LZ_APP_INSTALL_ID_MAX 23
#define LZ_APP_STAGING_PREFIX ".install-"
#define LZ_APP_BACKUP_PREFIX ".previous-"

#define LZ_APP_RETAINED_PREFIX ".retained-"
#define LZ_APP_ORIGIN_PREFIX ".from-"
#define LZ_APP_ORIGIN_NEW_PREFIX ".note-"

/* Files in apps/ named after an app are always a prefix of their own and then the id,
 * with nothing behind it. An ending would make one app's file another one's:
 * ".from-a" + ".tmp" is the note of an app called "a.tmp". */

/* ---- who an app came from: apps/.from-<id>, one line "<source> <key in hex>" ----
 * It stays as long as the app or its kept data does. Without data and without an app
 * it means nothing. While it is written it is called .note-<id>. */
static void origin_path(char *out, size_t cap, const char *apps, const char *prefix, const char *id)
{
    char name[40];
    snprintf(name, sizeof name, "%s%s", prefix, id);
    path_join(out, cap, apps, name);
}

/* 1 = noted. 0 = no note, or none that makes sense: copied by hand. -1 = it cannot be read */
static int origin_read(const char *apps, const char *id, lz_app_origin_t *o)
{
    char path[160], line[48] = "";
    memset(o, 0, sizeof *o);
    o->source = LZ_APP_SOURCE_UNKNOWN;
    origin_path(path, sizeof path, apps, LZ_APP_ORIGIN_PREFIX, id);
    FILE *f = fopen(path, "r");
    bool none = !f && gone(path);
    if(none) {                              /* cut between the two steps of origin_write() */
        origin_path(path, sizeof path, apps, LZ_APP_ORIGIN_NEW_PREFIX, id);
        f = fopen(path, "r");
        none = !f && gone(path);
    }
    if(!f && !none) return -1;
    if(f) {
        if(!fgets(line, sizeof line, f)) line[0] = 0;
        bool failed = ferror(f) != 0;
        fclose(f);
        if(failed) return -1;
    }
    o->source = LZ_APP_SOURCE_LOCAL_ONLY;
    lz_app_origin_t r;
    if((line[0] != '0' && line[0] != '1') || line[1] != ' ') return 0;
    r.source = (uint8_t)(line[0] - '0');
    for(int i = 0; i < 16; i++) {
        unsigned v;
        char hex[3] = { line[2 + i * 2], line[2 + i * 2] ? line[3 + i * 2] : 0, 0 };
        if(sscanf(hex, "%2x", &v) != 1 || !hex[1]) return 0;
        r.key[i] = (uint8_t)v;
    }
    *o = r;
    return 1;
}

static bool origin_forget(const char *apps, const char *id)
{
    char path[160];
    origin_path(path, sizeof path, apps, LZ_APP_ORIGIN_NEW_PREFIX, id);
    if(remove(path) != 0 && !gone(path)) return false;      /* first: alone it would count again */
    breathe();
    origin_path(path, sizeof path, apps, LZ_APP_ORIGIN_PREFIX, id);
    return remove(path) == 0 || gone(path);
}

static bool origin_write(const char *apps, const char *id, const lz_app_origin_t *o)
{
    lz_app_origin_t have;
    char path[160], tmp[160];
    origin_path(path, sizeof path, apps, LZ_APP_ORIGIN_PREFIX, id);
    origin_path(tmp, sizeof tmp, apps, LZ_APP_ORIGIN_NEW_PREFIX, id);
    int noted = origin_read(apps, id, &have);
    if(noted < 0) return false;
    if(noted && memcmp(&have, o, sizeof have) == 0 && path_is_file(path)) {
        remove(tmp);                        /* a half written one, from before a power cut */
        return true;
    }
    breathe();
    FILE *f = fopen(tmp, "w");
    if(!f) return false;
    fprintf(f, "%u ", o->source);
    for(int i = 0; i < 16; i++) fprintf(f, "%02x", o->key[i]);
    bool ok = fputc('\n', f) != EOF;
    ok = fclose(f) == 0 && ok;
    breathe();
    if(!ok) { remove(tmp); return false; }
    remove(path);
    breathe();
    ok = rename(tmp, path) == 0;            /* cut before this: .note- is read instead */
    breathe();
    return ok;
}

static bool app_retained_paths(const char *id, char *root, size_t root_cap,
                               char *data, size_t data_cap,
                               char *err, int err_cap)
{
    if(!g_persist) {
        set_err(err, err_cap, "storage unavailable");
        return false;
    }
    if(!safe_id(id) || strlen(id) > 23) {
        set_err(err, err_cap, "unsafe id");
        return false;
    }

    char apps[128];
    char retained_name[40];
    int rn = snprintf(retained_name, sizeof retained_name, "%s%s", LZ_APP_RETAINED_PREFIX, id);
    if(rn < 0 || rn >= (int)sizeof retained_name) {
        set_err(err, err_cap, "path too long");
        return false;
    }
    path_join(apps, sizeof apps, g_dir, "apps");
    path_join(root, root_cap, apps, retained_name);
    path_join(data, data_cap, root, "data");
    return true;
}

/* The app's name goes with its data: the page that deletes it must say whose it is. */
static void kept_name_path(char *out, size_t cap, const char *root) { path_join(out, cap, root, "name"); }

static void kept_name_write(const char *root, const char *name)
{
    char path[176];
    kept_name_path(path, sizeof path, root);
    FILE *f = fopen(path, "w");
    if(!f) return;                          /* then the id has to do */
    fputs(name, f);
    fclose(f);
    breathe();
}

/* Only for the look for apps. `folder`: a name in apps/. false = not kept data */
static bool kept_read(const char *apps, const char *folder, lz_kept_data_t *k)
{
    const size_t pl = strlen(LZ_APP_RETAINED_PREFIX);
    if(strncmp(folder, LZ_APP_RETAINED_PREFIX, pl) != 0 || !safe_id(folder + pl) ||
       strlen(folder + pl) >= sizeof k->id) return false;
    char root[160], path[176];
    path_join(root, sizeof root, apps, folder);
    path_join(path, sizeof path, root, "data");
    int at = look(path);
    if(at == LZ_AT_ERROR) g_scan_io_err = true;
    if(at != LZ_AT_DIR) return false;
    snprintf(k->id, sizeof k->id, "%s", folder + pl);
    k->name[0] = 0;
    kept_name_path(path, sizeof path, root);
    FILE *f = fopen(path, "r");
    if(!f && !gone(path)) g_scan_io_err = true;
    if(f) {
        if(!fgets(k->name, sizeof k->name, f)) k->name[0] = 0;
        if(ferror(f)) g_scan_io_err = true;
        fclose(f);
        k->name[strcspn(k->name, "\r\n")] = 0;
    }
    if(!k->name[0]) snprintf(k->name, sizeof k->name, "%s", k->id);
    return true;
}

static bool app_path_in_primary_apps(const char *path)
{
    if(!g_persist || !path || !path[0]) return false;
    char apps[128];
    path_join(apps, sizeof apps, g_dir, "apps");
    size_t al = strlen(apps);
    if(strncmp(path, apps, al) != 0) return false;
    if(path[al] != '/' && path[al] != '\\') return false;
    const char *rest = path + al + 1;
    return rest[0] && strchr(rest, '/') == NULL && strchr(rest, '\\') == NULL;
}

static bool local_app_seen(const lz_local_app_t *out, int n, const char *id)
{
    for(int i = 0; i < n; i++)
        if(strcmp(out[i].id, id) == 0) return true;
    return false;
}

static bool manifest_fail(char *reason, size_t cap, const char *msg)
{
    if(reason && cap > 0) snprintf(reason, cap, "%s", msg);
    return false;
}

static void clean_line_copy(char *out, size_t cap, const char *src)
{
    if(!out || cap == 0) return;
    while(*src == ' ' || *src == '\t') src++;
    size_t j = 0;
    while(src[j] && src[j] != '\r' && src[j] != '\n') j++;
    while(j > 0 && (src[j - 1] == ' ' || src[j - 1] == '\t')) j--;
    size_t n = j < cap - 1 ? j : cap - 1;
    memcpy(out, src, n);
    out[n] = 0;
}

static const char *entry_value_for(const char *line, const char *key)
{
    line = skip_ws(line);
    if(line[0] == '-' && line[1] == '-') line = skip_ws(line + 2);
    else if(line[0] == '#') line = skip_ws(line + 1);
    size_t kl = strlen(key);
    if(strncmp(line, key, kl) != 0) return NULL;
    line = skip_ws(line + kl);
    if(*line != ':' && *line != '=') return NULL;
    return skip_ws(line + 1);
}

static bool append_body_line(char *body, size_t cap, const char *line)
{
    char clean[96];
    clean_line_copy(clean, sizeof clean, line);
    if(!clean[0]) return false;
    size_t have = strlen(body);
    size_t need = strlen(clean);
    if(have + (have ? 1 : 0) + need + 1 > cap) return false;
    if(have) strncat(body, "\n", cap - strlen(body) - 1);
    strncat(body, clean, cap - strlen(body) - 1);
    return true;
}

static const char *copy_action_part(const char *src, char *out, size_t cap)
{
    if(!src || !out || cap == 0) return src;
    src = skip_ws(src);
    const char *p = src;
    while(*p && *p != '|' && *p != '\r' && *p != '\n') p++;
    const char *end = p;
    while(end > src && (end[-1] == ' ' || end[-1] == '\t')) end--;
    size_t n = (size_t)(end - src);
    if(n >= cap) n = cap - 1;
    memcpy(out, src, n);
    out[n] = 0;
    return *p == '|' ? p + 1 : p;
}

static bool add_session_action(lz_local_app_session_t *out, const char *spec)
{
    if(!out || !spec || out->action_count >= LZ_LOCAL_APP_ACTION_MAX) return false;
    lz_local_app_action_t *a = &out->actions[out->action_count];
    memset(a, 0, sizeof *a);
    spec = copy_action_part(spec, a->label, sizeof a->label);
    if(!a->label[0]) return false;
    spec = copy_action_part(spec, a->status, sizeof a->status);
    spec = copy_action_part(spec, a->body, sizeof a->body);
    copy_action_part(spec, a->effect, sizeof a->effect);
    if(!a->status[0]) snprintf(a->status, sizeof a->status, "Action handled");
    if(!a->body[0])
        snprintf(a->body, sizeof a->body, "%s completed in the foreground sandbox.",
                 a->label);
    out->action_count++;
    return true;
}

static bool effect_counter_key(const char *effect, char *key, size_t cap)
{
    if(!effect || !key || cap == 0) return false;
    const char *p = NULL;
    if(strncmp(effect, "counter:", 8) == 0) p = effect + 8;
    else if(strncmp(effect, "count:", 6) == 0) p = effect + 6;
    if(!p || !p[0]) return false;
    size_t j = 0;
    for(; *p; p++) {
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
        if(!ok) return false;
        if(j + 1 < cap) key[j++] = c;
        else return false;
    }
    key[j] = 0;
    return j > 0;
}

static bool effect_notify_text(const char *effect, char *text, size_t cap)
{
    if(!effect || !text || cap == 0) return false;
    if(strncmp(effect, "notify:", 7) != 0 || !effect[7]) return false;
    clean_line_copy(text, cap, effect + 7);
    return text[0] != 0;
}

static bool action_needs_storage(const lz_local_app_session_t *s)
{
    if(!s) return false;
    char key[20];
    for(int i = 0; i < s->action_count; i++)
        if(effect_counter_key(s->actions[i].effect, key, sizeof key)) return true;
    return false;
}

static bool action_needs_notifications(const lz_local_app_session_t *s)
{
    if(!s) return false;
    char text[LZ_FEEDBACK_BODY_MAX];
    for(int i = 0; i < s->action_count; i++)
        if(effect_notify_text(s->actions[i].effect, text, sizeof text)) return true;
    return false;
}

static bool action_effect_error(const lz_local_app_session_t *s, char *err, size_t cap)
{
    if(!s) return false;
    char key[20];
    char text[LZ_FEEDBACK_BODY_MAX];
    for(int i = 0; i < s->action_count; i++) {
        const char *effect = s->actions[i].effect;
        if(!effect[0]) continue;
        if(strncmp(effect, "counter:", 8) == 0 || strncmp(effect, "count:", 6) == 0) {
            if(effect_counter_key(effect, key, sizeof key)) continue;
            if(err && cap > 0) snprintf(err, cap, "bad action effect");
            return true;
        }
        if(strncmp(effect, "notify:", 7) == 0) {
            if(effect_notify_text(effect, text, sizeof text)) continue;
            if(err && cap > 0) snprintf(err, cap, "bad action effect");
            return true;
        }
        if(err && cap > 0) snprintf(err, cap, "unsupported action effect");
        return true;
    }
    return false;
}

static void template_count(char *out, size_t cap, const char *tmpl, uint32_t count)
{
    if(!out || cap == 0) return;
    out[0] = 0;
    char num[12];
    snprintf(num, sizeof num, "%lu", (unsigned long)count);
    const char *p = tmpl ? tmpl : "";
    while(*p && strlen(out) + 1 < cap) {
        if(strncmp(p, "{count}", 7) == 0) {
            strncat(out, num, cap - strlen(out) - 1);
            p += 7;
        } else {
            size_t n = strlen(out);
            out[n] = *p++;
            out[n + 1] = 0;
        }
    }
}

static bool counter_read_write(const char *data_path, const char *key, uint32_t *value)
{
    if(value) *value = 0;
    if(!data_path || !data_path[0] || !key || !key[0] || !path_is_dir(data_path))
        return false;
    char name[32], path[160];
    snprintf(name, sizeof name, "%s.count", key);
    path_join(path, sizeof path, data_path, name);

    uint32_t count = 0;
    bool failed;
    FILE *r = open_or_tmp(path, &failed);
    if(r) {
        char buf[24], *end;
        size_t n = fread(buf, 1, sizeof buf - 1, r);
        failed = ferror(r) != 0;
        fclose(r);
        buf[n] = 0;
        unsigned long raw = strtoul(buf, &end, 10);
        count = raw > UINT32_MAX ? UINT32_MAX : (uint32_t)raw;
        if(!failed && end == buf) set_aside(path);     /* no number in it */
    }
    if(failed) {                                       /* do not start again from 0 */
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: %s cannot be read, not changed", dbg_base(path));
        return false;
    }
    if(count < UINT32_MAX) count++;

    char tmp[180];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *w = save_begin(tmp, path);
    if(!w) return false;
    fprintf(w, "%lu\n", (unsigned long)count);
    if(!commit_tmp(w, tmp, path, 0)) return false;
    if(value) *value = count;
    return true;
}

static void refresh_session_data_usage(lz_local_app_session_t *s)
{
    if(!s || !s->storage_ready || !s->data_path[0] || !path_is_dir(s->data_path)) return;
    int entries = 0;
    uint32_t used = 0;
    char err[32];
    err[0] = 0;
    if(app_data_usage_walk(s->data_path, 0, &entries, &used, err, sizeof err))
        s->data_used_bytes = used;
}

static void runtime_count_text(uint32_t *used, const char *text)
{
    if(!used || !text || !text[0]) return;
    size_t len = strlen(text) + 1u;
    if(len > UINT32_MAX - *used) *used = UINT32_MAX;
    else *used += (uint32_t)len;
}

uint32_t lz_local_app_runtime_used(const lz_local_app_session_t *s)
{
    if(!s) return 0;
    uint32_t used = s->entry_source_bytes;
    runtime_count_text(&used, s->title);
    runtime_count_text(&used, s->status);
    runtime_count_text(&used, s->body);
    if(s->storage_ready) runtime_count_text(&used, s->data_path);
    for(int i = 0; i < s->action_count && i < LZ_LOCAL_APP_ACTION_MAX; i++) {
        runtime_count_text(&used, s->actions[i].label);
        runtime_count_text(&used, s->actions[i].status);
        runtime_count_text(&used, s->actions[i].body);
        runtime_count_text(&used, s->actions[i].effect);
    }
    return used;
}

void lz_local_app_runtime_refresh(lz_local_app_session_t *s)
{
    if(!s) return;
    if(!s->runtime_budget_bytes)
        s->runtime_budget_bytes = LZ_LOCAL_APP_RUNTIME_BUDGET_BYTES;
    s->runtime_used_bytes = lz_local_app_runtime_used(s);
}

bool lz_local_app_runtime_within_budget(lz_local_app_session_t *s)
{
    if(!s) return false;
    lz_local_app_runtime_refresh(s);
    if(s->runtime_used_bytes <= s->runtime_budget_bytes) return true;
    snprintf(s->status, sizeof s->status, "Launch blocked");
    snprintf(s->body, sizeof s->body, "App runtime metadata exceeds the SDK memory cap.");
    snprintf(s->error, sizeof s->error, "runtime memory cap exceeded");
    return false;
}
static void app_session_fault(lz_local_app_session_t *out, const char *phase,
                              const char *msg)
{
    if(!out) return;
    snprintf(out->fault, sizeof out->fault, "%s: %s",
             phase && phase[0] ? phase : "runtime",
             msg && msg[0] ? msg : "unknown error");
}

static bool app_session_fail(lz_local_app_session_t *out, const lz_local_app_t *app,
                             const char *msg)
{
    if(out) {
        if(!out->runtime_budget_bytes)
            out->runtime_budget_bytes = LZ_LOCAL_APP_RUNTIME_BUDGET_BYTES;
        if(app && app->name[0]) snprintf(out->title, sizeof out->title, "%s", app->name);
        if(!out->status[0]) snprintf(out->status, sizeof out->status, "Launch blocked");
        snprintf(out->error, sizeof out->error, "%s", msg ? msg : "unknown error");
        lz_local_app_runtime_refresh(out);
        app_session_fault(out, "launch", out->error);
    }
    return false;
}

/* palette color name -> canonical hue for lq_tile_for_hue(); -1 = neutral (slate/glass), -2 = unknown name */
int lz_app_color_hue(const char *name)
{
    static const struct { const char *name; int hue; } palette[] = {
        { "teal", 170 },  { "cyan", 200 },   { "blue", 230 },  { "purple", 270 },
        { "violet", 310 }, { "pink", 340 },  { "red", 0 },     { "orange", 30 },
        { "amber", 60 },  { "green", 120 },
        { "slate", -1 },  { "glass", -1 },
    };
    if(!name) return -2;
    for(size_t i = 0; i < sizeof palette / sizeof palette[0]; i++) {
        const char *a = name, *b = palette[i].name;
        while(*a && *b) {
            char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
            char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
            if(ca != cb) break;
            a++;
            b++;
        }
        if(!*a && !*b) return palette[i].hue;
    }
    return -2;
}

#define MANIFEST_BUF 1537

static int read_app_manifest(const char *pkg_dir, lz_local_app_t *app,
                             char *reason, size_t reason_cap, char *json)
{
    char manifest[136];
    path_join(manifest, sizeof manifest, pkg_dir, "manifest.json");
    FILE *f = fopen(manifest, "rb");
    if(!f && gone(manifest)) return manifest_fail(reason, reason_cap, "missing manifest");

    size_t n = f ? fread(json, 1, MANIFEST_BUF - 1, f) : 0;
    bool failed = !f || ferror(f);
    if(f) fclose(f);
    if(failed) {
        manifest_fail(reason, reason_cap, CARD_ERR);
        return -1;
    }
    json[n] = 0;
    if(n == 0) return manifest_fail(reason, reason_cap, "empty manifest");
    if(n >= MANIFEST_BUF - 1) return manifest_fail(reason, reason_cap, "manifest too large");

    memset(app, 0, sizeof *app);
    app->hue = -1;
    snprintf(app->version, sizeof app->version, "0.0.0");
    snprintf(app->author, sizeof app->author, "local");
    snprintf(app->api_version, sizeof app->api_version, "0.1");
    snprintf(app->icon, sizeof app->icon, "description");
    app->permissions = LZ_APP_PERM_DISPLAY | LZ_APP_PERM_INPUT;
    app->from.source = LZ_APP_SOURCE_LOCAL_ONLY;

    if(!json_get_string(json, "id", app->id, sizeof app->id))
        return manifest_fail(reason, reason_cap, "missing id");
    if(!json_get_string(json, "name", app->name, sizeof app->name))
        return manifest_fail(reason, reason_cap, "missing name");
    if(!json_get_string(json, "entry", app->entry, sizeof app->entry))
        return manifest_fail(reason, reason_cap, "missing entry");
    json_get_string(json, "version", app->version, sizeof app->version);
    json_get_string(json, "author", app->author, sizeof app->author);
    json_get_string(json, "api_version", app->api_version, sizeof app->api_version);
    if(!json_get_string(json, "summary", app->summary, sizeof app->summary))
        json_get_string(json, "description", app->summary, sizeof app->summary);
    json_get_string(json, "icon", app->icon, sizeof app->icon);
    json_get_int(json, "hue", &app->hue);
    char color[12];
    if(json_get_string(json, "color", color, sizeof color)) {
        int h = lz_app_color_hue(color);
        if(h != -2) app->hue = h;          /* "color" wins over "hue" */
    }
    char glyph[20];
    if(json_get_string(json, "glyph", glyph, sizeof glyph))
        snprintf(app->icon, sizeof app->icon, "%s", glyph);   /* "glyph" is an alias of "icon" */

    const char *perms = json_value_for(json, "permissions");
    if(perms && !json_parse_permissions_value(perms, &app->permissions))
        return manifest_fail(reason, reason_cap, "bad permissions");

    if(!safe_id(app->id)) return manifest_fail(reason, reason_cap, "unsafe id");
    if(!safe_entry(app->entry)) return manifest_fail(reason, reason_cap, "unsafe entry");
    if(!api_version_supported(app->api_version))
        return manifest_fail(reason, reason_cap, "unsupported SDK");
    if(app->hue < -1 || app->hue > 359) app->hue = -1;

    char entry_path[160];
    path_join(entry_path, sizeof entry_path, pkg_dir, app->entry);
    int at = look(entry_path);
    if(at != LZ_AT_FILE) {
        manifest_fail(reason, reason_cap, at == LZ_AT_ERROR ? CARD_ERR : "missing entry file");
        return at == LZ_AT_ERROR ? -1 : 0;
    }

    snprintf(app->path, sizeof app->path, "%s", pkg_dir);
    return 1;
}

/* 1 = fine, 0 = not a usable package, -1 = it cannot be read.
 * The text is not on the stack: this runs deep in the main loop, which has 8 KB. */
static int load_app_manifest(const char *pkg_dir, lz_local_app_t *app,
                             char *reason, size_t reason_cap)
{
    char *json = (char *)lz_cold_calloc(1, MANIFEST_BUF);
    if(!json) {
        manifest_fail(reason, reason_cap, "out of memory");
        return -1;
    }
    int r = read_app_manifest(pkg_dir, app, reason, reason_cap, json);
    free(json);
    return r;
}

static bool app_install_paths(const char *id, char *apps, size_t apps_cap,
                              char *live, size_t live_cap,
                              char *staging, size_t staging_cap,
                              char *backup, size_t backup_cap,
                              char *err, int err_cap)
{
    if(!g_persist) {
        set_err(err, err_cap, "storage unavailable");
        return false;
    }
    if(!safe_id(id) || strlen(id) > LZ_APP_INSTALL_ID_MAX) {
        set_err(err, err_cap, "unsafe id");
        return false;
    }

    char staging_name[40];
    char backup_name[40];
    int sn = snprintf(staging_name, sizeof staging_name, "%s%s", LZ_APP_STAGING_PREFIX, id);
    int bn = snprintf(backup_name, sizeof backup_name, "%s%s", LZ_APP_BACKUP_PREFIX, id);
    if(sn < 0 || sn >= (int)sizeof staging_name || bn < 0 || bn >= (int)sizeof backup_name) {
        set_err(err, err_cap, "path too long");
        return false;
    }

    path_join(apps, apps_cap, g_dir, "apps");
    path_join(live, live_cap, apps, id);
    path_join(staging, staging_cap, apps, staging_name);
    path_join(backup, backup_cap, apps, backup_name);
    return true;
}

/* ---- finishing an update that power loss interrupted ----
 *
 * An update moves folders in this order, data included:
 *     1  <id>               -> .previous-<id>
 *     2  .install-<id>      -> <id>
 *     3  .previous-<id>/data -> <id>/data
 *     4  delete .previous-<id>
 * So .previous-<id> exists only during an update. If it is there later, the
 * update never finished: without <id> the old version goes back (1 undone), with
 * it steps 3 and 4 are done now.
 *
 * FAT has no atomic rename: it writes the new name, then removes the old one. A
 * cut in between leaves two names for one folder, and deleting either would free
 * the clusters of both. same_dir() finds that case; such a leftover name is
 * parked under .dup- and never deleted. A write that fails can leave the same.
 *
 * Nothing is deleted or replaced because it could not be read: then everything stays
 * as it is until the next look.
 *
 * And what the user copied to the card is not ours to delete: such a version ends up as
 * .old0-<id>, .old1-<id>... instead of 4. The file .by-hand in it says so. It is written
 * before anything moves and moves along, so a cut does not forget it. */
#define LZ_APP_DUP_PREFIX ".dup-"
#define LZ_APP_BY_HAND ".by-hand"

/* One install, removal or recovery at a time: the installer is another task. And no
 * restart of the card meanwhile. */
static bool g_apps_busy;
static bool apps_lock(void)
{
    if(!lz_card_use()) return false;
    if(!__atomic_test_and_set(&g_apps_busy, __ATOMIC_ACQUIRE)) return true;
    lz_card_done();
    return false;
}
static void apps_unlock(void)
{
    __atomic_clear(&g_apps_busy, __ATOMIC_RELEASE);
    lz_card_done();
}

/* 1 = two names for one folder, 0 = two folders, -1 = cannot tell (card full or broken) */
static int same_dir(const char *a, const char *b)
{
    char pa[200], pb[200];
    path_join(pa, sizeof pa, a, ".same");
    path_join(pb, sizeof pb, b, ".same");
    if(remove(pb) != 0 && !gone(pb)) return -1;         /* one from before would be a wrong answer */
    FILE *f = fopen(pa, "wb");
    if(!f) return -1;
    int at = fclose(f) == 0 ? look(pb) : LZ_AT_ERROR;
    remove(pa);
    return at == LZ_AT_ERROR ? -1 : at == LZ_AT_FILE;
}

static bool park_as(const char *apps, const char *path, const char *id)     /* id = NULL: .dup- */
{
    char to[160];
    for(int i = 0; i < 100; i++) {
        if(id) snprintf(to, sizeof to, "%s/.old%d-%s", apps, i, id);
        else snprintf(to, sizeof to, "%s/%s%d", apps, LZ_APP_DUP_PREFIX, i);
        int at = look(to);
        if(at == LZ_AT_ERROR) return false;
        if(at == LZ_AT_NOTHING) return rename(path, to) == 0;
    }
    return false;
}

static bool park_dir(const char *apps, const char *path) { return park_as(apps, path, NULL); }

static bool mark_by_hand(const char *dir)
{
    char path[200];
    path_join(path, sizeof path, dir, LZ_APP_BY_HAND);
    FILE *f = fopen(path, "wb");
    return f && fclose(f) == 0;
}

/* Takes the user's data out of `old` and puts it where `live` has it. Only when this is
 * true, nothing of it is in `old` any more, and that may be deleted. */
static bool data_over(const char *apps, const char *old, const char *live)
{
    char from[200], to[200];
    path_join(from, sizeof from, old, "data");
    path_join(to, sizeof to, live, "data");
    int f = look(from), l = look(live), t = look(to);
    if(f < 0 || l < 0 || t < 0) return false;
    if(f != LZ_AT_DIR) return true;
    bool park = l != LZ_AT_DIR || t == LZ_AT_FILE;
    if(t == LZ_AT_DIR) {
        int same = same_dir(from, to);
        if(same < 0) return false;
        breathe();
        if(same) park = true;
        else if(rmdir(to) != 0) {           /* not empty: the app has new data already */
            if(errno != ENOTEMPTY && errno != EEXIST && errno != EACCES) return false;
            park = true;
        }
    }
    breathe();
    return park ? park_dir(apps, from) : rename(from, to) == 0;
}

/* 3 and 4 above. False = the data could not be moved; nothing is deleted then. */
static bool app_finish_update(const char *id, const char *apps, const char *live, const char *backup)
{
    char err[32], mark[200];
    if(!data_over(apps, backup, live)) return false;
    breathe();
    path_join(mark, sizeof mark, backup, LZ_APP_BY_HAND);
    int by_hand = look(mark);              /* a leftover of either is retried by the next scan */
    if(by_hand == LZ_AT_NOTHING) remove_tree(backup, err, sizeof err);
    else if(by_hand > 0) park_as(apps, backup, id);
    return true;
}

/* A cut inside the last rename of a first install leaves the staging name on the
 * installed app: removing it would empty the app and its data. And a package has no
 * data: if there is some, an update was undone half way, and it is the user's.
 * True = what is still called `staging` may be deleted. */
static bool staging_free(const char *apps, const char *live, const char *staging)
{
    int s = look(staging), l = look(live);
    if(s < 0 || l < 0) return false;
    if(s != LZ_AT_DIR) return true;
    if(l == LZ_AT_DIR) {
        int same = same_dir(live, staging);
        if(same) return same > 0 && park_dir(apps, staging);
    }
    return data_over(apps, staging, live);
}

/* 1 = finished or undone an update, 0 = there is nothing (more) to do, -1 = the card fails */
static int app_recover_locked(const char *id)
{
    char apps[128], live[160], staging[160], backup[160], data[200];
    if(!app_install_paths(id, apps, sizeof apps, live, sizeof live, staging, sizeof staging,
                          backup, sizeof backup, NULL, 0)) return 0;
    path_join(data, sizeof data, staging, "data");
    int b = look(backup), l = look(live), d = look(data);
    if(b < 0 || l < 0 || d < 0) return -1;
    if(b != LZ_AT_DIR && d != LZ_AT_DIR) return 0;
    if(b != LZ_AT_DIR) return staging_free(apps, live, staging) ? 1 : -1;
    if(l != LZ_AT_DIR) return rename(backup, live) == 0 ? 1 : -1;
    int same = same_dir(live, backup);
    if(same) return same > 0 && park_dir(apps, backup) ? 1 : -1;
    if(!staging_free(apps, live, staging) || !app_finish_update(id, apps, live, backup)) return -1;
    return look(backup) == LZ_AT_NOTHING;
}

static bool copy_install_path(char *out, int out_cap, const char *path,
                              char *err, int err_cap)
{
    if(!out || out_cap <= 0) return true;
    int n = snprintf(out, (size_t)out_cap, "%s", path);
    if(n < 0 || n >= out_cap) {
        out[0] = 0;
        set_err(err, err_cap, "path too long");
        return false;
    }
    return true;
}

static bool drop_staging(const char *apps, const char *live, const char *staging, char *err, int err_cap)
{
    if(staging_free(apps, live, staging)) return remove_tree(staging, err, err_cap);
    set_err(err, err_cap, "remove failed");
    return false;
}

bool lz_store_prepare_app_install(const char *id, char *staging_path, int staging_cap,
                                  char *live_path, int live_cap,
                                  char *err, int err_cap)
{
    if(staging_path && staging_cap > 0) staging_path[0] = 0;
    if(live_path && live_cap > 0) live_path[0] = 0;
    lz_store_apps_changed();
    set_err(err, err_cap, "");

    char apps[128], live[160], staging[160], backup[160];
    if(!app_install_paths(id, apps, sizeof apps, live, sizeof live,
                          staging, sizeof staging, backup, sizeof backup,
                          err, err_cap))
        return false;
    if(!path_mkdir(apps)) {
        set_err(err, err_cap, "apps mkdir failed");
        return false;
    }
    if(!drop_staging(apps, live, staging, err, err_cap)) return false;
    if(!path_mkdir(staging)) {
        set_err(err, err_cap, "staging mkdir failed");
        return false;
    }
    if(!copy_install_path(staging_path, staging_cap, staging, err, err_cap)) return false;
    if(!copy_install_path(live_path, live_cap, live, err, err_cap)) return false;
    return true;
}

bool lz_store_discard_app_install(const char *id, char *err, int err_cap)
{
    lz_store_apps_changed();
    set_err(err, err_cap, "");
    char apps[128], live[160], staging[160], backup[160];
    if(!app_install_paths(id, apps, sizeof apps, live, sizeof live,
                          staging, sizeof staging, backup, sizeof backup,
                          err, err_cap))
        return false;
    return drop_staging(apps, live, staging, err, err_cap);
}

/* the folder downloads and staging live in. 1 = it is there, 0 = no card since the start,
 * -1 = the card fails */
int lz_store_apps_dir(char *out, int cap)
{
    if(!g_persist || cap <= 0) return 0;
    path_join(out, (size_t)cap, g_dir, "apps");
    return path_mkdir(out) ? 1 : -1;
}

/* a file next to the settings; false = no card */
bool lz_store_data_file(const char *name, char *out, int cap)
{
    if(!g_persist || cap <= 0) return false;
    path_join(out, (size_t)cap, g_dir, name);
    return true;
}

/* the manifest of an unpacked but not yet installed package. 0 = not usable, -1 = it cannot be read */
int lz_store_staged_app(const char *id, lz_local_app_t *app, char *err, int err_cap)
{
    char apps[128], live[160], staging[160], backup[160], reason[48] = "invalid manifest";
    if(!app_install_paths(id, apps, sizeof apps, live, sizeof live, staging, sizeof staging,
                          backup, sizeof backup, err, err_cap)) return 0;
    int r = load_app_manifest(staging, app, reason, sizeof reason);
    if(r <= 0) set_err(err, err_cap, reason);
    return r;
}

bool lz_store_api_supported(const char *v) { return api_version_supported(v); }
uint16_t lz_store_permission_bit(const char *name) { return app_permission_bit(name); }
bool lz_store_safe_app_id(const char *id) { return safe_id(id) && strlen(id) <= LZ_APP_INSTALL_ID_MAX; }

/* Copied by hand, an app may sit in a folder with another name or in /sd/apps.
 * The scanner shows one app per id, so an update has to replace that one. False = it is
 * not known whether there is one, or it cannot be moved. */
static bool adopt_live(const char *id, const char *live)
{
    char dirs[2][128];
    int n = 0;
    path_join(dirs[n++], sizeof dirs[0], g_dir, "apps");
    const char *root = lz_store_file_root();
    if(root && strcmp(root, g_dir) != 0) path_join(dirs[n++], sizeof dirs[0], root, "apps");
    for(int i = 0; i < n; i++) {
        DIR *d = opendir(dirs[i]);
        if(!d && gone(dirs[i])) continue;
        bool failed = !d;
        char found[160] = "";
        struct dirent *e;
        while(d && !found[0] && !failed && (e = next_name(d, &failed)) != NULL) {
            char pkg[128], why[8];
            lz_local_app_t app;
            if(e->d_name[0] == '.') continue;
            breathe();
            path_join(pkg, sizeof pkg, dirs[i], e->d_name);
            int at = look(pkg), r = at == LZ_AT_DIR ? load_app_manifest(pkg, &app, why, sizeof why) : 0;
            if(at < 0 || r < 0) failed = true;
            else if(r && strcmp(app.id, id) == 0) snprintf(found, sizeof found, "%s", pkg);
        }
        if(d) closedir(d);
        if(failed) return false;
        if(found[0]) return mark_by_hand(found) && rename(found, live) == 0;
    }
    return true;
}

/* Runs on the installer's task: no lz_dbg_log here, the UI task logs `err`. */
static bool promote_locked(const char *id, const lz_app_origin_t *from, char *err, int err_cap)
{
    char apps[128], live[160], staging[160], backup[160], reason[48] = "invalid manifest";
    lz_local_app_t app;
    if(!app_install_paths(id, apps, sizeof apps, live, sizeof live,
                          staging, sizeof staging, backup, sizeof backup,
                          err, err_cap))
        return false;
    int s = look(staging), usable = s == LZ_AT_DIR ? load_app_manifest(staging, &app, reason, sizeof reason) : 0;
    if(s != LZ_AT_DIR || usable <= 0 || strcmp(app.id, id) != 0) {
        set_err(err, err_cap, s < 0 ? CARD_ERR : s != LZ_AT_DIR ? "staging missing" : usable <= 0 ? reason : "id mismatch");
        return false;
    }

    int l = look(live);
    if(l == LZ_AT_FILE) {
        set_err(err, err_cap, "live not dir");
        return false;
    }
    /* an old .previous- may hold the user's data. Without it, but impossible to delete,
     * it only has to be out of the way */
    if(l < 0 || app_recover_locked(id) < 0 || (look(backup) != LZ_AT_NOTHING && !park_dir(apps, backup))) {
        set_err(err, err_cap, "old version cannot be read");
        return false;
    }
    l = look(live);
    if(l == LZ_AT_NOTHING) l = adopt_live(id, live) ? look(live) : LZ_AT_ERROR;
    else if(l == LZ_AT_DIR) {                          /* was it installed, or copied by hand? */
        lz_app_origin_t was;
        int noted = origin_read(apps, id, &was), good = noted > 0 ? load_app_manifest(live, &app, reason, sizeof reason) : 0;
        bool ours = good > 0 && strcmp(app.id, id) == 0;
        if(noted < 0 || good < 0 || (!ours && !mark_by_hand(live))) l = LZ_AT_ERROR;
    }
    if(l < 0) {
        set_err(err, err_cap, "the other apps cannot be read or kept");
        return false;
    }
    if(from && !origin_write(apps, id, from)) {        /* before the swap: no app without its note */
        set_err(err, err_cap, "origin not written");
        return false;
    }

    bool had_live = l == LZ_AT_DIR;
    breathe();
    if(had_live && rename(live, backup) != 0) {
        set_err(err, err_cap, "backup failed");
        return false;
    }
    breathe();
    if(rename(staging, live) != 0) {
        if(had_live) rename(backup, live);
        set_err(err, err_cap, "promote failed");
        return false;
    }
    breathe();
    if(had_live && !app_finish_update(id, apps, live, backup)) {
        /* undone, with the data, however far it got */
        if(rename(live, staging) == 0 && rename(backup, live) == 0) data_over(apps, staging, live);
        set_err(err, err_cap, "data move failed");
        return false;
    }
    return true;
}

bool lz_store_promote_app_install(const char *id, const lz_app_origin_t *from, char *err, int err_cap)
{
    set_err(err, err_cap, "");
    if(!apps_lock()) {
        set_err(err, err_cap, "busy");
        return false;
    }
    lz_store_apps_changed();
    bool ok = promote_locked(id, from, err, err_cap);
    apps_unlock();
    return ok;
}

/* One walk of an apps folder: good packages go to `apps`, rejected ones to `iss`, the
 * data of removed ones to `kept`. */
typedef struct {
    lz_local_app_t       *apps; int app_cap, app_n;
    lz_local_app_issue_t *iss;  int iss_cap, iss_n;
    lz_kept_data_t       *kept; int kept_cap, kept_n;
} app_scan_t;

/* returns true when it met the leftover of an interrupted update (its id in `cut`) */
static bool scan_app_root(const char *apps_dir, app_scan_t *s, char cut[LZ_APP_INSTALL_ID_MAX + 1])
{
    char mine[128];
    path_join(mine, sizeof mine, g_dir, "apps");
    bool own = g_persist && strcmp(apps_dir, mine) == 0;    /* data is only kept on the card we write to */
    bool found = false, failed = false;
    DIR *d = opendir(apps_dir);
    if(!d) {
        if(!gone(apps_dir)) g_scan_io_err = true;           /* card trouble, not "no apps" */
        return false;
    }

    struct dirent *e;
    while((s->app_n < s->app_cap || s->iss_n < s->iss_cap || s->kept_n < s->kept_cap) && (e = next_name(d, &failed)) != NULL) {
        const size_t pl = strlen(LZ_APP_BACKUP_PREFIX);
        if(strncmp(e->d_name, LZ_APP_BACKUP_PREFIX, pl) == 0 && strlen(e->d_name + pl) <= LZ_APP_INSTALL_ID_MAX) {
            snprintf(cut, LZ_APP_INSTALL_ID_MAX + 1, "%s", e->d_name + pl);
            found = true;
        }
        const size_t sl = strlen(LZ_APP_STAGING_PREFIX);
        if(strncmp(e->d_name, LZ_APP_STAGING_PREFIX, sl) == 0 && strlen(e->d_name + sl) <= LZ_APP_INSTALL_ID_MAX) {
            char data[176];                         /* the user's: see staging_free() */
            snprintf(data, sizeof data, "%s/%s/data", apps_dir, e->d_name);
            int at = look(data);
            if(at < 0) g_scan_io_err = true;
            if(at == LZ_AT_DIR) {
                snprintf(cut, LZ_APP_INSTALL_ID_MAX + 1, "%s", e->d_name + sl);
                found = true;
            }
        }
        if(own && s->kept_n < s->kept_cap && kept_read(apps_dir, e->d_name, &s->kept[s->kept_n])) s->kept_n++;
        if(e->d_name[0] == '.') continue;           /* staging, backup, retained data, parked */
        char pkg[128];
        path_join(pkg, sizeof pkg, apps_dir, e->d_name);
        int at = look(pkg);
        if(at == LZ_AT_FILE || at == LZ_AT_NOTHING) continue;

        lz_local_app_t app;
        char reason[48];
        snprintf(reason, sizeof reason, "%s", at < 0 ? CARD_ERR : "invalid manifest");
        int r = at < 0 ? -1 : load_app_manifest(pkg, &app, reason, sizeof reason);
        if(r > 0 && strcasecmp(e->d_name, app.id) == 0 && origin_read(apps_dir, app.id, &app.from) < 0) g_scan_io_err = true;
        if(r < 0) g_scan_io_err = true;
        if(r > 0) {
            int k = 0;                              /* one app per id: the one in its own folder, or the first */
            while(k < s->app_n && strcmp(s->apps[k].id, app.id) != 0) k++;
            if(k < s->app_n ? own && strcasecmp(e->d_name, app.id) == 0 : k < s->app_cap) s->apps[k] = app;
            if(k == s->app_n && k < s->app_cap) s->app_n++;
        } else if(s->iss_n < s->iss_cap) {
            lz_local_app_issue_t *issue = &s->iss[s->iss_n++];
            memset(issue, 0, sizeof *issue);
            snprintf(issue->package, sizeof issue->package, "%s", e->d_name);
            snprintf(issue->reason, sizeof issue->reason, "%s", reason);
            snprintf(issue->path, sizeof issue->path, "%s", pkg);
        }
    }
    closedir(d);
    if(failed) g_scan_io_err = true;
    return found;
}

static void scan_app_roots(app_scan_t *s)
{
    char dir[128], cut[LZ_APP_INSTALL_ID_MAX + 1];
    if(g_persist) {
        path_join(dir, sizeof dir, g_dir, "apps");
        int an = s->app_n, in = s->iss_n, kn = s->kept_n;
        for(int i = 0; scan_app_root(dir, s, cut); i++) {
            if(!apps_lock()) break;                 /* an update is running right now: all is well */
            int fixed = i < 4 ? app_recover_locked(cut) : -1;
            apps_unlock();
            if(fixed < 0) g_scan_io_err = true;     /* an app may be missing from the list */
            if(fixed <= 0) break;
            lz_dbg_log(LZ_DBG_SYS, NULL, "store: finished the interrupted update of %s", cut);
            s->app_n = an; s->iss_n = in; s->kept_n = kn;       /* look again */
        }

        const char *root = lz_store_file_root();
        if(root && strcmp(root, g_dir) != 0) {
            path_join(dir, sizeof dir, root, "apps");
            scan_app_root(dir, s, cut);
        }
    }
    if(g_appfs_dir[0]) {
        path_join(dir, sizeof dir, g_appfs_dir, "apps");
        scan_app_root(dir, s, cut);
    }
}

#define SCAN_AGAIN_MS 10000

/* The walk costs ~58 ms on the device and Home asks on every build, so the
 * result stays in RAM until lz_store_apps_changed(). NULL = out of memory. */
static const app_scan_t *app_scan_cached(void)
{
    static app_scan_t c;
    static uint32_t part_ms;
    if(!c.apps) {
        size_t sz = LZ_MAX_LOCAL_APPS * sizeof(lz_local_app_t) +
                    LZ_MAX_LOCAL_APP_ISSUES * sizeof(lz_local_app_issue_t) +
                    LZ_MAX_LOCAL_APPS * sizeof(lz_kept_data_t);
#ifdef LZ_TARGET_TDECK
        c.apps = (lz_local_app_t *)heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
        if(!c.apps) c.apps = (lz_local_app_t *)malloc(sz);
        if(!c.apps) return NULL;
        c.app_cap = LZ_MAX_LOCAL_APPS;
        c.iss = (lz_local_app_issue_t *)(c.apps + LZ_MAX_LOCAL_APPS);
        c.iss_cap = LZ_MAX_LOCAL_APP_ISSUES;
        c.kept = (lz_kept_data_t *)(c.iss + LZ_MAX_LOCAL_APP_ISSUES);
        c.kept_cap = LZ_MAX_LOCAL_APPS;
    }
    /* A failed look is never remembered for good, but not repeated at once either: a
     * screen asks several times, and a card that does not answer takes its time. */
    int have = __atomic_load_n(&g_scan, __ATOMIC_RELAXED);
    if(have == SCAN_NONE || (have == SCAN_PART && lz_tick_ms() - part_ms >= SCAN_AGAIN_MS)) {
        int good = SCAN_GOOD;
        __atomic_store_n(&g_scan, good, __ATOMIC_RELAXED);      /* first: a change from here on counts */
        c.app_n = c.iss_n = c.kept_n = 0;
        g_scan_io_err = false;
        scan_app_roots(&c);
        part_ms = lz_tick_ms();
        if(g_scan_io_err) __atomic_compare_exchange_n(&g_scan, &good, SCAN_PART, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    return &c;
}

int lz_store_scan_apps(lz_local_app_t *out, int cap)
{
    if(!out || cap <= 0) return 0;
    const app_scan_t *c = app_scan_cached();
    if(!c) {
        app_scan_t s = { .apps = out, .app_cap = cap };
        scan_app_roots(&s);
        return s.app_n;
    }
    int n = c->app_n < cap ? c->app_n : cap;
    memcpy(out, c->apps, (size_t)n * sizeof *out);
    return n;
}

int lz_store_scan_app_issues(lz_local_app_issue_t *out, int cap)
{
    if(!out || cap <= 0) return 0;
    const app_scan_t *c = app_scan_cached();
    if(!c) return 0;                        /* diagnostics only */
    int n = c->iss_n < cap ? c->iss_n : cap;
    memcpy(out, c->iss, (size_t)n * sizeof *out);
    return n;
}

int lz_store_kept_data(lz_kept_data_t *out, int cap)
{
    const app_scan_t *c = app_scan_cached();
    int n = 0;
    /* Data of an app that is here is its own again as soon as it opens. With an app that
     * cannot be read there may be one: nothing is offered for deletion then. */
    for(int i = 0; c && !g_scan_io_err && i < c->kept_n && n < cap; i++)
        if(!local_app_seen(c->apps, c->app_n, c->kept[i].id)) out[n++] = c->kept[i];
    return n;
}

bool lz_store_delete_kept_data(const char *id, char *err, int err_cap)
{
    char apps[128], root[160], data[200], live[160];
    if(!app_retained_paths(id, root, sizeof root, data, sizeof data, err, err_cap)) return false;
    if(!apps_lock()) {
        set_err(err, err_cap, "an install is running");
        return false;
    }
    lz_store_apps_changed();
    path_join(apps, sizeof apps, g_dir, "apps");
    path_join(live, sizeof live, apps, id);
    /* data first: cut in between, it is still known whose the rest is */
    bool ok = remove_tree(data, err, err_cap) && remove_tree(root, err, err_cap);
    int l = ok ? look(live) : LZ_AT_DIR;
    if(l < 0 || (l == LZ_AT_NOTHING && !origin_forget(apps, id))) {
        set_err(err, err_cap, "remove failed");
        ok = false;
    }
    apps_unlock();
    return ok;
}

/* No app that the scan could use, but data under its name? A function of its own, or
 * these paths lay on the stack below the whole scan. */
static __attribute__((noinline)) int data_owner(const char *id, lz_app_origin_t *from)
{
    char apps[128], live[160], staging[160], backup[160], root[160], kept[200], data[200];
    if(!app_install_paths(id, apps, sizeof apps, live, sizeof live, staging, sizeof staging,
                          backup, sizeof backup, NULL, 0) ||
       !app_retained_paths(id, root, sizeof root, kept, sizeof kept, NULL, 0)) return 0;
    path_join(data, sizeof data, live, "data");
    int noted = origin_read(apps, id, from), k = look(kept), d = look(data), b = look(backup), l = look(live);
    if(noted < 0 || k < 0 || d < 0 || b < 0 || l < 0) return -1;
    return k == LZ_AT_DIR || d == LZ_AT_DIR || b == LZ_AT_DIR || (noted && l == LZ_AT_DIR);
}

/* 1 = there is such an app, or data of one, and `from` says whose. 0 = neither. -1 = the
 * card does not say */
int lz_store_app_owner(const char *id, lz_app_origin_t *from)
{
    const app_scan_t *c = app_scan_cached();
    for(int i = 0; c && i < c->app_n; i++)
        if(strcmp(c->apps[i].id, id) == 0) {
            *from = c->apps[i].from;
            return from->source == LZ_APP_SOURCE_UNKNOWN ? -1 : 1;
        }
    memset(from, 0, sizeof *from);
    from->source = LZ_APP_SOURCE_UNKNOWN;
    if(c && g_scan_io_err) return -1;               /* it may be the one that cannot be read */
    return data_owner(id, from);
}

bool lz_store_apps_known(bool appfs)
{
    return __atomic_load_n(&g_scan, __ATOMIC_RELAXED) == SCAN_GOOD && (appfs ? g_appfs_dir[0] != 0 : g_persist);
}

/* ---- OTA firmware manifest diagnostics ---- */

static bool ota_fail(lz_ota_manifest_t *out, const char *msg)
{
    if(out) {
        out->valid = false;
        snprintf(out->error, sizeof out->error, "%s", msg ? msg : "invalid manifest");
    }
    return false;
}

static bool safe_ota_token(const char *s)
{
    if(!s || !s[0]) return false;
    for(int i = 0; s[i]; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if(!ok) return false;
    }
    return true;
}

static bool safe_http_url(const char *s)
{
    if(!s || !s[0]) return false;
    bool ok_scheme = strncmp(s, "https://", 8) == 0 || strncmp(s, "http://", 7) == 0;
    if(!ok_scheme) return false;
    for(int i = 0; s[i]; i++)
        if((unsigned char)s[i] <= 32 || s[i] == '"' || s[i] == '\\') return false;
    return true;
}

static bool hex64(const char *s)
{
    if(!s) return false;
    for(int i = 0; i < 64; i++) {
        char c = s[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F');
        if(!ok) return false;
    }
    return s[64] == 0;
}

bool lz_store_ota_manifest_parse(const char *json, lz_ota_manifest_t *out)
{
    char schema[36];
    if(!json || !out) return false;
    out->found = true;
    out->valid = false;
    out->error[0] = 0;

    if(!json_get_string_bounded(json, "schema", schema, sizeof schema))
        return ota_fail(out, "missing schema");
    if(strcmp(schema, LZ_OTA_MANIFEST_SCHEMA) != 0)
        return ota_fail(out, "unsupported schema");
    if(!json_get_string_bounded(json, "version", out->version, sizeof out->version))
        return ota_fail(out, "missing version");
    if(!json_get_string_bounded(json, "channel", out->channel, sizeof out->channel))
        return ota_fail(out, "missing channel");
    if(!json_get_string_bounded(json, "board", out->board, sizeof out->board))
        return ota_fail(out, "missing board");
    if(!json_get_string_bounded(json, "firmware_url", out->firmware_url, sizeof out->firmware_url))
        return ota_fail(out, "missing firmware_url");
    if(!json_get_string_bounded(json, "sha256", out->sha256, sizeof out->sha256))
        return ota_fail(out, "missing sha256");
    if(!json_get_u32(json, "size", &out->size_bytes))
        return ota_fail(out, "missing size");

    /* optional, but one that is there must fit */
    if(json_value_for(json, "min_version") &&
       !json_get_string_bounded(json, "min_version", out->min_version, sizeof out->min_version))
        return ota_fail(out, "bad min_version");
    if(json_value_for(json, "notes_url") &&
       !json_get_string_bounded(json, "notes_url", out->notes_url, sizeof out->notes_url))
        return ota_fail(out, "bad notes_url");
    if(json_value_for(json, "notes") &&
       !json_get_string_bounded(json, "notes", out->notes, sizeof out->notes))
        return ota_fail(out, "bad notes");

    if(!safe_ota_token(out->version)) return ota_fail(out, "bad version");
    if(!safe_ota_token(out->channel)) return ota_fail(out, "bad channel");
    if(strcmp(out->board, LZ_OTA_BOARD_TDECK) != 0) return ota_fail(out, "unsupported board");
    if(!safe_http_url(out->firmware_url)) return ota_fail(out, "bad firmware_url");
    if(!hex64(out->sha256)) return ota_fail(out, "bad sha256");
    if(out->size_bytes == 0 || out->size_bytes > LZ_OTA_SLOT_MAX_BYTES)
        return ota_fail(out, "bad size");
    if(out->min_version[0] && !safe_ota_token(out->min_version))
        return ota_fail(out, "bad min_version");
    if(out->notes_url[0] && !safe_http_url(out->notes_url))
        return ota_fail(out, "bad notes_url");

    out->valid = true;
    return true;
}

/* false = there is none here */
static bool load_ota_manifest_path(const char *path, lz_ota_manifest_t *out)
{
    int at = path && out ? look(path) : LZ_AT_NOTHING;
    if(at == LZ_AT_NOTHING || at == LZ_AT_DIR) return false;
    memset(out, 0, sizeof *out);
    out->found = true;
    snprintf(out->source, sizeof out->source, "%s", path);

    FILE *f = at == LZ_AT_FILE ? fopen(path, "rb") : NULL;
    char json[2049];
    size_t n = f ? fread(json, 1, sizeof json - 1, f) : 0;
    bool failed = !f || ferror(f);
    if(f) fclose(f);
    if(failed) {
        ota_fail(out, "manifest unreadable");
        return true;
    }
    json[n] = 0;
    if(n == 0) return ota_fail(out, "empty manifest");
    if(n >= sizeof json - 1) return ota_fail(out, "manifest too large");

    lz_store_ota_manifest_parse(json, out);
    return true;
}

bool lz_store_ota_manifest_status(lz_ota_manifest_t *out)
{
    if(!out) return false;
    memset(out, 0, sizeof *out);

    char path[160];
    if(g_persist) {
        path_join(path, sizeof path, g_dir, "ota/manifest.json");
        if(load_ota_manifest_path(path, out)) return out->valid;

        const char *root = lz_store_file_root();
        if(root && strcmp(root, g_dir) != 0) {
            path_join(path, sizeof path, root, "ota/manifest.json");
            if(load_ota_manifest_path(path, out)) return out->valid;
        }
    }

    if(g_appfs_dir[0]) {
        path_join(path, sizeof path, g_appfs_dir, "ota/manifest.json");
        if(load_ota_manifest_path(path, out)) return out->valid;
    }

    snprintf(out->error, sizeof out->error, "no cached manifest");
    return false;
}

int lz_store_ota_manifest_selftest(char *buf, int n)
{
    if(!buf || n <= 0) return 0;
    static const char *good =
        "{\"schema\":\"limitlezz.ota_manifest.v1\",\"version\":\"0.97.0\","
        "\"channel\":\"beta\",\"board\":\"tdeck\","
        "\"firmware_url\":\"https://updates.limitlezz.example/tdeck/0.97.0/firmware.bin\","
        "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\","
        "\"size\":1539920,\"min_version\":\"0.96.0\","
        "\"notes_url\":\"https://updates.limitlezz.example/tdeck/0.97.0/notes\"}";
    static const char *bad_sha =
        "{\"schema\":\"limitlezz.ota_manifest.v1\",\"version\":\"0.97.0\","
        "\"channel\":\"beta\",\"board\":\"tdeck\","
        "\"firmware_url\":\"https://updates.limitlezz.example/tdeck/0.97.0/firmware.bin\","
        "\"sha256\":\"bad\",\"size\":1539920}";
    static const char *bad_size =
        "{\"schema\":\"limitlezz.ota_manifest.v1\",\"version\":\"0.97.0\","
        "\"channel\":\"beta\",\"board\":\"tdeck\","
        "\"firmware_url\":\"https://updates.limitlezz.example/tdeck/0.97.0/firmware.bin\","
        "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\","
        "\"size\":5242881}";

    lz_ota_manifest_t m;
    memset(&m, 0, sizeof m);
    bool ok_valid = lz_store_ota_manifest_parse(good, &m) && m.valid &&
                    m.size_bytes == 1539920u && strcmp(m.board, LZ_OTA_BOARD_TDECK) == 0;

    memset(&m, 0, sizeof m);
    bool ok_sha = !lz_store_ota_manifest_parse(bad_sha, &m) &&
                  strcmp(m.error, "bad sha256") == 0;
    char sha_error[48];
    snprintf(sha_error, sizeof sha_error, "%s", m.error);

    memset(&m, 0, sizeof m);
    bool ok_size = !lz_store_ota_manifest_parse(bad_size, &m) &&
                   strcmp(m.error, "bad size") == 0;

    bool pass = ok_valid && ok_sha && ok_size;
    return snprintf(buf, (size_t)n, "OTA manifest selftest: %s valid=%d invalid_error=\"%s\"",
                    pass ? "PASS" : "FAIL", ok_valid ? 1 : 0,
                    sha_error[0] ? sha_error : "-");
}

static bool package_there(const lz_local_app_t *app, char *err, int err_cap)
{
    int at = app && app->path[0] ? look(app->path) : LZ_AT_NOTHING;
    if(at != LZ_AT_DIR) set_err(err, err_cap, at < 0 ? CARD_ERR : "package missing");
    return at == LZ_AT_DIR;
}

bool lz_store_prepare_app_data(const lz_local_app_t *app, char *path_out, int path_cap,
                               char *err, int err_cap)
{
    if(path_out && path_cap > 0) path_out[0] = 0;
    set_err(err, err_cap, "");
    if(!g_persist) {
        set_err(err, err_cap, "storage unavailable");
        return false;
    }
    if(!package_there(app, err, err_cap)) return false;
    char data[128], retained[128], retained_data[160];
    path_join(data, sizeof data, app->path, "data");
    int d = look(data), k = LZ_AT_NOTHING;
    if(d == LZ_AT_NOTHING && !on_flash(app->path) &&
       app_retained_paths(app->id, retained, sizeof retained, retained_data, sizeof retained_data, NULL, 0))
        k = look(retained_data);
    if(d < 0 || k < 0) {                    /* an empty new folder would take the place of what is there */
        set_err(err, err_cap, CARD_ERR);
        return false;
    }
    if(k == LZ_AT_DIR) {
        lz_store_apps_changed();
        if(rename(retained_data, data) != 0) {
            lz_dbg_log(LZ_DBG_ERR, NULL, "store: rename failed %s", dbg_base(data));
            set_err(err, err_cap, "data restore failed");
            return false;
        }
        kept_name_path(retained_data, sizeof retained_data, retained);
        remove(retained_data);
        path_rmdir(retained);
    }
    if(!path_mkdir(data)) {
        set_err(err, err_cap, "data mkdir failed");
        return false;
    }
    if(path_out && path_cap > 0) snprintf(path_out, (size_t)path_cap, "%s", data);
    return true;
}

static bool uninstall_locked(const lz_local_app_t *app, bool keep_data, char *err, int err_cap);

bool lz_store_uninstall_local_app(const lz_local_app_t *app, bool keep_data,
                                  char *err, int err_cap)
{
    if(!apps_lock()) {
        set_err(err, err_cap, "an install is running");
        return false;
    }
    bool ok = uninstall_locked(app, keep_data, err, err_cap);
    apps_unlock();
    return ok;
}

static bool uninstall_locked(const lz_local_app_t *app, bool keep_data, char *err, int err_cap)
{
    lz_store_apps_changed();
    set_err(err, err_cap, "");
    if(!g_persist) {
        set_err(err, err_cap, "storage unavailable");
        return false;
    }
    char apps[128], data[128], retained[128], retained_data[160];
    lz_app_origin_t from;
    int at = app && app->id[0] && app->path[0] ? look(app->path) : LZ_AT_NOTHING;
    path_join(apps, sizeof apps, g_dir, "apps");
    /* gone, but not the note about it: the last try stopped there */
    bool rest = at == LZ_AT_NOTHING && app && safe_id(app->id) && origin_read(apps, app->id, &from) > 0;
    if(at != LZ_AT_DIR && !rest) {
        set_err(err, err_cap, at < 0 ? CARD_ERR : "package missing");
        return false;
    }
    if(!safe_id(app->id) || !app_path_in_primary_apps(app->path)) {
        set_err(err, err_cap, "not removable");
        return false;
    }

    path_join(data, sizeof data, app->path, "data");
    if(!app_retained_paths(app->id, retained, sizeof retained,
                           retained_data, sizeof retained_data,
                           err, err_cap))
        return false;
    int d = look(data), k = look(retained_data);
    if(d < 0 || k < 0) {                    /* the user decided about data, not about "cannot be read" */
        set_err(err, err_cap, CARD_ERR);
        return false;
    }
    /* data first: after a power cut the app is still there and can be removed again */
    if(!keep_data && (!remove_tree(data, err, err_cap) || !remove_tree(retained, err, err_cap))) return false;
    if(keep_data && d == LZ_AT_DIR) {
        /* an earlier try, or bringing it back, stopped half way: one folder with both names */
        int same = k == LZ_AT_DIR ? same_dir(data, retained_data) : 0;
        if(same < 0 || (same && !park_dir(apps, retained_data))) {
            set_err(err, err_cap, "retain failed");
            return false;
        }
        if(!remove_tree(retained, err, err_cap)) return false;
        if(!path_mkdir(retained)) {
            set_err(err, err_cap, "retain mkdir failed");
            return false;
        }
        kept_name_write(retained, app->name);
        if(rename(data, retained_data) != 0) {
            lz_dbg_log(LZ_DBG_ERR, NULL, "store: rename failed %s", dbg_base(data));
            set_err(err, err_cap, "retain failed");
            return false;
        }
    }

    if(!remove_tree(app->path, err, err_cap)) return false;
    k = look(retained_data);                /* the note stays with the data */
    if(k == LZ_AT_DIR || (k >= 0 && origin_forget(apps, app->id))) return true;
    set_err(err, err_cap, "remove failed");
    return false;
}

bool lz_store_app_data_usage(const lz_local_app_t *app, uint32_t *used, uint32_t *quota,
                             char *err, int err_cap)
{
    if(used) *used = 0;
    if(quota) *quota = LZ_LOCAL_APP_DATA_QUOTA_BYTES;
    set_err(err, err_cap, "");
    if(!package_there(app, err, err_cap)) return false;
    char data[128];
    path_join(data, sizeof data, app->path, "data");
    int at = look(data);
    if(at < 0) set_err(err, err_cap, CARD_ERR);
    if(at != LZ_AT_DIR) return at >= 0;
    int entries = 0;
    uint32_t total = 0;
    if(!app_data_usage_walk(data, 0, &entries, &total, err, err_cap)) return false;
    if(used) *used = total;
    return true;
}

static bool clear_app_data(const lz_local_app_t *app, char *err, int err_cap)
{
    if(!package_there(app, err, err_cap)) return false;
    if((app->permissions & LZ_APP_PERM_STORAGE) == 0) {
        set_err(err, err_cap, "storage not requested");
        return false;
    }

    char data[128];
    int entries = 0;
    return lz_store_prepare_app_data(app, data, sizeof data, err, err_cap) &&
           app_data_clear_walk(data, 0, &entries, err, err_cap);
}

bool lz_store_clear_app_data(const lz_local_app_t *app, char *err, int err_cap)
{
    lz_store_apps_changed();
    set_err(err, err_cap, "");
    if(!lz_card_use()) {
        set_err(err, err_cap, CARD_ERR);
        return false;
    }
    bool ok = clear_app_data(app, err, err_cap);
    lz_card_done();
    return ok;
}

/* SDK 0.1 launch shell: load bounded display metadata from the app entry file
 * without executing script code or granting hardware access. */
static bool start_local_app(const lz_local_app_t *app, lz_local_app_session_t *out)
{
    memset(out, 0, sizeof *out);
    out->runtime_budget_bytes = LZ_LOCAL_APP_RUNTIME_BUDGET_BYTES;
    if(!app || !app->id[0]) return app_session_fail(out, app, "missing app");
    out->permissions = app->permissions;
    snprintf(out->title, sizeof out->title, "%s", app->name[0] ? app->name : app->id);
    snprintf(out->status, sizeof out->status, "SDK %s foreground sandbox",
             app->api_version[0] ? app->api_version : "0.1");

    if((app->permissions & LZ_APP_PERM_DISPLAY) == 0)
        return app_session_fail(out, app, "display permission missing");
    char err[48];
    if(!package_there(app, err, sizeof err)) return app_session_fail(out, app, err);
    if(!safe_entry(app->entry))
        return app_session_fail(out, app, "unsafe entry");

    if(app->permissions & LZ_APP_PERM_STORAGE) {
        if(!lz_store_prepare_app_data(app, out->data_path, sizeof out->data_path,
                                      err, sizeof err))
            return app_session_fail(out, app, err[0] ? err : "storage unavailable");
        out->storage_ready = true;
        if(!lz_store_app_data_usage(app, &out->data_used_bytes, &out->data_quota_bytes,
                                    err, sizeof err))
            return app_session_fail(out, app, err[0] ? err : "data scan failed");
        if(out->data_used_bytes > out->data_quota_bytes)
            return app_session_fail(out, app, "data quota exceeded");
    }

    char entry_path[160];
    path_join(entry_path, sizeof entry_path, app->path, app->entry);
    uint32_t size;
    int at = lz_store_look(entry_path, &size);
    if(at != LZ_AT_FILE)
        return app_session_fail(out, app, at < 0 ? CARD_ERR : "missing entry file");
    if(api_version_scripted(app->api_version)) {         /* app_rt.c takes it from here */
        out->scripted = true;
        out->entry_source_bytes = size;
        return true;
    }
    if(size > LZ_LOCAL_APP_ENTRY_MAX)
        return app_session_fail(out, app, "entry too large");

    FILE *f = fopen(entry_path, "rb");
    char raw[LZ_LOCAL_APP_ENTRY_MAX + 1];
    size_t n = f ? fread(raw, 1, sizeof raw - 1, f) : 0;
    bool failed = !f || ferror(f);
    if(f) fclose(f);
    if(failed) return app_session_fail(out, app, CARD_ERR);
    raw[n] = 0;
    if(n == 0) return app_session_fail(out, app, "empty entry");
    out->entry_source_bytes = (uint32_t)n;
    out->entry_loaded = true;

    bool have_body = false;
    const char *p = raw;
    while(*p) {
        char line[128];
        size_t j = 0;
        while(p[j] && p[j] != '\n' && j + 1 < sizeof line) { line[j] = p[j]; j++; }
        line[j] = 0;

        const char *v;
        if((v = entry_value_for(line, "title")) != NULL) {
            clean_line_copy(out->title, sizeof out->title, v);
        } else if((v = entry_value_for(line, "status")) != NULL) {
            clean_line_copy(out->status, sizeof out->status, v);
        } else if((v = entry_value_for(line, "body")) != NULL ||
                  (v = entry_value_for(line, "text")) != NULL) {
            if(append_body_line(out->body, sizeof out->body, v)) have_body = true;
        } else if((v = entry_value_for(line, "action")) != NULL) {
            (void)add_session_action(out, v);
        } else {
            const char *q = skip_ws(line);
            if(!have_body && q[0] && strncmp(q, "--", 2) != 0 && q[0] != '#' &&
               strncmp(q, "return", 6) != 0) {
                if(append_body_line(out->body, sizeof out->body, q)) have_body = true;
            }
        }

        while(*p && *p != '\n') p++;
        if(*p == '\n') p++;
    }

    if(!out->body[0]) {
        if(app->summary[0]) snprintf(out->body, sizeof out->body, "%s", app->summary);
        else snprintf(out->body, sizeof out->body, "This local app opened in the safe SDK shell.");
    }
    if(!lz_local_app_runtime_within_budget(out)) return false;
    if(out->action_count > 0 && (app->permissions & LZ_APP_PERM_INPUT) == 0)
        return app_session_fail(out, app, "input permission missing");
    char effect_err[48];
    if(action_effect_error(out, effect_err, sizeof effect_err))
        return app_session_fail(out, app, effect_err);
    if(action_needs_storage(out) && !out->storage_ready)
        return app_session_fail(out, app, "storage permission missing");
    if(action_needs_notifications(out) && (out->permissions & LZ_APP_PERM_NOTIFICATIONS) == 0)
        return app_session_fail(out, app, "notifications permission missing");
    return true;
}

bool lz_store_start_local_app(const lz_local_app_t *app, lz_local_app_session_t *out)
{
    if(!out) return false;
    if(!lz_card_use()) {
        memset(out, 0, sizeof *out);
        return app_session_fail(out, app, CARD_ERR);
    }
    bool ok = start_local_app(app, out);
    lz_card_done();
    return ok;
}

bool lz_store_local_app_action(lz_local_app_session_t *session, int idx)
{
    if(!session) return false;
    if(session->error[0]) return false;
    if(idx < 0 || idx >= session->action_count) {
        app_session_fault(session, "action", "invalid action");
        return false;
    }
    session->fault[0] = 0;
    lz_local_app_action_t *a = &session->actions[idx];
    char key[20];
    uint32_t count = 0;
    if(effect_counter_key(a->effect, key, sizeof key)) {
        if(session->data_quota_bytes &&
           session->data_used_bytes + 16u > session->data_quota_bytes) {
            app_session_fault(session, "action", "storage quota exceeded");
            snprintf(session->status, sizeof session->status, "Storage quota exceeded");
            snprintf(session->body, sizeof session->body,
                     "Action could not write scoped app data.");
            session->action_last = (uint8_t)(idx + 1);
            return true;
        }
        if(!session->storage_ready || !counter_read_write(session->data_path, key, &count)) {
            app_session_fault(session, "action", "storage write failed");
            snprintf(session->status, sizeof session->status, "Action failed");
            snprintf(session->body, sizeof session->body,
                     "Action could not write scoped app data.");
            session->action_last = (uint8_t)(idx + 1);
            return true;
        }
        if(a->status[0]) template_count(session->status, sizeof session->status, a->status, count);
        if(a->body[0]) template_count(session->body, sizeof session->body, a->body, count);
        refresh_session_data_usage(session);
    } else {
        if(a->status[0]) snprintf(session->status, sizeof session->status, "%s", a->status);
        if(a->body[0]) snprintf(session->body, sizeof session->body, "%s", a->body);
    }
    session->action_last = (uint8_t)(idx + 1);
    (void)lz_local_app_runtime_within_budget(session);
    return true;
}

void lz_store_stop_local_app(lz_local_app_session_t *session)
{
    if(session) memset(session, 0, sizeof *session);
}

/* addr strings can contain '!' etc; keep alnum only in filenames */
static void log_name(char *out, size_t n, const char *addr)
{
    char clean[16];
    int j = 0;
    for(int i = 0; addr[i] && j < 12; i++) {
        char c = addr[i];
        if((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
            clean[j++] = c;
    }
    clean[j] = 0;
    snprintf(out, n, "m_%s.log", clean);
}

/* ---- per-thread logs ----
 * v1: [u8 self][u32 ts][u16 len][text]
 * v2: [u8 self][u32 ts][u16 len|0x8000][u8 status][u32 pkt_id][text]
 * v3: [u8 self][u32 ts][u16 len|0xc000][u8 status][u32 pkt_id]
 *     [u8 retries][u8 fail_reason][text]
 *
 * Text is capped below 0x4000 bytes, so the top two bits can mark records
 * that carry sent-DM delivery metadata.
 */
#define LZ_LOG_EXTENDED 0x8000u
#define LZ_LOG_DELIVERY_META 0x4000u
#define LZ_LOG_LEN_MASK 0x3FFFu

/* `was`: see unsaved_t. In: from an earlier try. Out: from this one */
static bool log_append(const char *addr, const lz_msg_rt *m, long *was)
{
    char name[24], path[128];
    log_name(name, sizeof name, addr);
    path_for(path, sizeof path, name);

    /* Pack the whole record [u8 self][u32 ts][u16 len][text] and write it in a
     * single fwrite: a short write then leaves at most a clean truncation at
     * EOF (which load_tail tolerates) rather than a half-record that desyncs
     * every following message. */
    uint16_t len = (uint16_t)strlen(m->text);
    if(len > LZ_TEXT_MAX) len = LZ_TEXT_MAX;
    bool extended = m->self && (m->status != LZ_MSG_NONE || m->pkt_id != 0);
    bool meta = extended;       /* reserve in-place update bytes for new DMs */
    uint16_t len_field = len | (extended ? LZ_LOG_EXTENDED : 0)
                             | (meta ? LZ_LOG_DELIVERY_META : 0);
    uint8_t rec[1 + 4 + 2 + 1 + 4 + 2 + LZ_TEXT_MAX];
    size_t n = 0;
    rec[n++] = m->self ? 1 : 0;
    memcpy(rec + n, &m->ts, 4); n += 4;
    memcpy(rec + n, &len_field, 2); n += 2;
    if(extended) {
        rec[n++] = m->status;
        memcpy(rec + n, &m->pkt_id, 4); n += 4;
        if(meta) {
            rec[n++] = m->retries;
            rec[n++] = m->fail_reason;
        }
    }
    memcpy(rec + n, m->text, len); n += len;

    bool ok = false;
    struct stat st;
    bool known = stat(path, &st) == 0;
    long start = known ? (long)st.st_size : 0;
    known = known || not_there();
    if(known && *was >= 0 && start > *was && start - *was <= (long)n) {
        if(truncate(path, *was) != 0) return false;      /* the card said no, but took some or all of it */
        start = *was;
    }
    if(known) *was = start;
    for(int tries = 0; tries < 2 && !ok; tries++) {
        FILE *f = fopen(path, "ab");
        if(!f) continue;
        ok = fwrite(rec, 1, n, f) == (size_t)n;   /* one record, one write */
        if(fclose(f) != 0) ok = false;
        if(ok) break;
        /* Take off what a failed try left of this record, or everything after it
         * would be misread. Never more than that: the rest is history. */
        if(!known || stat(path, &st) != 0) break;
        long left = (long)st.st_size - start;
        if(left < 0 || left > (long)n || (left && truncate(path, start) != 0)) break;
    }
    if(ok && extended) sent_hint_put(name, m->pkt_id, start);
    lz_dbg_log(ok ? LZ_DBG_SYS : LZ_DBG_ERR, NULL,
               ok ? "store: msg saved %s" : "store: write failed %s", name);
    return ok;
}

static bool unsaved_in(const char *addr, int n)      /* one of this chat among the first n? */
{
    while(n-- > 0) if(strcmp(g_unsaved[n].addr, addr) == 0) return true;
    return false;
}

static lz_msg_rt *unsaved_find(const char *addr, uint32_t pkt_id)
{
    for(int i = 0; i < g_unsaved_n; i++)
        if(g_unsaved[i].m.self && g_unsaved[i].m.pkt_id == pkt_id && strcmp(g_unsaved[i].addr, addr) == 0) return &g_unsaved[i].m;
    return NULL;
}

static void unsaved_del(int i)
{
    g_unsaved_n--;
    memmove(&g_unsaved[i], &g_unsaved[i + 1], (size_t)(g_unsaved_n - i) * sizeof *g_unsaved);
    if(g_unsaved_i > i) g_unsaved_i--;
}

static void unsaved_add(const char *addr, const lz_msg_rt *m, long was)
{
    if(!g_unsaved && !(g_unsaved = (unsaved_t *)lz_cold_calloc(UNSAVED_MAX, sizeof *g_unsaved))) return;
    if(g_unsaved_n == UNSAVED_MAX) {        /* the oldest of the busiest chat: no channel pushes out a private message */
        int drop = 0, most = 0;
        for(int i = 0; i < g_unsaved_n; i++) {
            int n = 0;
            for(int k = i; k < g_unsaved_n; k++) n += strcmp(g_unsaved[k].addr, g_unsaved[i].addr) == 0;
            if(n > most) { most = n; drop = i; }
        }
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: too many messages wait, the oldest of %s is lost", g_unsaved[drop].addr);
        unsaved_del(drop);
    }
    unsaved_t *u = &g_unsaved[g_unsaved_n++];
    snprintf(u->addr, sizeof u->addr, "%s", addr);
    u->was = was;
    u->m = *m;
    u->m.sent_ms = 0;                       /* as if it had been read from the card */
}

void lz_store_append(const char *addr, const lz_msg_rt *m)
{
    if(!g_persist) return;
    long was = -1;
    if(unsaved_in(addr, g_unsaved_n) || !log_append(addr, m, &was)) unsaved_add(addr, m, was);
}

int lz_store_unsaved(void) { return g_unsaved_n; }

bool lz_store_save_unsaved(void)
{
    while(g_unsaved_i < g_unsaved_n) {
        unsaved_t *u = &g_unsaved[g_unsaved_i];
        if(unsaved_in(u->addr, g_unsaved_i)) { g_unsaved_i++; continue; }    /* the one before it was refused */
        if(log_append(u->addr, &u->m, &u->was)) { unsaved_del(g_unsaved_i); return true; }
        if(!lz_store_card_works()) break;                                    /* no use to try the others */
        g_unsaved_i++;
        return true;
    }
    g_unsaved_i = 0;
    return false;
}

static void msgs_reverse(lz_msg_rt *m, int from, int to)
{
    for(to--; from < to; from++, to--) { lz_msg_rt t = m[from]; m[from] = m[to]; m[to] = t; }
}

/* stream the log once, keep the last `cap` records in the caller's ring;
 * returns count stored (ring is in arrival order) */
static int log_tail(const char *addr, lz_msg_rt *ring, int cap)
{
    if(!g_persist) return 0;
    char name[24], path[128];
    log_name(name, sizeof name, addr);
    path_for(path, sizeof path, name);
    FILE *f = fopen(path, "rb");
    if(!f && !not_there()) lz_dbg_log(LZ_DBG_ERR, NULL, "store: %s cannot be read, the chat looks empty", name);
    if(!f) return 0;
    setvbuf(f, NULL, _IOFBF, 4096);      /* the first load reads the whole log; the default is 128 bytes */

    int head = 0, count = 0;
    long pos = 0, offs[LZ_TAIL_MAX];            /* record start of each ring slot */
    long *hint = cap == LZ_TAIL_MAX ? tail_hint(name) : NULL;
    if(hint && *hint > 0) {                     /* skip history older than the last tail */
        if(fseek(f, 0, SEEK_END) == 0 && ftell(f) >= *hint) pos = *hint;
        fseek(f, pos, SEEK_SET);
    }
    for(;;) {
        uint8_t self;
        uint32_t ts;
        uint16_t len_field;
        if(fread(&self, 1, 1, f) != 1) break;
        if(fread(&ts, 4, 1, f) != 1) break;
        if(fread(&len_field, 2, 1, f) != 1) break;
        bool extended = (len_field & LZ_LOG_EXTENDED) != 0;
        bool meta = (len_field & LZ_LOG_DELIVERY_META) != 0;
        uint16_t len = len_field & LZ_LOG_LEN_MASK;
        uint8_t status = LZ_MSG_NONE;
        uint8_t retries = 0;
        uint8_t fail_reason = LZ_FAIL_NONE;
        uint32_t pkt_id = 0;
        if(extended) {
            if(fread(&status, 1, 1, f) != 1) break;
            if(fread(&pkt_id, 4, 1, f) != 1) break;
            if(meta) {
                if(fread(&retries, 1, 1, f) != 1) break;
                if(fread(&fail_reason, 1, 1, f) != 1) break;
            }
        }
        if(hint) offs[head] = pos;
        if(self && status == LZ_MSG_SENDING) sent_hint_put(name, pkt_id, pos);
        pos += 1 + 4 + 2 + (extended ? 5 : 0) + (extended && meta ? 2 : 0) + len;
        lz_msg_rt *slot = &ring[head];
        head = (head + 1) % cap;
        if(count < cap) count++;
        memset(slot, 0, sizeof *slot);
        slot->self = self != 0;
        slot->ts = ts;
        slot->status = status;
        slot->retries = retries;
        slot->fail_reason = fail_reason;
        slot->pkt_id = pkt_id;
        size_t rd = len < LZ_TEXT_MAX - 1 ? len : LZ_TEXT_MAX - 1;
        if(fread(slot->text, 1, rd, f) != rd) { count--; break; }
        slot->text[rd] = 0;
        if(rd < len) fseek(f, len - rd, SEEK_CUR);   /* oversized record: skip rest */
    }
    if(ferror(f)) lz_dbg_log(LZ_DBG_ERR, NULL, "store: %s can only be read in part", name);
    fclose(f);
    if(hint && count == cap) *hint = offs[head];

    /* un-rotate: oldest first */
    if(count == cap && head != 0) {
        msgs_reverse(ring, 0, head);             /* a rotation is three reversals */
        msgs_reverse(ring, head, cap);
        msgs_reverse(ring, 0, cap);
    }
    lz_dbg_log(LZ_DBG_SYS, NULL, "store: loaded %d msgs %s", count, name);
    return count;
}

int lz_store_load_tail(const char *addr, lz_msg_rt *ring, int cap)
{
    int n = log_tail(addr, ring, cap);
    for(int i = 0; i < g_unsaved_n; i++) {
        if(strcmp(g_unsaved[i].addr, addr) != 0) continue;
        if(n == cap) memmove(ring, ring + 1, (size_t)--n * sizeof *ring);
        ring[n++] = g_unsaved[i].m;
    }
    return n;
}

bool lz_store_find_delivery(const char *addr, uint32_t pkt_id, lz_msg_rt *out)
{
    if(!g_persist || !pkt_id || !out) return false;
    lz_msg_rt *u = unsaved_find(addr, pkt_id);
    if(u) { *out = *u; return true; }
    char name[24], path[128];
    log_name(name, sizeof name, addr);
    path_for(path, sizeof path, name);
    FILE *f = fopen(path, "rb");
    if(!f) return false;

    bool ok = false;
    long hint = sent_hint(name, pkt_id);
    bool hinted = hint >= 0;
    if(hinted) fseek(f, hint, SEEK_SET);
    for(;;) {
        uint8_t self;
        uint32_t ts;
        uint16_t len_field;
        if(fread(&self, 1, 1, f) != 1) break;
        if(fread(&ts, 4, 1, f) != 1) break;
        if(fread(&len_field, 2, 1, f) != 1) break;
        bool extended = (len_field & LZ_LOG_EXTENDED) != 0;
        bool meta = (len_field & LZ_LOG_DELIVERY_META) != 0;
        uint16_t len = len_field & LZ_LOG_LEN_MASK;
        uint8_t status = LZ_MSG_NONE;
        uint8_t retries = 0;
        uint8_t fail_reason = LZ_FAIL_NONE;
        uint32_t rec_pkt_id = 0;

        if(extended) {
            if(fread(&status, 1, 1, f) != 1) break;
            if(fread(&rec_pkt_id, 4, 1, f) != 1) break;
            if(meta) {
                if(fread(&retries, 1, 1, f) != 1) break;
                if(fread(&fail_reason, 1, 1, f) != 1) break;
            }
        }

        if(self && rec_pkt_id == pkt_id) {
            memset(out, 0, sizeof *out);
            out->self = true;
            out->ts = ts;
            out->status = status;
            out->retries = retries;
            out->fail_reason = fail_reason;
            out->pkt_id = rec_pkt_id;
            size_t rd = len < LZ_TEXT_MAX - 1 ? len : LZ_TEXT_MAX - 1;
            if(fread(out->text, 1, rd, f) != rd) break;
            out->text[rd] = 0;
            ok = true;
            break;
        }

        if(hinted) {            /* not there after all: read from the top */
            hinted = false;
            if(fseek(f, 0, SEEK_SET) != 0) break;
            continue;
        }
        if(fseek(f, len, SEEK_CUR) != 0) break;
    }
    fclose(f);
    return ok;
}

/* 1 = updated, 0 = no such message, -1 = the card refused */
static int update_delivery_once(const char *addr, uint32_t old_pkt_id,
                                uint32_t new_pkt_id, uint8_t status,
                                uint8_t retries, uint8_t fail_reason)
{
    char name[24], path[128];
    log_name(name, sizeof name, addr);
    path_for(path, sizeof path, name);
    FILE *f = fopen(path, "r+b");
    if(!f) return not_there() ? 0 : -1;     /* no history saved for this chat: normal */

    bool ok = false, wrote = false;
    long at = 0;
    long hint = sent_hint(name, old_pkt_id);
    bool hinted = hint >= 0;
    if(hinted) fseek(f, hint, SEEK_SET);
    for(;;) {
        uint8_t self;
        uint32_t ts;
        uint16_t len_field;
        if(fread(&self, 1, 1, f) != 1) break;
        if(fread(&ts, 4, 1, f) != 1) break;
        if(fread(&len_field, 2, 1, f) != 1) break;
        bool extended = (len_field & LZ_LOG_EXTENDED) != 0;
        bool meta = (len_field & LZ_LOG_DELIVERY_META) != 0;
        uint16_t len = len_field & LZ_LOG_LEN_MASK;

        if(extended) {
            long status_pos = ftell(f);
            uint8_t rec_status;
            uint32_t rec_pkt_id;
            if(fread(&rec_status, 1, 1, f) != 1) break;
            if(fread(&rec_pkt_id, 4, 1, f) != 1) break;
            if(self && rec_pkt_id == old_pkt_id) {
                fseek(f, status_pos, SEEK_SET);
                wrote = fwrite(&status, 1, 1, f) == 1 && fwrite(&new_pkt_id, 4, 1, f) == 1;
                if(meta) wrote = wrote && fwrite(&retries, 1, 1, f) == 1 && fwrite(&fail_reason, 1, 1, f) == 1;
                at = status_pos - 7;
                ok = true;
                break;
            }
        }
        if(hinted) {            /* not there after all: read from the top */
            hinted = false;
            if(fseek(f, 0, SEEK_SET) != 0) break;
            continue;
        }
        /* non-matching extended-meta records carry 2 trailing metadata bytes
         * (retries, fail_reason) that we did NOT consume above; skip them too
         * or the scan desyncs and every later record is misread. */
        if(fseek(f, len + (extended && meta ? 2 : 0), SEEK_CUR) != 0) break;
    }
    bool failed = ferror(f) != 0;
    if(fclose(f) != 0) wrote = false;
    if(ok ? !wrote : failed) return -1;
    if(ok) sent_hint_put(name, new_pkt_id, at);
    return ok;
}

bool lz_store_update_delivery(const char *addr, uint32_t old_pkt_id,
                              uint32_t new_pkt_id, uint8_t status,
                              uint8_t retries, uint8_t fail_reason)
{
    if(!g_persist || !old_pkt_id) return false;
    lz_msg_rt *u = unsaved_find(addr, old_pkt_id);
    if(u) { u->pkt_id = new_pkt_id; u->status = status; u->retries = retries; u->fail_reason = fail_reason; return true; }
    int r = update_delivery_once(addr, old_pkt_id, new_pkt_id, status, retries, fail_reason);
    if(r < 0) r = update_delivery_once(addr, old_pkt_id, new_pkt_id, status, retries, fail_reason);
    if(r < 0) lz_dbg_log(LZ_DBG_ERR, NULL, "store: delivery state not saved");
    return r > 0;
}

/* ---- thread index ---- */

/* Names come from the mesh with anything in them, and the files have one line per
 * entry with | between the fields. */
static const char *one_line(char *out, size_t cap, const char *in, bool field)
{
    snprintf(out, cap, "%s", in);
    for(char *p = out; *p; p++) {
        if((unsigned char)*p < 32) *p = ' ';
        else if(field && *p == '|') *p = '/';
    }
    return out;
}

/* Private channels are not in threads.idx. A version that does not know them would take such
 * a chat for LongFast, and what is typed there would go out for all to read. */
static bool threads_save(const lz_thread_rt *t, int n, bool priv, unsigned file, const char *name)
{
    if(!g_persist) return true;
    if(g_held & file) return false;
    char path[128], tmp[132];
    path_for(path, sizeof path, name);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = save_begin(tmp, path);
    if(!f) return false;
    for(int i = 0; i < n; i++) {
        if((t[i].chan != 0) != priv || t[i].left) continue;
        char text[sizeof t[i].last_text], tname[sizeof t[i].name];
        one_line(text, sizeof text, t[i].last_text, false);
        /* the public channel is called like the preset; an older version knows only this one */
        one_line(tname, sizeof tname, strcmp(t[i].addr, "longfast") ? t[i].name : "LongFast", true);
        fprintf(f, "%s|%d|%u|%u|%d|%d|%s|%s|%s\n",
                t[i].addr, (int)t[i].net, (unsigned)t[i].node_num,
                (unsigned)t[i].last_ts, t[i].unread, t[i].messageable ? 1 : 0,
                t[i].path, tname, text);
    }
    return commit_tmp(f, tmp, path, file);
}

bool lz_store_save_threads(const lz_thread_rt *t, int n) { return threads_save(t, n, false, LZ_FILE_THREADS, "threads.idx"); }
bool lz_store_save_chats(const lz_thread_rt *t, int n)   { return threads_save(t, n, true, LZ_FILE_CHATS, "mt_chats.idx"); }

static char *field(char **cur)
{
    char *s = *cur;
    if(!s) return NULL;
    char *bar = strchr(s, '|');
    if(bar) { *bar = 0; *cur = bar + 1; }
    else *cur = NULL;
    return s;
}

extern bool lz_store_secret_save_wifi(const char *ssid, const char *pass, int autoconnect) __attribute__((weak));
extern bool lz_store_secret_load_wifi(char *ssid, int sn, char *pass, int pn, int *autoconnect) __attribute__((weak));

static void remove_legacy_wifi_file(void)
{
    if(!g_persist) return;
    char path[128];
    path_for(path, sizeof path, "wifi.cfg");
    remove(path);
}

/* ---- device PIN verifier ----
 *
 * First Phase 12 security increment. This stores only a salted, iterated
 * verifier for an optional device PIN. It does not encrypt user data yet.
 */

static bool is_hex_n(const char *s, int n)
{
    if(!s) return false;
    for(int i = 0; i < n; i++) {
        char c = s[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F');
        if(!ok) return false;
    }
    return s[n] == 0;
}

static void hex32(char out[65], const uint8_t in[32])
{
    static const char *h = "0123456789abcdef";
    for(int i = 0; i < 32; i++) {
        out[i * 2] = h[in[i] >> 4];
        out[i * 2 + 1] = h[in[i] & 15];
    }
    out[64] = 0;
}

static void set_security_err(char *err, int cap, const char *msg)
{
    if(err && cap > 0) snprintf(err, (size_t)cap, "%s", msg ? msg : "security error");
}

static bool valid_pin(const char *pin, char *err, int cap)
{
    if(!pin) {
        set_security_err(err, cap, "missing PIN");
        return false;
    }
    int n = (int)strlen(pin);
    if(n < LZ_SECURITY_PIN_MIN || n > LZ_SECURITY_PIN_MAX) {
        set_security_err(err, cap, "PIN length must be 4-12 digits");
        return false;
    }
    for(int i = 0; i < n; i++) {
        if(pin[i] < '0' || pin[i] > '9') {
            set_security_err(err, cap, "PIN must use digits only");
            return false;
        }
    }
    set_security_err(err, cap, "");
    return true;
}

static uint32_t security_random32(void)
{
#ifdef LZ_TARGET_TDECK
    return esp_random();
#else
    static uint32_t ctr = 0x6c7a5049u;
    uintptr_t mix = (uintptr_t)&ctr ^ (uintptr_t)g_dir;
    uint32_t t = (uint32_t)time(NULL);
    ctr = ctr * 1664525u + 1013904223u + t + (uint32_t)mix;
    return ctr ^ (uint32_t)(mix >> 16);
#endif
}

static void security_make_salt(char out[17])
{
    uint8_t raw[8];
    uint32_t a = security_random32();
    uint32_t b = security_random32();
    memcpy(raw, &a, 4);
    memcpy(raw + 4, &b, 4);
    static const char *h = "0123456789abcdef";
    for(int i = 0; i < 8; i++) {
        out[i * 2] = h[raw[i] >> 4];
        out[i * 2 + 1] = h[raw[i] & 15];
    }
    out[16] = 0;
}

static void security_pin_kdf(const char *pin, const char *salt, uint32_t rounds, char out_hex[65])
{
    uint8_t digest[32];
    lz_sha256_ctx c;
    lz_sha256_init(&c);
    lz_sha256_update(&c, (const uint8_t *)"limitlezz.pin.v1", 16);
    lz_sha256_update(&c, (const uint8_t *)salt, strlen(salt));
    lz_sha256_update(&c, (const uint8_t *)pin, strlen(pin));
    lz_sha256_final(&c, digest);

    if(rounds < 1) rounds = 1;
    for(uint32_t i = 1; i < rounds; i++) {
        uint8_t ctr[4];
        ctr[0] = (uint8_t)(i & 0xFF);
        ctr[1] = (uint8_t)((i >> 8) & 0xFF);
        ctr[2] = (uint8_t)((i >> 16) & 0xFF);
        ctr[3] = (uint8_t)((i >> 24) & 0xFF);
        lz_sha256_init(&c);
        lz_sha256_update(&c, digest, sizeof digest);
        lz_sha256_update(&c, (const uint8_t *)salt, strlen(salt));
        lz_sha256_update(&c, ctr, sizeof ctr);
        lz_sha256_final(&c, digest);
    }
    hex32(out_hex, digest);
}

typedef struct { char salt[17], verifier[65]; uint32_t rounds; } pin_rec_t;

static bool security_parse(const char *text, void *out)
{
    char line[LZ_LINE_MAX];
    snprintf(line, sizeof line, "%s", text);
    char *cur = line;
    char *ver = field(&cur), *kind = field(&cur), *roundf = field(&cur),
         *saltf = field(&cur), *hashf = cur;
    char *rend = NULL;
    unsigned long r = roundf ? strtoul(roundf, &rend, 10) : 0;
    bool ok = ver && strcmp(ver, "1") == 0 &&
              kind && strcmp(kind, "pin-sha256") == 0 &&
              roundf && saltf && hashf &&
              is_hex_n(saltf, 16) && is_hex_n(hashf, 64) &&
              rend && *rend == 0 &&
              r >= 1 && r <= 65536u;
    if(ok && out) {
        pin_rec_t *p = (pin_rec_t *)out;
        snprintf(p->salt, sizeof p->salt, "%s", saltf);
        snprintf(p->verifier, sizeof p->verifier, "%s", hashf);
        p->rounds = (uint32_t)r;
    }
    return ok;
}

static bool security_load(char salt[17], char verifier[65], uint32_t *rounds,
                          lz_security_status_t *status)
{
    if(status) {
        memset(status, 0, sizeof *status);
        status->valid = true;
        snprintf(status->error, sizeof status->error, "not configured");
    }
    if(!g_persist) {
        if(status) snprintf(status->error, sizeof status->error, "storage unavailable");
        return false;
    }
    pin_rec_t rec;
    int got = line_load("security.cfg", security_parse, &rec);
    if(got == LINE_NONE) return false;
    if(got != LINE_GOOD) {
        if(status) {
            char path[128];
            struct stat st;
            path_for(path, sizeof path, "security.cfg");
            status->configured = true;
            status->valid = false;
            snprintf(status->error, sizeof status->error, "%s",
                     got == LINE_ERROR ? "verifier cannot be read" :
                     stat(path, &st) == 0 && st.st_size == 0 ? "empty verifier" : "corrupt verifier");
        }
        return false;
    }
    if(salt) snprintf(salt, 17, "%s", rec.salt);
    if(verifier) snprintf(verifier, 65, "%s", rec.verifier);
    if(rounds) *rounds = rec.rounds;
    if(status) {
        status->configured = true;
        status->valid = true;
        status->rounds = rec.rounds;
        snprintf(status->salt, sizeof status->salt, "%s", rec.salt);
        snprintf(status->error, sizeof status->error, "ok");
    }
    return true;
}

bool lz_store_security_status(lz_security_status_t *out)
{
    return security_load(NULL, NULL, NULL, out);
}

bool lz_store_security_set_pin(const char *pin, char *err, int err_cap)
{
    if(!valid_pin(pin, err, err_cap)) return false;
    if(!g_persist) {
        set_security_err(err, err_cap, "storage unavailable");
        return false;
    }
    char salt[17], verifier[65];
    security_make_salt(salt);
    security_pin_kdf(pin, salt, LZ_SECURITY_KDF_ROUNDS, verifier);

    char line[LZ_LINE_MAX];
    snprintf(line, sizeof line, "1|pin-sha256|%u|%s|%s\n",
             (unsigned)LZ_SECURITY_KDF_ROUNDS, salt, verifier);
    if(!line_save(0, "security.cfg", line, security_parse)) {
        set_security_err(err, err_cap, "verifier save failed");
        return false;
    }
    set_security_err(err, err_cap, "ok");
    return true;
}

bool lz_store_security_check_pin(const char *pin)
{
    if(!valid_pin(pin, NULL, 0)) return false;
    char salt[17], verifier[65], probe[65];
    uint32_t rounds = 0;
    if(!security_load(salt, verifier, &rounds, NULL)) return false;
    security_pin_kdf(pin, salt, rounds, probe);
    unsigned diff = 0;
    for(int i = 0; i < 64; i++) diff |= (unsigned char)(probe[i] ^ verifier[i]);
    return diff == 0;
}

bool lz_store_security_clear_pin(const char *pin, char *err, int err_cap)
{
    lz_security_status_t st;
    bool configured = security_load(NULL, NULL, NULL, &st);
    if(st.configured && !st.valid) {
        set_security_err(err, err_cap, st.error);
        return false;
    }
    if(!configured) {
        set_security_err(err, err_cap, "not configured");
        return true;
    }
    if(!lz_store_security_check_pin(pin)) {
        set_security_err(err, err_cap, "PIN rejected");
        return false;
    }
    char path[128], tmp[132];
    path_for(path, sizeof path, "security.cfg");
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    remove(tmp);                         /* first, or it would bring the PIN back */
    remove(path);
    set_security_err(err, err_cap, "ok");
    return true;
}

int lz_store_security_selftest(char *buf, int n)
{
    if(!buf || n <= 0) return 0;
    char err[64] = {0};
    char a[65], b[65], c[65];
    security_pin_kdf("123456", "0011223344556677", 32, a);
    security_pin_kdf("123456", "0011223344556677", 32, b);
    security_pin_kdf("123457", "0011223344556677", 32, c);
    bool pass = valid_pin("1234", err, sizeof err) &&
                !valid_pin("12ab", err, sizeof err) &&
                strcmp(a, b) == 0 && strcmp(a, c) != 0 && is_hex_n(a, 64);
    return snprintf(buf, (size_t)n, "PIN verifier selftest: %s min=%d max=%d rounds=%u",
                    pass ? "PASS" : "FAIL", LZ_SECURITY_PIN_MIN,
                    LZ_SECURITY_PIN_MAX, (unsigned)LZ_SECURITY_KDF_ROUNDS);
}

/* Damage only shows in what no version ever wrote: zeros inside a line (they hide
 * the rest of it), or an erased sector, longer than any name or text. A line that
 * just makes no sense can be the rest of a name with a line break in it, which older
 * versions wrote as it was. */
static bool line_damaged(const char *line, int cap, FILE *f)
{
    int n = (int)strlen(line), run = 0;
    if(n < cap - 1 && (!n || line[n - 1] != '\n') && !feof(f)) return true;
    for(int i = 0; i < n; i++) {
        run = (unsigned char)line[i] == 0xFF ? run + 1 : 0;
        if(run >= 128) return true;
    }
    return false;
}

/* What could be read is returned in any case; lz_store_held() tells if that is all. */
static int threads_load(lz_thread_rt *out, int cap, bool priv, unsigned file, const char *fname)
{
    if(!g_persist) return 0;
    char path[128];
    path_for(path, sizeof path, fname);
    bool failed, bad = false;
    FILE *f = open_or_tmp(path, &failed);
    lz_store_hold(file, failed, fname);
    if(!f) return 0;
    char line[256];
    int n = 0;
    while(n < cap && fgets(line, sizeof line, f) && !ferror(f)) {
        bool blank = line[0] == '\n' || line[0] == '\r';
        bad = bad || line_damaged(line, sizeof line, f);
        line[strcspn(line, "\r\n")] = 0;
        if(blank) continue;
        char *cur = line;
        char *addr = field(&cur), *net = field(&cur), *num = field(&cur),
             *ts = field(&cur), *unread = field(&cur), *msgable = field(&cur),
             *pathf = field(&cur), *name = field(&cur), *text = cur;
        if(!addr || !net || !num || !ts || !unread || !msgable || !pathf || !name || !text) continue;
        uint32_t chan = 0;
        if(priv && (strncmp(addr, "ch", 2) || !(chan = (uint32_t)strtoul(addr + 2, NULL, 16)))) continue;
        lz_thread_rt *t = &out[n++];
        memset(t, 0, sizeof *t);
        snprintf(t->addr, sizeof t->addr, "%s", addr);
        t->net = atoi(net) == 1 ? LZ_NET_MC : LZ_NET_MT;
        t->node_num = (uint32_t)strtoul(num, NULL, 10);
        t->last_ts = (uint32_t)strtoul(ts, NULL, 10);
        t->unread = atoi(unread);
        t->messageable = atoi(msgable) != 0;
        t->is_channel = (t->node_num == LZ_BROADCAST);   /* broadcast = channel */
        if(priv) { t->chan = chan; t->is_channel = true; t->node_num = 0; t->net = LZ_NET_MT; }
        snprintf(t->path, sizeof t->path, "%s", pathf);
        snprintf(t->name, sizeof t->name, "%s", name);
        snprintf(t->last_text, sizeof t->last_text, "%s", text);
    }
    lz_store_hold(file, ferror(f) != 0, fname);
    fclose(f);
    if(bad) lz_store_damaged(file, fname);
    return n;
}

int lz_store_load_threads(lz_thread_rt *out, int cap) { return threads_load(out, cap, false, LZ_FILE_THREADS, "threads.idx"); }
int lz_store_load_chats(lz_thread_rt *out, int cap)   { return threads_load(out, cap, true, LZ_FILE_CHATS, "mt_chats.idx"); }

/* ---- keys of the private Meshtastic channels, see mt_channels.c ---- */
static bool wide_ready(lz_line_fn parse)
{
    if(!g_wide) g_wide = (char *)lz_cold_calloc(2, LZ_WIDE_MAX);
    g_wide_parse = parse;
    return g_wide != NULL;
}

/* 1 = read, 0 = no file, or a damaged one (it is kept), -1 = cannot be read, or no card */
int lz_store_load_channels(lz_line_fn parse, void *out)
{
    if(!g_persist || !wide_ready(parse)) return -1;
    if(line_get(LZ_FILE_CHANNELS, "mt_chan.cfg", parse, out)) return 1;
    return g_held & LZ_FILE_CHANNELS ? -1 : 0;
}

bool lz_store_save_channels(const char *text, lz_line_fn parse)
{
    return wide_ready(parse) && line_save(LZ_FILE_CHANNELS, "mt_chan.cfg", text, parse);
}

/* ---- own position and where it is shared, see mt_position.c. Returns as above ---- */
int lz_store_load_position(lz_line_fn parse, void *out)
{
    if(!g_persist) return -1;
    if(line_get(LZ_FILE_POSITION, "mt_pos.cfg", parse, out)) return 1;
    return g_held & LZ_FILE_POSITION ? -1 : 0;
}

bool lz_store_save_position(const char *text, lz_line_fn parse)
{
    return line_save(LZ_FILE_POSITION, "mt_pos.cfg", text, parse);
}

/* ---- identity (set once during onboarding) ---- */

typedef struct { char *longn, *shortn; int ln, sn; } identity_out_t;

static bool identity_parse(const char *line, void *out)
{
    const char *bar = strchr(line, '|');
    if(!bar || bar == line) return false;
    if(out) {
        identity_out_t *o = (identity_out_t *)out;
        snprintf(o->longn, (size_t)o->ln, "%.*s", (int)(bar - line), line);
        snprintf(o->shortn, (size_t)o->sn, "%s", bar + 1);
    }
    return true;
}

void lz_store_save_identity(const char *longn, const char *shortn)
{
    char line[LZ_LINE_MAX], ln[64], sn[32];
    snprintf(line, sizeof line, "%s|%s\n", one_line(ln, sizeof ln, longn, true), one_line(sn, sizeof sn, shortn, true));
    line_save(LZ_FILE_IDENTITY, "identity.txt", line, identity_parse);
}

bool lz_store_load_identity(char *longn, int ln, char *shortn, int sn)
{
    identity_out_t o = { longn, shortn, ln, sn };
    return line_get(LZ_FILE_IDENTITY, "identity.txt", identity_parse, &o);
}

/* ---- user settings ---- */

static bool settings_parse_line(const char *line, lz_user_settings_t *s);
static bool settings_parse(const char *line, void *out)
{
    lz_user_settings_t scratch;
    return settings_parse_line(line, out ? (lz_user_settings_t *)out : &scratch);
}

void lz_store_save_settings(const lz_user_settings_t *s)
{
    if(!g_persist || !s) return;
    char line[LZ_LINE_MAX];
    snprintf(line, sizeof line, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n",
            LZ_SETTINGS_SCHEMA_VERSION,
            s->net_mt ? 1 : 0, s->net_mc ? 1 : 0, lz_airtime_mode_clamp(s->airtime),
            s->tx, s->gps ? 1 : 0,
            s->bright, s->timeout, s->kb_light, s->tz_idx,
            s->clock24 ? 1 : 0, s->save ? 1 : 0, s->developer ? 1 : 0,
            lz_app_source_clamp(s->app_source),
            (s->look >= 0 && s->look <= 2) ? s->look : 0,
            (s->mc_path >= 0 && s->mc_path <= 2) ? s->mc_path : 0,
            s->mt_preset, s->mt_slot);
    line_save(LZ_FILE_SETTINGS, "settings.cfg", line, settings_parse);
}

/* ---- small text files next to the settings ---- */

bool lz_store_save_file(const char *name, const char *buf, int len)
{
    if(!g_persist || (g_held & LZ_FILE_HOME)) return false;
    char path[128], tmp[132];
    path_for(path, sizeof path, name);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = save_begin(tmp, path);
    if(!f) return false;
    fwrite(buf, 1, (size_t)len, f);
    return commit_tmp(f, tmp, path, LZ_FILE_HOME);
}

int lz_store_load_file(const char *name, char *buf, int cap)
{
    if(!g_persist) return LZ_STORE_UNREADABLE;
    char path[128];
    path_for(path, sizeof path, name);
    bool failed;
    FILE *f = open_or_tmp(path, &failed);
    int n = failed ? LZ_STORE_UNREADABLE : LZ_STORE_NO_FILE;
    if(f) {
        n = (int)fread(buf, 1, (size_t)cap, f);
        if(ferror(f)) n = LZ_STORE_UNREADABLE;
        fclose(f);
    }
    lz_store_hold(LZ_FILE_HOME, n == LZ_STORE_UNREADABLE, name);
    return n;
}

static bool settings_parse_line(const char *line, lz_user_settings_t *s)
{
    if(!line || !s) return false;
    int ver = 0;
    if(sscanf(line, "%d", &ver) != 1) return false;
    int mt, mc, airtime = LZ_AIRTIME_DEFAULT, tx, gps, bright, timeout, kb, tz, clock24, save;
    int developer = 0, app_source = LZ_APP_SOURCE_OFFICIAL, look = 0, mc_path = 0, mt_preset = MT_PRESET_DEFAULT, mt_slot = 0;
    if(ver == LZ_SETTINGS_SCHEMA_VERSION) {
        int got = sscanf(line, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d",
                         &ver, &mt, &mc, &airtime, &tx, &gps, &bright, &timeout, &kb, &tz,
                         &clock24, &save, &developer, &app_source, &look, &mc_path, &mt_preset, &mt_slot);
        if(got < 15) return false;                 /* 15: written before there was mc_path, 16: before the presets */
    } else if(ver == 4) {
        int got = sscanf(line, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d",
                         &ver, &mt, &mc, &airtime, &tx, &gps, &bright, &timeout, &kb, &tz,
                         &clock24, &save, &developer, &app_source);
        if(got != 14) return false;
    } else if(ver == 3) {
        int got = sscanf(line, "%d %d %d %d %d %d %d %d %d %d %d %d %d",
                         &ver, &mt, &mc, &airtime, &tx, &gps, &bright, &timeout, &kb, &tz,
                         &clock24, &save, &developer);
        if(got != 13) return false;
    } else if(ver == 1 || ver == 2) {
        int got = sscanf(line, "%d %d %d %d %d %d %d %d %d %d %d %d",
                         &ver, &mt, &mc, &tx, &gps, &bright, &timeout, &kb, &tz,
                         &clock24, &save, &developer);
        if(!((ver == 1 && got == 11) || (ver == 2 && got == 12))) return false;
    } else {
        return false;
    }
    s->net_mt = mt != 0;
    s->net_mc = mc != 0;
    s->airtime = lz_airtime_mode_clamp(airtime);
    s->tx = tx;
    s->gps = gps != 0;
    s->bright = bright;
    s->timeout = timeout;
    s->kb_light = kb;
    s->tz_idx = tz;
    s->clock24 = clock24 != 0;
    s->save = save != 0;
    s->developer = ver >= 2 && developer != 0;
    s->app_source = lz_app_source_clamp(app_source);
    s->look = (look >= 0 && look <= 2) ? look : 0;
    s->mc_path = (mc_path >= 0 && mc_path <= 2) ? mc_path : 0;
    lz_mt_radio_fit(&mt_preset, &mt_slot);
    s->mt_preset = mt_preset;
    s->mt_slot = mt_slot;
    return true;
}

bool lz_store_load_settings(lz_user_settings_t *s)
{
    return s && line_get(LZ_FILE_SETTINGS, "settings.cfg", settings_parse, s);
}

static bool settings_test_check(bool ok, char *err, int err_cap, const char *msg)
{
    if(ok) return true;
    if(err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg);
    return false;
}

bool lz_store_settings_selftest(char *err, int err_cap)
{
    if(err && err_cap > 0) err[0] = 0;
    lz_user_settings_t s;
    memset(&s, 0, sizeof s);
    if(!settings_test_check(settings_parse_line("1 1 1 2 1 74 3 2 4 1 1", &s) &&
                            s.net_mt && s.net_mc &&
                            s.airtime == LZ_AIRTIME_DEFAULT &&
                            s.tx == 2 && s.gps && s.bright == 74 &&
                            s.timeout == 3 && s.kb_light == 2 &&
                            s.tz_idx == 4 && s.clock24 && s.save &&
                            !s.developer,
                            err, err_cap, "v1 migration failed"))
        return false;

    memset(&s, 0, sizeof s);
    if(!settings_test_check(settings_parse_line("2 1 0 3 0 88 4 1 7 0 1 1", &s) &&
                            s.net_mt && !s.net_mc &&
                            s.airtime == LZ_AIRTIME_DEFAULT &&
                            s.tx == 3 && !s.gps && s.bright == 88 &&
                            s.timeout == 4 && s.kb_light == 1 &&
                            s.tz_idx == 7 && !s.clock24 && s.save &&
                            s.developer,
                            err, err_cap, "v2 migration failed"))
        return false;

    memset(&s, 0, sizeof s);
    if(!settings_test_check(settings_parse_line("3 0 1 2 1 1 42 0 2 9 1 0 1", &s) &&
                            !s.net_mt && s.net_mc &&
                            s.airtime == lz_airtime_mode_clamp(2) &&
                            s.tx == 1 && s.gps && s.bright == 42 &&
                            s.timeout == 0 && s.kb_light == 2 &&
                            s.tz_idx == 9 && s.clock24 && !s.save &&
                            s.developer,
                            err, err_cap, "v3 parse failed"))
        return false;

    memset(&s, 0, sizeof s);
    if(!settings_test_check(settings_parse_line("4 1 0 2 1 1 42 0 2 9 1 0 1 1", &s) &&
                            s.net_mt && !s.net_mc &&
                            s.airtime == lz_airtime_mode_clamp(2) &&
                            s.tz_idx == 9 && s.developer &&
                            s.app_source == LZ_APP_SOURCE_COMMUNITY,
                            err, err_cap, "v4 parse failed"))
        return false;

    memset(&s, 0, sizeof s);
    if(!settings_test_check(settings_parse_line("5 1 0 2 1 1 42 0 2 9 1 0 1 1 2", &s) &&
                            s.net_mt && s.tz_idx == 9 &&
                            s.app_source == LZ_APP_SOURCE_COMMUNITY && s.look == 2 && s.mc_path == 0,
                            err, err_cap, "v5 parse failed"))
        return false;
    if(!settings_test_check(settings_parse_line("5 1 0 2 1 1 42 0 2 9 1 0 1 1 2 2", &s) && s.look == 2 && s.mc_path == 2 &&
                            settings_parse_line("5 1 0 2 1 1 42 0 2 9 1 0 1 1 2 1", &s) && s.look == 2 && s.mc_path == 1,
                            err, err_cap, "v5 path size failed"))
        return false;
    if(!settings_test_check(settings_parse_line("5 1 0 2 1 1 42 0 2 9 1 0 1 1 2 3", &s) && s.look == 2 && s.mc_path == 0 &&
                            settings_parse_line("5 1 0 2 1 1 42 0 2 9 1 0 1 1 2 -1", &s) && s.look == 2 && s.mc_path == 0,
                            err, err_cap, "unknown path size accepted"))
        return false;
    #define V5 "5 1 0 2 1 1 42 0 2 9 1 0 1 1 2 2"
    if(!settings_test_check(settings_parse_line(V5, &s) && s.mt_preset == 0 && s.mt_slot == 0 &&
                            settings_parse_line(V5 " 9 52", &s) && s.mc_path == 2 && s.mt_preset == 9 && s.mt_slot == 52 &&
                            settings_parse_line(V5 " 1 208", &s) && s.mt_preset == 1 && s.mt_slot == 208,
                            err, err_cap, "v5 preset failed"))
        return false;
    if(!settings_test_check(settings_parse_line(V5 " 2 5", &s) && s.mt_preset == 0 && s.mt_slot == 0 &&
                            settings_parse_line(V5 " 77 5", &s) && s.mt_preset == 0 && s.mt_slot == 0 &&
                            settings_parse_line(V5 " 9 53", &s) && s.mt_preset == 9 && s.mt_slot == 0 &&
                            settings_parse_line(V5 " 4 -1", &s) && s.mt_preset == 4 && s.mt_slot == 0 && s.mc_path == 2,
                            err, err_cap, "unknown preset or slot accepted"))
        return false;
    #undef V5
    if(!settings_test_check(!settings_parse_line("5 1 0 2 1 1 42 0 2 9 1 0 1 1", &s),
                            err, err_cap, "truncated v5 accepted"))
        return false;
    memset(&s, 0, sizeof s);
    if(!settings_test_check(settings_parse_line("4 1 0 2 1 1 42 0 2 9 1 0 1 1", &s) && s.look == 0,
                            err, err_cap, "v4 look default failed"))
        return false;

    if(!settings_test_check(!settings_parse_line("6 1 1 0 3 0 74 1 0 0 0 0 0 0 0", &s),
                            err, err_cap, "future version accepted"))
        return false;
    if(!settings_test_check(!settings_parse_line("3 1 1", &s),
                            err, err_cap, "truncated settings accepted"))
        return false;
    return true;
}

/* ---- saved Wi-Fi (one network: ssid|password|autoconnect) ---- */

void lz_store_save_wifi(const char *ssid, const char *pass, int autoconnect)
{
    if(lz_store_secret_save_wifi &&
       lz_store_secret_save_wifi(ssid, pass, autoconnect)) {
        remove_legacy_wifi_file();
        return;
    }
    if(!g_persist) return;
    char path[128];
    path_for(path, sizeof path, "wifi.cfg");
    FILE *f = fopen(path, "w");
    if(!f) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: open failed %s", dbg_base(path));
        return;
    }
    fprintf(f, "%s|%s|%d\n", ssid ? ssid : "", pass ? pass : "", autoconnect);
    fclose(f);
}

bool lz_store_load_wifi(char *ssid, int sn, char *pass, int pn, int *autoconnect)
{
    if(lz_store_secret_load_wifi &&
       lz_store_secret_load_wifi(ssid, sn, pass, pn, autoconnect))
        return true;
    if(!g_persist) return false;
    char path[128];
    path_for(path, sizeof path, "wifi.cfg");
    FILE *f = fopen(path, "r");
    if(!f) return false;
    char line[160];
    bool ok = false;
    if(fgets(line, sizeof line, f) && !ferror(f)) {     /* half a line would lose the password for good */
        line[strcspn(line, "\r\n")] = 0;
        char *cur = line;
        char *s = field(&cur), *p = field(&cur), *ac = cur;
        if(s) {
            snprintf(ssid, sn, "%s", s);
            snprintf(pass, pn, "%s", p ? p : "");
            if(autoconnect) *autoconnect = ac && ac[0] ? atoi(ac) : 1;
            ok = ssid[0] != 0;
        }
    }
    fclose(f);
    if(ok && lz_store_secret_save_wifi &&
       lz_store_secret_save_wifi(ssid, pass, autoconnect ? *autoconnect : 1))
        remove_legacy_wifi_file();
    return ok;
}

/* ---- private keys: MeshCore Ed25519 seed, Meshtastic X25519 key (32 bytes, hex) ---- */

static bool key_parse(const char *hex, void *out)
{
    if(strlen(hex) < 64) return false;
    uint8_t key[32];
    for(int i = 0; i < 32; i++) {
        unsigned b;
        if(sscanf(hex + i * 2, "%02x", &b) != 1) return false;
        key[i] = (uint8_t)b;
    }
    if(out) memcpy(out, key, sizeof key);
    return true;
}

/* A new key is only made when none could be read. If a good one turns up after
 * all (the card stumbled for a moment), it stays: it is who the user is. */
static void key_save(unsigned file, const char *name, const uint8_t *prv32)
{
    if(!g_persist || (g_held & file)) return;
    if(line_load(name, key_parse, NULL) == LINE_GOOD) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: %s already holds a key, kept it", name);
        return;
    }
    char line[66];
    for(int i = 0; i < 32; i++) snprintf(line + i * 2, 3, "%02x", prv32[i]);
    line[64] = '\n';
    line[65] = 0;
    line_save(file, name, line, key_parse);
}

void lz_store_save_mc_key(const uint8_t *prv32) { key_save(LZ_FILE_MC_KEY, "mc_id.txt", prv32); }
void lz_store_save_mt_key(const uint8_t *prv32) { key_save(LZ_FILE_MT_KEY, "mt_pki.txt", prv32); }
bool lz_store_load_mc_key(uint8_t *prv32) { return line_get(LZ_FILE_MC_KEY, "mc_id.txt", key_parse, prv32); }
bool lz_store_load_mt_key(uint8_t *prv32) { return line_get(LZ_FILE_MT_KEY, "mt_pki.txt", key_parse, prv32); }

/* ---- touch calibration transform (swap/invx/invy) ---- */

void lz_store_save_touch(int swap, int invx, int invy)
{
    if(!g_persist) return;
    char path[128];
    path_for(path, sizeof path, "touch.cfg");
    FILE *f = fopen(path, "w");
    if(!f) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: open failed %s", dbg_base(path));
        return;
    }
    fprintf(f, "%d %d %d\n", swap, invx, invy);
    fclose(f);
}

bool lz_store_load_touch(int *swap, int *invx, int *invy)
{
    if(!g_persist) return false;
    char path[128];
    path_for(path, sizeof path, "touch.cfg");
    FILE *f = fopen(path, "r");
    if(!f) return false;
    bool ok = (fscanf(f, "%d %d %d", swap, invx, invy) == 3);
    fclose(f);
    return ok;
}

/* ---- node db ---- */

#define LZ_NODE_DB_SCHEMA "v2"

static void node_write_line(FILE *f, const lz_node_rt *nd)
{
    char name[sizeof nd->name], sc[sizeof nd->shortcode];
    one_line(name, sizeof name, nd->name, true);
    one_line(sc, sizeof sc, nd->shortcode, true);
    char pk[66];                         /* X25519 pubkey hex, or "-" */
    if(nd->has_key) { for(int j = 0; j < 32; j++) sprintf(pk + j * 2, "%02x", nd->pubkey[j]); }
    else { pk[0] = '-'; pk[1] = 0; }
    fprintf(f, "%s|%u|%s|%d|%s|%s|%d|%d|%u|%.1f|%s|%s|%s|%s|%u|%ld|%ld|%ld|%u|%u|%u|%u|%d|%u|%u|%u|%u|%d\n",
            LZ_NODE_DB_SCHEMA, (unsigned)nd->num, nd->id, (int)nd->net,
            nd->role, nd->hw, nd->batt,
            nd->contact ? 1 : 0, (unsigned)nd->last_heard,
            (double)nd->snr, nd->dist,
            sc, name, pk,
            (unsigned)nd->pos_flags, (long)nd->lat_i,
            (long)nd->lon_i, (long)nd->alt_m,
            (unsigned)nd->pos_time, (unsigned)nd->precision_bits,
            (unsigned)nd->telem_flags, (unsigned)nd->voltage_mv,
            (int)nd->temp_c10, (unsigned)nd->humidity10,
            (unsigned)nd->pressure10, (unsigned)nd->uptime_s,
            (unsigned)nd->chan, nd->pub ? 1 : 0);
}

/* Write nodes.db in slices so a full table (~60 KB) never blocks the loop in one
 * go. Call until it returns non-zero: 1 = saved, -1 = failed, 0 = more to do.
 * nodes.db itself is only replaced by the last step. */
int lz_store_save_nodes_step(const lz_node_rt *nodes, int n, int lines)
{
    if(!g_persist) return 1;
    if(g_held & LZ_FILE_NODES) { nodes_write_abort(); return -1; }
    char path[128], tmp[132];
    path_for(path, sizeof path, "nodes.db");
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if(!g_nodes_f) {
        g_nodes_f = save_begin(tmp, path);
        if(!g_nodes_f) return -1;
        g_nodes_i = 0;
    }
    if(g_nodes_i < n) {
        for(; lines > 0 && g_nodes_i < n; lines--) node_write_line(g_nodes_f, &nodes[g_nodes_i++]);
        return 0;
    }
    FILE *f = g_nodes_f;
    g_nodes_f = NULL;
    return commit_tmp(f, tmp, path, LZ_FILE_NODES) ? 1 : -1;
}

bool lz_store_save_nodes(const lz_node_rt *nodes, int n)
{
    int r;
    nodes_write_abort();
    while((r = lz_store_save_nodes_step(nodes, n, n)) == 0) { }
    return r > 0;
}

static bool node_parse_line(char *line, lz_node_rt *nd)
{
    if(!line || !nd || line[0] == '#') return false;
    char *cur = line;
    char *first = field(&cur);
    if(first && strcmp(first, LZ_NODE_DB_SCHEMA) == 0) first = field(&cur);  /* skip schema tag */
    else if(first && first[0] == 'v') return false;   /* unknown future schema */
    char *num = first, *id = field(&cur), *net = field(&cur),
         *role = field(&cur), *hw = field(&cur), *batt = field(&cur),
         *contact = field(&cur), *heard = field(&cur), *snr = field(&cur),
         *dist = field(&cur), *sc = field(&cur), *name = field(&cur),
         *pk = field(&cur), *posf = field(&cur), *lat = field(&cur),
         *lon = field(&cur), *alt = field(&cur), *post = field(&cur),
         *prec = field(&cur), *telf = field(&cur), *vmv = field(&cur),
         *tc10 = field(&cur), *hum10 = field(&cur), *press10 = field(&cur),
         *uptime = field(&cur), *chan = field(&cur), *pub = cur;   /* trailing optional fields may be absent */
    if(!num || !id || !net || !role || !hw || !batt || !contact || !heard ||
       !snr || !dist || !sc || !name)
        return false;
    memset(nd, 0, sizeof *nd);
    nd->num = (uint32_t)strtoul(num, NULL, 10);
    snprintf(nd->id, sizeof nd->id, "%s", id);
    nd->net = atoi(net) == 1 ? LZ_NET_MC : LZ_NET_MT;
    snprintf(nd->role, sizeof nd->role, "%s", role);
    snprintf(nd->hw, sizeof nd->hw, "%s", hw);
    nd->batt = atoi(batt);
    nd->contact = atoi(contact) != 0;
    nd->last_heard = (uint32_t)strtoul(heard, NULL, 10);
    nd->snr = (float)atof(snr);
    snprintf(nd->dist, sizeof nd->dist, "%s", dist);
    snprintf(nd->shortcode, sizeof nd->shortcode, "%s", sc);
    snprintf(nd->name, sizeof nd->name, "%s", name);
    if(pk && pk[0] && pk[0] != '-' && strlen(pk) >= 64) {   /* restore X25519 key */
        bool ok = true;
        for(int j = 0; j < 32; j++) {
            unsigned b;
            if(sscanf(pk + j * 2, "%02x", &b) != 1) { ok = false; break; }
            nd->pubkey[j] = (uint8_t)b;
        }
        nd->has_key = ok;
    }
    if(posf) nd->pos_flags = (uint8_t)strtoul(posf, NULL, 10);
    if(lat)  nd->lat_i = (int32_t)strtol(lat, NULL, 10);
    if(lon)  nd->lon_i = (int32_t)strtol(lon, NULL, 10);
    if(alt)  nd->alt_m = (int32_t)strtol(alt, NULL, 10);
    if(post) nd->pos_time = (uint32_t)strtoul(post, NULL, 10);
    if(prec) nd->precision_bits = (uint8_t)strtoul(prec, NULL, 10);
    if(telf) nd->telem_flags = (uint8_t)strtoul(telf, NULL, 10);
    if(vmv)  nd->voltage_mv = (uint16_t)strtoul(vmv, NULL, 10);
    if(tc10) nd->temp_c10 = (int16_t)strtol(tc10, NULL, 10);
    if(hum10) nd->humidity10 = (uint16_t)strtoul(hum10, NULL, 10);
    if(press10) nd->pressure10 = (uint16_t)strtoul(press10, NULL, 10);
    if(uptime) nd->uptime_s = (uint32_t)strtoul(uptime, NULL, 10);
    /* written by a firmware that did not note where it knows a node from: from the public channel */
    if(chan && pub) { nd->chan = (uint32_t)strtoul(chan, NULL, 10); nd->pub = atoi(pub) != 0; }
    else nd->pub = nd->net == LZ_NET_MT;
    return true;
}

int lz_store_load_nodes(lz_node_rt *out, int cap)
{
    if(!g_persist) return 0;
    char path[128];
    path_for(path, sizeof path, "nodes.db");
    bool failed, bad = false;
    FILE *f = open_or_tmp(path, &failed);
    lz_store_hold(LZ_FILE_NODES, failed, "nodes.db");
    if(!f) return 0;
    char line[560];                /* room for pubkey plus optional position/telemetry fields */
    int n = 0;
    while(n < cap && fgets(line, sizeof line, f) && !ferror(f)) {
        bool blank = line[0] == '\n' || line[0] == '\r' || line[0] == '#';
        bad = bad || line_damaged(line, sizeof line, f);
        line[strcspn(line, "\r\n")] = 0;
        if(blank) continue;
        if(node_parse_line(line, &out[n])) n++;
    }
    lz_store_hold(LZ_FILE_NODES, ferror(f) != 0, "nodes.db");
    fclose(f);
    if(bad) lz_store_damaged(LZ_FILE_NODES, "nodes.db");
    return n;
}

static bool node_test_check(bool ok, char *err, int err_cap, const char *msg)
{
    if(ok) return true;
    if(err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg);
    return false;
}

bool lz_store_nodes_selftest(char *err, int err_cap)
{
    if(err && err_cap > 0) err[0] = 0;
    lz_node_rt n;
    char legacy[] = "123456|!0001e240|0|Client|TDeck|87|1|1700000000|-8.5|direct|BASE|Base-01";
    if(!node_test_check(node_parse_line(legacy, &n) &&
                        n.num == 123456u && strcmp(n.id, "!0001e240") == 0 &&
                        n.net == LZ_NET_MT && strcmp(n.role, "Client") == 0 &&
                        n.batt == 87 && n.contact && n.last_heard == 1700000000u &&
                        n.snr < -8.4f && n.snr > -8.6f &&
                        strcmp(n.shortcode, "BASE") == 0 &&
                        strcmp(n.name, "Base-01") == 0 &&
                        !n.has_key && n.pos_flags == 0 && n.telem_flags == 0 && !n.chan && n.pub,
                        err, err_cap, "legacy node row failed"))
        return false;

    char v2[] = "v2|305419896|MC-0001|1|Chat|MeshCore|66|0|1700000100|-4.0|2 hops|0001|Limitlezz|000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f|7|451234567|-751234567|123|1700000001|28|31|3940|215|612|10132|4567";
    if(!node_test_check(node_parse_line(v2, &n) &&
                        n.num == 305419896u && n.net == LZ_NET_MC &&
                        strcmp(n.id, "MC-0001") == 0 &&
                        n.has_key && n.pubkey[0] == 0 && n.pubkey[31] == 31 &&
                        n.pos_flags == 7 && n.lat_i == 451234567 &&
                        n.lon_i == -751234567 && n.alt_m == 123 &&
                        n.pos_time == 1700000001u && n.precision_bits == 28 &&
                        n.telem_flags == 31 && n.voltage_mv == 3940 &&
                        n.temp_c10 == 215 && n.humidity10 == 612 &&
                        n.pressure10 == 10132 && n.uptime_s == 4567u && !n.chan,
                        err, err_cap, "v2 node row failed"))
        return false;

    char chan[] = "v2|7|!00000007|0|Client||-1|0|1700000100|-4.0|-|0001|Bob|-|0|0|0|0|0|0|0|0|0|0|0|4567|4000000001|0";
    if(!node_test_check(node_parse_line(chan, &n) && n.uptime_s == 4567u && n.chan == 4000000001u && !n.pub,
                        err, err_cap, "node row with a channel failed"))
        return false;

    char header[] = "# lz_nodes 2";
    if(!node_test_check(!node_parse_line(header, &n),
                        err, err_cap, "schema header parsed as node"))
        return false;
    return true;
}
