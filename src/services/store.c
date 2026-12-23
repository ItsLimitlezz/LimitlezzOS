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
#include "mc_crypto.h"
#include "debug_trace.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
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
static bool g_scan_valid;      /* cached app list matches the card */
static bool g_scan_io_err;     /* the current walk hit a read error */
static FILE *g_nodes_f;        /* nodes.db.tmp while a sliced save is running */
static int   g_nodes_i;        /* next node to write */

/* file name without its folder, for debug log lines */
static const char *dbg_base(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static bool path_is_dir(const char *path);

/* Forget the cached app list: call from everything that changes an apps folder. */
void lz_store_apps_changed(void) { g_scan_valid = false; }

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
    { LZ_FILE_HOME, "home.cfg" },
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

static int line_read(const char *path, bool is_tmp, lz_line_fn parse, void *out)
{
    FILE *f = fopen(path, "r");
    if(!f) return not_there() ? LINE_NONE : LINE_ERROR;
    char line[LZ_LINE_MAX];
    bool ok = fgets(line, sizeof line, f) != NULL, failed = ferror(f) != 0;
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
    char path[128], tmp[132], back[LZ_LINE_MAX];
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
    ok = f && fgets(back, sizeof back, f) && strcmp(back, text) == 0;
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

/* start the card again, slower if that is possible. Ends a save that is running. */
bool lz_store_card_again(void)
{
    nodes_write_abort();
    return lz_store_card_restart();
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

static bool path_is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool path_is_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && !S_ISDIR(st.st_mode);
}

static bool path_mkdir(const char *path)
{
    if(path_is_dir(path)) return true;
#ifdef _WIN32
    return _mkdir(path) == 0 || path_is_dir(path);
#else
    return mkdir(path, 0775) == 0 || errno == EEXIST || path_is_dir(path);
#endif
}

static bool path_rmdir(const char *path)
{
#ifdef _WIN32
    return _rmdir(path) == 0 || !path_is_dir(path);
#else
    return rmdir(path) == 0 || !path_is_dir(path);
#endif
}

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
        set_err(err, err_cap, "package missing");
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
    if(!d) {
        set_err(err, err_cap, "data scan failed");
        return false;
    }

    struct dirent *e;
    while((e = readdir(d)) != NULL) {
        if(strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if(++(*entries) > LZ_APP_DATA_MAX_ENTRIES) {
            closedir(d);
            set_err(err, err_cap, "data too many files");
            return false;
        }

        char path[160];
        path_join(path, sizeof path, dir, e->d_name);
        struct stat st;
        if(stat(path, &st) != 0) {
            closedir(d);
            set_err(err, err_cap, "data scan failed");
            return false;
        }
        if(S_ISDIR(st.st_mode)) {
            if(!app_data_usage_walk(path, depth + 1, entries, used, err, err_cap)) {
                closedir(d);
                return false;
            }
        } else {
            uint32_t sz = 0;
            if(st.st_size > 0) {
                unsigned long long raw_size = (unsigned long long)st.st_size;
                sz = raw_size > UINT32_MAX ? UINT32_MAX : (uint32_t)raw_size;
            }
            if(UINT32_MAX - *used < sz) *used = UINT32_MAX;
            else *used += sz;
        }
    }
    closedir(d);
    return true;
}

static bool app_data_clear_walk(const char *dir, int depth, int *entries,
                                char *err, int err_cap)
{
    if(depth > LZ_APP_DATA_MAX_DEPTH) {
        set_err(err, err_cap, "data too deep");
        return false;
    }
    DIR *d = opendir(dir);
    if(!d) {
        set_err(err, err_cap, "data scan failed");
        return false;
    }

    struct dirent *e;
    while((e = readdir(d)) != NULL) {
        if(strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if(++(*entries) > LZ_APP_DATA_MAX_ENTRIES) {
            closedir(d);
            set_err(err, err_cap, "data too many files");
            return false;
        }

        char path[160];
        path_join(path, sizeof path, dir, e->d_name);
        struct stat st;
        if(stat(path, &st) != 0) {
            closedir(d);
            set_err(err, err_cap, "data scan failed");
            return false;
        }
        if(S_ISDIR(st.st_mode)) {
            if(!app_data_clear_walk(path, depth + 1, entries, err, err_cap)) {
                closedir(d);
                return false;
            }
            if(!path_rmdir(path)) {
                closedir(d);
                set_err(err, err_cap, "data clear failed");
                return false;
            }
        } else if(remove(path) != 0) {
            closedir(d);
            set_err(err, err_cap, "data clear failed");
            return false;
        }
    }
    closedir(d);
    return true;
}

#define LZ_APP_REMOVE_MAX_ENTRIES 128
#define LZ_APP_REMOVE_MAX_DEPTH 4

static bool remove_tree_walk(const char *dir, int depth, int *entries,
                             char *err, int err_cap)
{
    if(depth > LZ_APP_REMOVE_MAX_DEPTH) {
        set_err(err, err_cap, "remove too deep");
        return false;
    }
    DIR *d = opendir(dir);
    if(!d) {
        set_err(err, err_cap, "remove scan failed");
        return false;
    }

    struct dirent *e;
    while((e = readdir(d)) != NULL) {
        if(strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if(++(*entries) > LZ_APP_REMOVE_MAX_ENTRIES) {
            closedir(d);
            set_err(err, err_cap, "remove too many files");
            return false;
        }

        char path[160];
        path_join(path, sizeof path, dir, e->d_name);
        struct stat st;
        if(stat(path, &st) != 0) {
            closedir(d);
            set_err(err, err_cap, "remove scan failed");
            return false;
        }
        if(S_ISDIR(st.st_mode)) {
            if(!remove_tree_walk(path, depth + 1, entries, err, err_cap)) {
                closedir(d);
                return false;
            }
            if(!path_rmdir(path)) {
                closedir(d);
                set_err(err, err_cap, "remove failed");
                return false;
            }
        } else if(remove(path) != 0) {
            closedir(d);
            set_err(err, err_cap, "remove failed");
            return false;
        }
    }
    closedir(d);
    return true;
}

static bool remove_tree(const char *path, char *err, int err_cap)
{
    if(!path || !path[0]) {
        set_err(err, err_cap, "remove failed");
        return false;
    }
    struct stat st;
    if(stat(path, &st) != 0) return true;
    if(!S_ISDIR(st.st_mode)) {
        if(remove(path) == 0) return true;
        set_err(err, err_cap, "remove failed");
        return false;
    }
    int entries = 0;
    if(!remove_tree_walk(path, 0, &entries, err, err_cap)) return false;
    if(!path_rmdir(path)) {
        set_err(err, err_cap, "remove failed");
        return false;
    }
    return true;
}

bool lz_store_save_app_catalog_cache(const char *json, int len, char *err, int err_cap)
{
    set_err(err, err_cap, "");
    if(!g_persist) {
        set_err(err, err_cap, "storage unavailable");
        return false;
    }
    if(!json || len <= 0) {
        set_err(err, err_cap, "catalog empty");
        return false;
    }
    if(len > LZ_APP_CATALOG_CACHE_MAX) {
        set_err(err, err_cap, "catalog too large");
        return false;
    }

    char path[128], tmp[132];
    path_for(path, sizeof path, "app_catalog.json");
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if(!f) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: open failed %s", dbg_base(tmp));
        set_err(err, err_cap, "catalog write failed");
        return false;
    }
    bool ok = fwrite(json, 1, (size_t)len, f) == (size_t)len;
    if(fclose(f) != 0) ok = false;
    if(!ok) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: write failed %s", dbg_base(tmp));
        remove(tmp);
        set_err(err, err_cap, "catalog write failed");
        return false;
    }
    remove(path);
    if(rename(tmp, path) != 0) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: rename failed %s", dbg_base(tmp));
        remove(tmp);
        set_err(err, err_cap, "catalog commit failed");
        return false;
    }
    return true;
}

bool lz_store_load_app_catalog_cache(char *out, int cap, int *out_len,
                                     char *err, int err_cap)
{
    if(out && cap > 0) out[0] = 0;
    if(out_len) *out_len = 0;
    set_err(err, err_cap, "");
    if(!g_persist) {
        set_err(err, err_cap, "storage unavailable");
        return false;
    }
    if(!out || cap <= 1) {
        set_err(err, err_cap, "catalog buffer small");
        return false;
    }

    char path[128];
    path_for(path, sizeof path, "app_catalog.json");
    FILE *f = fopen(path, "rb");
    if(!f) {
        set_err(err, err_cap, "catalog missing");
        return false;
    }
    if(fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        set_err(err, err_cap, "catalog read failed");
        return false;
    }
    long raw_len = ftell(f);
    if(raw_len < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        set_err(err, err_cap, "catalog read failed");
        return false;
    }
    if(raw_len > LZ_APP_CATALOG_CACHE_MAX) {
        fclose(f);
        set_err(err, err_cap, "catalog too large");
        return false;
    }
    if(raw_len >= cap) {
        fclose(f);
        set_err(err, err_cap, "catalog buffer small");
        return false;
    }
    size_t n = fread(out, 1, (size_t)raw_len, f);
    bool ok = n == (size_t)raw_len && ferror(f) == 0;
    fclose(f);
    if(!ok) {
        out[0] = 0;
        set_err(err, err_cap, "catalog read failed");
        return false;
    }
    out[raw_len] = 0;
    if(out_len) *out_len = (int)raw_len;
    return true;
}

bool lz_store_clear_app_catalog_cache(char *err, int err_cap)
{
    set_err(err, err_cap, "");
    if(!g_persist) {
        set_err(err, err_cap, "storage unavailable");
        return false;
    }
    char path[128];
    path_for(path, sizeof path, "app_catalog.json");
    remove(path);
    return true;
}

/* ---- local app manifests ----
 *
 * First V0.95 app-platform increment: discover installable local app packages
 * without a VM/runtime yet. Each package is:
 *
 *   apps/<id>/manifest.json
 *   apps/<id>/<entry>
 *
 * The manifest parser intentionally accepts a tiny top-level JSON subset so it
 * stays deterministic on ESP32: string fields, integer hue, and a bounded
 * permissions string array; no allocation, no recursion, and bounded file size.
 */

static const char *skip_ws(const char *p)
{
    while(*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static const char *json_value_for(const char *json, const char *key)
{
    char needle[36];
    snprintf(needle, sizeof needle, "\"%s\"", key);
    const char *p = json;
    size_t nl = strlen(needle);
    while((p = strstr(p, needle)) != NULL) {
        const char *q = skip_ws(p + nl);
        if(*q == ':') return skip_ws(q + 1);
        p = q;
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
        if(j + 1 < n && c >= 32) out[j++] = c;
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
        if(c < 32) continue;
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

static bool api_version_supported(const char *v)
{
    return strcmp(v, "0.1") == 0 || strcmp(v, "0.1.0") == 0;
}

static bool safe_id(const char *s)
{
    if(!s || !s[0]) return false;
    if(strcmp(s, ".") == 0) return false;   /* lone current-dir token */
    if(strstr(s, "..")) return false;       /* parent-dir traversal: id is a path segment */
    for(int i = 0; s[i]; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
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

#define LZ_APP_CATALOG_PACKAGE_MAX_BYTES (2u * 1024u * 1024u)
#define LZ_APP_CATALOG_SCREENSHOT_MAX 4

static bool catalog_fail(lz_app_catalog_report_t *r, const char *id, const char *msg)
{
    if(r) {
        r->ok = false;
        r->rejected_count++;
        if(!r->first_error[0]) {
            snprintf(r->first_error, sizeof r->first_error, "%s", msg ? msg : "invalid catalog");
            if(id && id[0]) snprintf(r->first_id, sizeof r->first_id, "%s", id);
        }
    }
    return false;
}

static bool catalog_url_ok(const char *url)
{
    if(!url || !url[0]) return false;
    if(strncmp(url, "https://", 8) != 0) return false;
    for(int i = 0; url[i]; i++) {
        char c = url[i];
        if(c <= 32 || c == '"' || c == '<' || c == '>') return false;
    }
    return true;
}

static bool catalog_sha256_ok(const char *s)
{
    if(!s) return false;
    for(int i = 0; i < 64; i++) {
        char c = s[i];
        bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if(!hex) return false;
    }
    return s[64] == 0;
}

static const char *json_array_for(const char *json, const char *key)
{
    const char *p = json_value_for(json, key);
    if(!p || *p != '[') return NULL;
    return p;
}

static bool catalog_string_array_contains(const char *p, const char *needle)
{
    if(!p || *p != '[' || !needle || !needle[0]) return false;
    p = skip_ws(p + 1);
    if(*p == ']') return false;
    for(;;) {
        if(*p != '"') return false;
        p++;
        char item[32];
        size_t j = 0;
        bool too_long = false;
        while(*p && *p != '"') {
            char c = *p++;
            if(c == '\\' && *p) c = *p++;
            if(c < 32) continue;
            if(j + 1 < sizeof item) item[j++] = c;
            else too_long = true;
        }
        if(*p != '"' || too_long) return false;
        item[j] = 0;
        if(strcmp(item, needle) == 0) return true;
        p = skip_ws(p + 1);
        if(*p == ',') { p = skip_ws(p + 1); continue; }
        if(*p == ']') return false;
        return false;
    }
}

static const char *catalog_next_object(const char *p, char *out, size_t cap,
                                       bool *done, bool *too_big)
{
    if(done) *done = false;
    if(too_big) *too_big = false;
    if(!p || !out || cap == 0) return NULL;
    p = skip_ws(p);
    if(*p == ',') p = skip_ws(p + 1);
    if(*p == ']') {
        if(done) *done = true;
        return p + 1;
    }
    if(*p != '{') return NULL;

    int depth = 0;
    bool in_str = false;
    bool esc = false;
    size_t j = 0;
    for(; *p; p++) {
        char c = *p;
        if(j + 1 < cap) out[j++] = c;
        else if(too_big) *too_big = true;

        if(in_str) {
            if(esc) esc = false;
            else if(c == '\\') esc = true;
            else if(c == '"') in_str = false;
        } else {
            if(c == '"') in_str = true;
            else if(c == '{') depth++;
            else if(c == '}') {
                depth--;
                if(depth == 0) {
                    out[j] = 0;
                    return p + 1;
                }
            }
        }
    }
    return NULL;
}

static bool catalog_compat_ok(const char *obj, const char *api)
{
    const char *p = json_value_for(obj, "compatibility");
    if(!p) return false;
    if(*p == '"') {
        char compat[32];
        if(!json_get_string_bounded(obj, "compatibility", compat, sizeof compat)) return false;
#ifdef LZ_TARGET_TDECK
        return strcmp(compat, "tdeck") == 0;
#else
        return strcmp(compat, "tdeck") == 0 || strcmp(compat, "sim") == 0;
#endif
    }
    if(*p != '{') return false;

    char compat_obj[384];
    bool done = false, too_big = false;
    const char *end = catalog_next_object(p, compat_obj, sizeof compat_obj, &done, &too_big);
    if(!end || done || too_big) return false;

    const char *apis = json_array_for(compat_obj, "api_versions");
    const char *targets = json_array_for(compat_obj, "targets");
    if(!catalog_string_array_contains(apis, api)) return false;
#ifdef LZ_TARGET_TDECK
    return catalog_string_array_contains(targets, "tdeck");
#else
    return catalog_string_array_contains(targets, "tdeck") ||
           catalog_string_array_contains(targets, "sim");
#endif
}

static bool catalog_screenshots_ok(const char *p)
{
    if(!p || *p != '[') return false;
    p = skip_ws(p + 1);
    int count = 0;
    if(*p == ']') return true;
    for(;;) {
        if(++count > LZ_APP_CATALOG_SCREENSHOT_MAX) return false;
        if(*p == '"') {
            p++;
            char url[128];
            size_t j = 0;
            bool too_long = false;
            while(*p && *p != '"') {
                char c = *p++;
                if(c == '\\' && *p) c = *p++;
                if(c < 32) continue;
                if(j + 1 < sizeof url) url[j++] = c;
                else too_long = true;
            }
            if(*p != '"' || too_long) return false;
            url[j] = 0;
            if(!catalog_url_ok(url)) return false;
            p = skip_ws(p + 1);
        } else if(*p == '{') {
            char shot[512];
            bool done = false, too_big = false;
            const char *end = catalog_next_object(p, shot, sizeof shot, &done, &too_big);
            if(!end || done || too_big) return false;
            char url[128], sha[65];
            if(!json_get_string_bounded(shot, "url", url, sizeof url) || !catalog_url_ok(url))
                return false;
            if(json_get_string_bounded(shot, "sha256", sha, sizeof sha) && !catalog_sha256_ok(sha))
                return false;
            p = skip_ws(end);
        } else {
            return false;
        }
        if(*p == ',') { p = skip_ws(p + 1); continue; }
        if(*p == ']') return true;
        return false;
    }
}

static bool catalog_validate_app(const char *obj, lz_app_catalog_report_t *r)
{
    char id[24], name[32], version[16], author[28], desc[96], icon[20];
    char api[12], url[128], sha[65];
    uint32_t size = 0;
    int hue = -1;

    if(!json_get_string_bounded(obj, "id", id, sizeof id))
        return catalog_fail(r, NULL, "missing id");
    if(!safe_id(id)) return catalog_fail(r, id, "unsafe id");
    if(!json_get_string_bounded(obj, "name", name, sizeof name))
        return catalog_fail(r, id, "missing name");
    if(!json_get_string_bounded(obj, "version", version, sizeof version))
        return catalog_fail(r, id, "missing version");
    if(!json_get_string_bounded(obj, "author", author, sizeof author))
        return catalog_fail(r, id, "missing author");
    if(!json_get_string_bounded(obj, "description", desc, sizeof desc))
        return catalog_fail(r, id, "missing description");
    if(!json_get_string_bounded(obj, "icon", icon, sizeof icon))
        return catalog_fail(r, id, "missing icon");
    if(!json_get_string_bounded(obj, "api_version", api, sizeof api))
        return catalog_fail(r, id, "missing api_version");
    if(!api_version_supported(api)) return catalog_fail(r, id, "unsupported SDK");
    if(!catalog_compat_ok(obj, api))
        return catalog_fail(r, id, "bad compatibility");
    bool current_package = json_get_string_bounded(obj, "package_url", url, sizeof url);
    if(!current_package && !json_get_string_bounded(obj, "download_url", url, sizeof url))
        return catalog_fail(r, id, "missing download_url");
    if(!catalog_url_ok(url)) return catalog_fail(r, id, "bad download_url");
    if(current_package) {
        if(!json_get_string_bounded(obj, "package_sha256", sha, sizeof sha))
            return catalog_fail(r, id, "missing sha256");
    } else if(!json_get_string_bounded(obj, "sha256", sha, sizeof sha)) {
        return catalog_fail(r, id, "missing sha256");
    }
    if(!catalog_sha256_ok(sha)) return catalog_fail(r, id, "bad sha256");
    if(current_package) {
        if(!json_get_u32(obj, "package_bytes", &size))
            return catalog_fail(r, id, "missing size");
    } else if(!json_get_u32(obj, "size", &size)) {
        return catalog_fail(r, id, "missing size");
    }
    if(size == 0 || size > LZ_APP_CATALOG_PACKAGE_MAX_BYTES)
        return catalog_fail(r, id, "bad size");
    if(json_get_int(obj, "hue", &hue) && (hue < -1 || hue > 359))
        return catalog_fail(r, id, "bad hue");

    uint16_t perms = 0;
    const char *p = json_value_for(obj, "permissions");
    if(!p || !json_parse_permissions_value(p, &perms))
        return catalog_fail(r, id, "bad permissions");

    const char *shots = json_value_for(obj, "screenshots");
    if(shots && !catalog_screenshots_ok(shots))
        return catalog_fail(r, id, "bad screenshots");

    if(r) r->app_count++;
    return true;
}

bool lz_store_validate_app_catalog_json(const char *json, lz_app_catalog_report_t *out)
{
    lz_app_catalog_report_t r;
    memset(&r, 0, sizeof r);
    r.ok = false;
    if(!json || !json[0]) {
        catalog_fail(&r, NULL, "empty catalog");
        if(out) *out = r;
        return false;
    }
    if(strlen(json) > LZ_APP_CATALOG_JSON_MAX) {
        catalog_fail(&r, NULL, "catalog too large");
        if(out) *out = r;
        return false;
    }

    char schema[32];
    if(!json_get_string_bounded(json, "schema", schema, sizeof schema) ||
       (strcmp(schema, "limitlezz.app.catalog.v1") != 0 &&
        strcmp(schema, "limitlezz.app_catalog.v1") != 0)) {
        catalog_fail(&r, NULL, "bad schema");
        if(out) *out = r;
        return false;
    }

    const char *apps = json_array_for(json, "apps");
    if(!apps) {
        catalog_fail(&r, NULL, "missing apps");
        if(out) *out = r;
        return false;
    }

    const char *p = skip_ws(apps + 1);
    if(*p == ']') {
        catalog_fail(&r, NULL, "empty apps");
        if(out) *out = r;
        return false;
    }

    char obj[1536];
    for(;;) {
        bool done = false, too_big = false;
        p = catalog_next_object(p, obj, sizeof obj, &done, &too_big);
        if(done) break;
        if(!p) {
            catalog_fail(&r, NULL, "bad apps array");
            if(out) *out = r;
            return false;
        }
        if(too_big) {
            catalog_fail(&r, NULL, "app entry too large");
            if(out) *out = r;
            return false;
        }
        if(r.app_count + r.rejected_count >= LZ_APP_CATALOG_MAX_APPS) {
            catalog_fail(&r, NULL, "too many apps");
            if(out) *out = r;
            return false;
        }
        if(!catalog_validate_app(obj, &r)) {
            if(out) *out = r;
            return false;
        }
    }

    r.ok = r.app_count > 0 && r.rejected_count == 0;
    if(!r.ok && !r.first_error[0]) snprintf(r.first_error, sizeof r.first_error, "invalid catalog");
    if(out) *out = r;
    return r.ok;
}

static int catalog_report_line(char *buf, int n, const char *prefix,
                               const lz_app_catalog_report_t *r)
{
    if(!buf || n <= 0 || !r) return 0;
    if(r->ok)
        return snprintf(buf, (size_t)n, "%s: ready apps=%d rejected=0\n",
                        prefix, r->app_count);
    if(r->first_id[0])
        return snprintf(buf, (size_t)n, "%s: invalid apps=%d rejected=%d first=%s error=\"%s\"\n",
                        prefix, r->app_count, r->rejected_count, r->first_id, r->first_error);
    return snprintf(buf, (size_t)n, "%s: invalid apps=%d rejected=%d error=\"%s\"\n",
                    prefix, r->app_count, r->rejected_count, r->first_error);
}

static bool catalog_read_file(const char *path, lz_app_catalog_report_t *r)
{
    FILE *f = fopen(path, "rb");
    if(!f) return false;
    char json[LZ_APP_CATALOG_JSON_MAX + 2];
    size_t n = fread(json, 1, sizeof json - 1, f);
    fclose(f);
    json[n] = 0;
    if(n >= sizeof json - 1) {
        lz_app_catalog_report_t tmp;
        memset(&tmp, 0, sizeof tmp);
        tmp.ok = false;
        catalog_fail(&tmp, NULL, "catalog too large");
        if(r) *r = tmp;
        return true;
    }
    lz_store_validate_app_catalog_json(json, r);
    return true;
}

int lz_store_app_catalog_diag(char *buf, int n)
{
    if(!buf || n <= 0) return 0;
    char path[160];
    if(g_persist) {
        path_for(path, sizeof path, "app_catalog.json");
        lz_app_catalog_report_t cached;
        if(catalog_read_file(path, &cached))
            return catalog_report_line(buf, n, "app catalog cache", &cached);
        path_join(path, sizeof path, g_dir, "catalog/index.json");
        lz_app_catalog_report_t r;
        if(catalog_read_file(path, &r))
            return catalog_report_line(buf, n, "app catalog", &r);
    }
    if(g_appfs_dir[0]) {
        path_join(path, sizeof path, g_appfs_dir, "catalog/index.json");
        lz_app_catalog_report_t r;
        if(catalog_read_file(path, &r))
            return catalog_report_line(buf, n, "app catalog", &r);
    }
    return snprintf(buf, (size_t)n, "app catalog: no cached index\n");
}

int lz_store_app_catalog_selftest(char *buf, int n)
{
    static const char valid[] =
        "{\"schema\":\"limitlezz.app.catalog.v1\",\"generated_at\":\"2026-06-18T00:00:00Z\","
        "\"apps\":["
        "{\"id\":\"weather.mesh\",\"name\":\"Weather Mesh\",\"version\":\"0.1.0\","
        "\"author\":\"Limitless\",\"description\":\"Local weather reports\","
        "\"icon\":\"weather\",\"hue\":48,\"api_version\":\"0.1\","
        "\"compatibility\":{\"min_os\":\"0.95.0\",\"api_versions\":[\"0.1\"],\"targets\":[\"tdeck\",\"sim\"]},"
        "\"permissions\":[\"display\",\"network_wifi\"],"
        "\"package_url\":\"https://apps.example.invalid/weather.mesh.zip\","
        "\"package_sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\","
        "\"package_bytes\":32768,"
        "\"screenshots\":[{\"url\":\"https://apps.example.invalid/weather.bmp\","
        "\"width\":320,\"height\":240,"
        "\"sha256\":\"abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789\"}]},"
        "{\"id\":\"notes.local\",\"name\":\"Field Notes\",\"version\":\"0.1.0\","
        "\"author\":\"Limitless\",\"description\":\"Simple local notes\","
        "\"icon\":\"notes\",\"api_version\":\"0.1\","
        "\"compatibility\":{\"min_os\":\"0.95.0\",\"api_versions\":[\"0.1\"],\"targets\":[\"tdeck\"]},"
        "\"permissions\":[\"display\",\"input\",\"storage\"],"
        "\"package_url\":\"https://apps.example.invalid/notes.local.zip\","
        "\"package_sha256\":\"abcdefabcdefabcdefabcdefabcdefabcdefabcdefabcdefabcdefabcdefabcd\","
        "\"package_bytes\":49152}]}";
    static const char invalid[] =
        "{\"schema\":\"limitlezz.app.catalog.v1\",\"apps\":["
        "{\"id\":\"bad.local\",\"name\":\"Bad\",\"version\":\"0.1.0\","
        "\"author\":\"Limitless\",\"description\":\"Bad checksum\",\"icon\":\"bug\","
        "\"api_version\":\"0.1\","
        "\"compatibility\":{\"min_os\":\"0.95.0\",\"api_versions\":[\"0.1\"],\"targets\":[\"tdeck\"]},"
        "\"permissions\":[\"display\"],\"package_url\":\"https://apps.example.invalid/bad.zip\","
        "\"package_sha256\":\"not-a-sha\",\"package_bytes\":1024}]}";

    lz_app_catalog_report_t ok, bad;
    bool valid_ok = lz_store_validate_app_catalog_json(valid, &ok);
    bool invalid_ok = lz_store_validate_app_catalog_json(invalid, &bad);
    const char *result = (valid_ok && ok.app_count == 2 && !invalid_ok &&
                          strcmp(bad.first_error, "bad sha256") == 0) ? "PASS" : "FAIL";
    return snprintf(buf, (size_t)n,
                    "App catalog selftest: %s valid=%d invalid_error=\"%s\"\n",
                    result, ok.app_count, bad.first_error);
    }
#define LZ_APP_INSTALL_ID_MAX 23
#define LZ_APP_STAGING_PREFIX ".install-"
#define LZ_APP_BACKUP_PREFIX ".previous-"

static bool app_install_temp_name(const char *name)
{
    return name &&
           (strncmp(name, LZ_APP_STAGING_PREFIX, strlen(LZ_APP_STAGING_PREFIX)) == 0 ||
            strncmp(name, LZ_APP_BACKUP_PREFIX, strlen(LZ_APP_BACKUP_PREFIX)) == 0);
}

#define LZ_APP_RETAINED_PREFIX ".retained-"

static bool app_retained_name(const char *name)
{
    return name && strncmp(name, LZ_APP_RETAINED_PREFIX, strlen(LZ_APP_RETAINED_PREFIX)) == 0;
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

static bool load_app_manifest(const char *pkg_dir, lz_local_app_t *app,
                              char *reason, size_t reason_cap)
{
    char manifest[136];
    path_join(manifest, sizeof manifest, pkg_dir, "manifest.json");
    errno = 0;
    FILE *f = fopen(manifest, "rb");
    if(!f && errno != ENOENT) g_scan_io_err = true;
    if(!f) return manifest_fail(reason, reason_cap, "missing manifest");

    char json[1537];
    size_t n = fread(json, 1, sizeof json - 1, f);
    if(ferror(f)) g_scan_io_err = true;
    fclose(f);
    json[n] = 0;
    if(n == 0) return manifest_fail(reason, reason_cap, "empty manifest");
    if(n >= sizeof json - 1) return manifest_fail(reason, reason_cap, "manifest too large");

    memset(app, 0, sizeof *app);
    app->hue = -1;
    snprintf(app->version, sizeof app->version, "0.0.0");
    snprintf(app->author, sizeof app->author, "local");
    snprintf(app->api_version, sizeof app->api_version, "0.1");
    snprintf(app->icon, sizeof app->icon, "description");
    app->permissions = LZ_APP_PERM_DISPLAY | LZ_APP_PERM_INPUT;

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
    if(!path_is_file(entry_path))
        return manifest_fail(reason, reason_cap, "missing entry file");

    snprintf(app->path, sizeof app->path, "%s", pkg_dir);
    return true;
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
    if(!path_mkdir(apps) || !path_is_dir(apps)) {
        set_err(err, err_cap, "apps mkdir failed");
        return false;
    }
    if(!remove_tree(staging, err, err_cap)) return false;
    if(!path_mkdir(staging) || !path_is_dir(staging)) {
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
    return remove_tree(staging, err, err_cap);
}

bool lz_store_promote_app_install(const char *id, char *err, int err_cap)
{
    lz_store_apps_changed();
    set_err(err, err_cap, "");
    char apps[128], live[160], staging[160], backup[160];
    if(!app_install_paths(id, apps, sizeof apps, live, sizeof live,
                          staging, sizeof staging, backup, sizeof backup,
                          err, err_cap))
        return false;
    if(!path_is_dir(staging)) {
        set_err(err, err_cap, "staging missing");
        return false;
    }

    lz_local_app_t app;
    char reason[48] = "invalid manifest";
    if(!load_app_manifest(staging, &app, reason, sizeof reason)) {
        set_err(err, err_cap, reason);
        return false;
    }
    if(strcmp(app.id, id) != 0) {
        set_err(err, err_cap, "id mismatch");
        return false;
    }
    if(!path_mkdir(apps) || !path_is_dir(apps)) {
        set_err(err, err_cap, "apps mkdir failed");
        return false;
    }
    if(path_is_file(live)) {
        set_err(err, err_cap, "live not dir");
        return false;
    }
    if(!remove_tree(backup, err, err_cap)) return false;

    bool had_live = path_is_dir(live);
    if(had_live && rename(live, backup) != 0) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: rename failed %s", dbg_base(live));
        set_err(err, err_cap, "backup failed");
        return false;
    }
    if(rename(staging, live) != 0) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "store: rename failed %s", dbg_base(staging));
        if(had_live) rename(backup, live);
        set_err(err, err_cap, "promote failed");
        return false;
    }
    if(had_live) {
        char cleanup_err[32];
        remove_tree(backup, cleanup_err, sizeof cleanup_err);
    }
    return true;
}

/* One walk of an apps folder: good packages go to `apps`, rejected ones to `iss`. */
typedef struct {
    lz_local_app_t       *apps; int app_cap, app_n;
    lz_local_app_issue_t *iss;  int iss_cap, iss_n;
} app_scan_t;

static void scan_app_root(const char *apps_dir, app_scan_t *s)
{
    errno = 0;
    DIR *d = opendir(apps_dir);
    if(!d) {
        if(errno != ENOENT) g_scan_io_err = true;   /* card trouble, not "no apps" */
        return;
    }

    struct dirent *e;
    while((s->app_n < s->app_cap || s->iss_n < s->iss_cap) && (e = readdir(d)) != NULL) {
        if(strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if(app_install_temp_name(e->d_name)) continue;
        if(app_retained_name(e->d_name)) continue;
        char pkg[128];
        path_join(pkg, sizeof pkg, apps_dir, e->d_name);
        if(!path_is_dir(pkg)) continue;

        lz_local_app_t app;
        char reason[48] = "invalid manifest";
        if(load_app_manifest(pkg, &app, reason, sizeof reason)) {
            if(s->app_n < s->app_cap && !local_app_seen(s->apps, s->app_n, app.id))
                s->apps[s->app_n++] = app;
        } else if(s->iss_n < s->iss_cap) {
            lz_local_app_issue_t *issue = &s->iss[s->iss_n++];
            memset(issue, 0, sizeof *issue);
            snprintf(issue->package, sizeof issue->package, "%s", e->d_name);
            snprintf(issue->reason, sizeof issue->reason, "%s", reason);
            snprintf(issue->path, sizeof issue->path, "%s", pkg);
        }
    }
    closedir(d);
}

static void scan_app_roots(app_scan_t *s)
{
    char dir[128];
    if(g_persist) {
        path_join(dir, sizeof dir, g_dir, "apps");
        scan_app_root(dir, s);

        const char *root = lz_store_file_root();
        if(root && strcmp(root, g_dir) != 0) {
            path_join(dir, sizeof dir, root, "apps");
            scan_app_root(dir, s);
        }
    }
    if(g_appfs_dir[0]) {
        path_join(dir, sizeof dir, g_appfs_dir, "apps");
        scan_app_root(dir, s);
    }
}

/* The walk costs ~58 ms on the device and Home asks on every build, so the
 * result stays in RAM until lz_store_apps_changed(). NULL = out of memory. */
static const app_scan_t *app_scan_cached(void)
{
    static app_scan_t c;
    if(!c.apps) {
        size_t sz = LZ_MAX_LOCAL_APPS * sizeof(lz_local_app_t) +
                    LZ_MAX_LOCAL_APP_ISSUES * sizeof(lz_local_app_issue_t);
#ifdef LZ_TARGET_TDECK
        c.apps = (lz_local_app_t *)heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
        if(!c.apps) c.apps = (lz_local_app_t *)malloc(sz);
        if(!c.apps) return NULL;
        c.app_cap = LZ_MAX_LOCAL_APPS;
        c.iss = (lz_local_app_issue_t *)(c.apps + LZ_MAX_LOCAL_APPS);
        c.iss_cap = LZ_MAX_LOCAL_APP_ISSUES;
    }
    if(!g_scan_valid) {
        c.app_n = c.iss_n = 0;
        g_scan_io_err = false;
        scan_app_roots(&c);
        g_scan_valid = !g_scan_io_err;      /* never remember a failed read */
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

bool lz_store_apps_known(bool appfs)
{
    return g_scan_valid && (appfs ? g_appfs_dir[0] != 0 : g_persist);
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

static bool parse_ota_manifest_json(const char *json, lz_ota_manifest_t *out)
{
    char schema[36];
    if(!json || !out) return false;
    out->found = true;
    out->valid = false;
    out->error[0] = 0;

    if(!json_get_string(json, "schema", schema, sizeof schema))
        return ota_fail(out, "missing schema");
    if(strcmp(schema, LZ_OTA_MANIFEST_SCHEMA) != 0)
        return ota_fail(out, "unsupported schema");
    if(!json_get_string(json, "version", out->version, sizeof out->version))
        return ota_fail(out, "missing version");
    if(!json_get_string(json, "channel", out->channel, sizeof out->channel))
        return ota_fail(out, "missing channel");
    if(!json_get_string(json, "board", out->board, sizeof out->board))
        return ota_fail(out, "missing board");
    if(!json_get_string(json, "firmware_url", out->firmware_url, sizeof out->firmware_url))
        return ota_fail(out, "missing firmware_url");
    if(!json_get_string(json, "sha256", out->sha256, sizeof out->sha256))
        return ota_fail(out, "missing sha256");
    if(!json_get_u32(json, "size", &out->size_bytes))
        return ota_fail(out, "missing size");

    json_get_string(json, "min_version", out->min_version, sizeof out->min_version);
    json_get_string(json, "notes_url", out->notes_url, sizeof out->notes_url);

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

static bool load_ota_manifest_path(const char *path, lz_ota_manifest_t *out)
{
    if(!path || !out || !path_is_file(path)) return false;
    memset(out, 0, sizeof *out);
    out->found = true;
    snprintf(out->source, sizeof out->source, "%s", path);

    FILE *f = fopen(path, "rb");
    if(!f) return ota_fail(out, "manifest unreadable");
    char json[2049];
    size_t n = fread(json, 1, sizeof json - 1, f);
    fclose(f);
    json[n] = 0;
    if(n == 0) return ota_fail(out, "empty manifest");
    if(n >= sizeof json - 1) return ota_fail(out, "manifest too large");

    parse_ota_manifest_json(json, out);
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
    bool ok_valid = parse_ota_manifest_json(good, &m) && m.valid &&
                    m.size_bytes == 1539920u && strcmp(m.board, LZ_OTA_BOARD_TDECK) == 0;

    memset(&m, 0, sizeof m);
    bool ok_sha = !parse_ota_manifest_json(bad_sha, &m) &&
                  strcmp(m.error, "bad sha256") == 0;
    char sha_error[48];
    snprintf(sha_error, sizeof sha_error, "%s", m.error);

    memset(&m, 0, sizeof m);
    bool ok_size = !parse_ota_manifest_json(bad_size, &m) &&
                   strcmp(m.error, "bad size") == 0;

    bool pass = ok_valid && ok_sha && ok_size;
    return snprintf(buf, (size_t)n, "OTA manifest selftest: %s valid=%d invalid_error=\"%s\"",
                    pass ? "PASS" : "FAIL", ok_valid ? 1 : 0,
                    sha_error[0] ? sha_error : "-");
}

bool lz_store_prepare_app_data(const lz_local_app_t *app, char *path_out, int path_cap,
                               char *err, int err_cap)
{
    if(path_out && path_cap > 0) path_out[0] = 0;
    if(err && err_cap > 0) err[0] = 0;
    if(!g_persist) {
        if(err && err_cap > 0) snprintf(err, (size_t)err_cap, "storage unavailable");
        return false;
    }
    if(!app || !app->path[0] || !path_is_dir(app->path)) {
        if(err && err_cap > 0) snprintf(err, (size_t)err_cap, "package missing");
        return false;
    }
    char data[128];
    path_join(data, sizeof data, app->path, "data");
    if(!path_is_dir(data)) {
        char retained[128], retained_data[160];
        char restore_err[32];
        restore_err[0] = 0;
        if(app_retained_paths(app->id, retained, sizeof retained,
                              retained_data, sizeof retained_data,
                              restore_err, sizeof restore_err) &&
           path_is_dir(retained_data)) {
            lz_store_apps_changed();
            if(rename(retained_data, data) != 0) {
                lz_dbg_log(LZ_DBG_ERR, NULL, "store: rename failed %s", dbg_base(data));
                if(err && err_cap > 0) snprintf(err, (size_t)err_cap, "data restore failed");
                return false;
            }
            path_rmdir(retained);
        }
    }
    if(!path_mkdir(data) || !path_is_dir(data)) {
        if(err && err_cap > 0) snprintf(err, (size_t)err_cap, "data mkdir failed");
        return false;
    }
    if(path_out && path_cap > 0) snprintf(path_out, (size_t)path_cap, "%s", data);
    return true;
}

bool lz_store_uninstall_local_app(const lz_local_app_t *app, bool keep_data,
                                  char *err, int err_cap)
{
    lz_store_apps_changed();
    set_err(err, err_cap, "");
    if(!g_persist) {
        set_err(err, err_cap, "storage unavailable");
        return false;
    }
    if(!app || !app->id[0] || !app->path[0] || !path_is_dir(app->path)) {
        set_err(err, err_cap, "package missing");
        return false;
    }
    if(!safe_id(app->id) || !app_path_in_primary_apps(app->path)) {
        set_err(err, err_cap, "not removable");
        return false;
    }

    char data[128];
    path_join(data, sizeof data, app->path, "data");
    if(keep_data && path_is_dir(data)) {
        char retained[128], retained_data[160];
        if(!app_retained_paths(app->id, retained, sizeof retained,
                               retained_data, sizeof retained_data,
                               err, err_cap))
            return false;
        if(!remove_tree(retained, err, err_cap)) return false;
        if(!path_mkdir(retained) || !path_is_dir(retained)) {
            set_err(err, err_cap, "retain mkdir failed");
            return false;
        }
        if(rename(data, retained_data) != 0) {
            lz_dbg_log(LZ_DBG_ERR, NULL, "store: rename failed %s", dbg_base(data));
            set_err(err, err_cap, "retain failed");
            return false;
        }
    }

    return remove_tree(app->path, err, err_cap);
}

bool lz_store_app_data_usage(const lz_local_app_t *app, uint32_t *used, uint32_t *quota,
                             char *err, int err_cap)
{
    if(used) *used = 0;
    if(quota) *quota = LZ_LOCAL_APP_DATA_QUOTA_BYTES;
    if(err && err_cap > 0) err[0] = 0;
    if(!app || !app->path[0] || !path_is_dir(app->path)) {
        set_err(err, err_cap, "package missing");
        return false;
    }
    char data[128];
    path_join(data, sizeof data, app->path, "data");
    if(!path_is_dir(data)) return true;
    int entries = 0;
    uint32_t total = 0;
    if(!app_data_usage_walk(data, 0, &entries, &total, err, err_cap)) return false;
    if(used) *used = total;
    return true;
}

bool lz_store_clear_app_data(const lz_local_app_t *app, char *err, int err_cap)
{
    lz_store_apps_changed();
    if(err && err_cap > 0) err[0] = 0;
    if(!app || !app->path[0] || !path_is_dir(app->path)) {
        set_err(err, err_cap, "package missing");
        return false;
    }
    if((app->permissions & LZ_APP_PERM_STORAGE) == 0) {
        set_err(err, err_cap, "storage not requested");
        return false;
    }

    char data[128];
    if(!lz_store_prepare_app_data(app, data, sizeof data, err, err_cap))
        return false;
    int entries = 0;
    if(!app_data_clear_walk(data, 0, &entries, err, err_cap))
        return false;
    if(!path_mkdir(data) || !path_is_dir(data)) {
        set_err(err, err_cap, "data mkdir failed");
        return false;
    }
    return true;
}

/* SDK 0.1 launch shell: load bounded display metadata from the app entry file
 * without executing script code or granting hardware access. */
bool lz_store_start_local_app(const lz_local_app_t *app, lz_local_app_session_t *out)
{
    if(!out) return false;
    memset(out, 0, sizeof *out);
    out->runtime_budget_bytes = LZ_LOCAL_APP_RUNTIME_BUDGET_BYTES;
    if(!app || !app->id[0]) return app_session_fail(out, app, "missing app");
    out->permissions = app->permissions;
    snprintf(out->title, sizeof out->title, "%s", app->name[0] ? app->name : app->id);
    snprintf(out->status, sizeof out->status, "SDK %s foreground sandbox",
             app->api_version[0] ? app->api_version : "0.1");

    if((app->permissions & LZ_APP_PERM_DISPLAY) == 0)
        return app_session_fail(out, app, "display permission missing");
    if(!app->path[0] || !path_is_dir(app->path))
        return app_session_fail(out, app, "package missing");
    if(!safe_entry(app->entry))
        return app_session_fail(out, app, "unsafe entry");

    if(app->permissions & LZ_APP_PERM_STORAGE) {
        char err[48];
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
    struct stat st;
    if(stat(entry_path, &st) != 0 || S_ISDIR(st.st_mode))
        return app_session_fail(out, app, "missing entry file");
    if(st.st_size < 0 || (unsigned long long)st.st_size > LZ_LOCAL_APP_ENTRY_MAX)
        return app_session_fail(out, app, "entry too large");

    FILE *f = fopen(entry_path, "rb");
    if(!f) return app_session_fail(out, app, "missing entry file");

    char raw[LZ_LOCAL_APP_ENTRY_MAX + 1];
    size_t n = fread(raw, 1, sizeof raw - 1, f);
    fclose(f);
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

void lz_store_append(const char *addr, const lz_msg_rt *m)
{
    if(!g_persist) return;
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
    const long start = known ? (long)st.st_size : 0;
    known = known || errno == ENOENT;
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
}

static void msgs_reverse(lz_msg_rt *m, int from, int to)
{
    for(to--; from < to; from++, to--) { lz_msg_rt t = m[from]; m[from] = m[to]; m[to] = t; }
}

/* stream the log once, keep the last `cap` records in the caller's ring;
 * returns count stored (ring is in arrival order) */
int lz_store_load_tail(const char *addr, lz_msg_rt *ring, int cap)
{
    if(!g_persist) return 0;
    char name[24], path[128];
    log_name(name, sizeof name, addr);
    path_for(path, sizeof path, name);
    FILE *f = fopen(path, "rb");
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

bool lz_store_find_delivery(const char *addr, uint32_t pkt_id, lz_msg_rt *out)
{
    if(!g_persist || !pkt_id || !out) return false;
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
    if(!f) return 0;            /* no history saved for this chat: normal */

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
    if(fclose(f) != 0) wrote = false;
    if(ok && !wrote) return -1;
    if(ok) sent_hint_put(name, new_pkt_id, at);
    return ok;
}

bool lz_store_update_delivery(const char *addr, uint32_t old_pkt_id,
                              uint32_t new_pkt_id, uint8_t status,
                              uint8_t retries, uint8_t fail_reason)
{
    if(!g_persist || !old_pkt_id) return false;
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

bool lz_store_save_threads(const lz_thread_rt *t, int n)
{
    if(!g_persist) return true;
    if(g_held & LZ_FILE_THREADS) return false;
    char path[128], tmp[132];
    path_for(path, sizeof path, "threads.idx");
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = save_begin(tmp, path);
    if(!f) return false;
    for(int i = 0; i < n; i++) {
        char text[sizeof t[i].last_text], name[sizeof t[i].name];
        one_line(text, sizeof text, t[i].last_text, false);
        one_line(name, sizeof name, t[i].name, true);
        fprintf(f, "%s|%d|%u|%u|%d|%d|%s|%s|%s\n",
                t[i].addr, (int)t[i].net, (unsigned)t[i].node_num,
                (unsigned)t[i].last_ts, t[i].unread, t[i].messageable ? 1 : 0,
                t[i].path, name, text);
    }
    return commit_tmp(f, tmp, path, LZ_FILE_THREADS);
}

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
int lz_store_load_threads(lz_thread_rt *out, int cap)
{
    if(!g_persist) return 0;
    char path[128];
    path_for(path, sizeof path, "threads.idx");
    bool failed, bad = false;
    FILE *f = open_or_tmp(path, &failed);
    lz_store_hold(LZ_FILE_THREADS, failed, "threads.idx");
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
        lz_thread_rt *t = &out[n++];
        memset(t, 0, sizeof *t);
        snprintf(t->addr, sizeof t->addr, "%s", addr);
        t->net = atoi(net) == 1 ? LZ_NET_MC : LZ_NET_MT;
        t->node_num = (uint32_t)strtoul(num, NULL, 10);
        t->last_ts = (uint32_t)strtoul(ts, NULL, 10);
        t->unread = atoi(unread);
        t->messageable = atoi(msgable) != 0;
        t->is_channel = (t->node_num == LZ_BROADCAST);   /* broadcast = channel */
        snprintf(t->path, sizeof t->path, "%s", pathf);
        snprintf(t->name, sizeof t->name, "%s", name);
        snprintf(t->last_text, sizeof t->last_text, "%s", text);
    }
    lz_store_hold(LZ_FILE_THREADS, ferror(f) != 0, "threads.idx");
    fclose(f);
    if(bad) lz_store_damaged(LZ_FILE_THREADS, "threads.idx");
    return n;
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
    snprintf(line, sizeof line, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n",
            LZ_SETTINGS_SCHEMA_VERSION,
            s->net_mt ? 1 : 0, s->net_mc ? 1 : 0, lz_airtime_mode_clamp(s->airtime),
            s->tx, s->gps ? 1 : 0,
            s->bright, s->timeout, s->kb_light, s->tz_idx,
            s->clock24 ? 1 : 0, s->save ? 1 : 0, s->developer ? 1 : 0,
            lz_app_source_clamp(s->app_source),
            (s->look >= 0 && s->look <= 2) ? s->look : 0);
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
    int developer = 0, app_source = LZ_APP_SOURCE_OFFICIAL, look = 0;
    if(ver == LZ_SETTINGS_SCHEMA_VERSION) {
        int got = sscanf(line, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d",
                         &ver, &mt, &mc, &airtime, &tx, &gps, &bright, &timeout, &kb, &tz,
                         &clock24, &save, &developer, &app_source, &look);
        if(got != 15) return false;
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
                            s.app_source == LZ_APP_SOURCE_COMMUNITY && s.look == 2,
                            err, err_cap, "v5 parse failed"))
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
    if(fgets(line, sizeof line, f)) {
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
    fprintf(f, "%s|%u|%s|%d|%s|%s|%d|%d|%u|%.1f|%s|%s|%s|%s|%u|%ld|%ld|%ld|%u|%u|%u|%u|%d|%u|%u|%u\n",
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
            (unsigned)nd->pressure10, (unsigned)nd->uptime_s);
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
         *uptime = cur;   /* trailing optional fields may be absent */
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
                        !n.has_key && n.pos_flags == 0 && n.telem_flags == 0,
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
                        n.pressure10 == 10132 && n.uptime_s == 4567u,
                        err, err_cap, "v2 node row failed"))
        return false;

    char header[] = "# lz_nodes 2";
    if(!node_test_check(!node_parse_line(header, &n),
                        err, err_cap, "schema header parsed as node"))
        return false;
    return true;
}
