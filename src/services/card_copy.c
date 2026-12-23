/* card_copy: implementation, see card_copy.h for the protocol. */
#include "card_copy.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef O_BINARY
#define O_BINARY 0
#endif
#ifdef LZ_TARGET_SIM
int sim_card_read(int fd, void *b, size_t n);           /* sim_fs.c: can be told to fail */
#define read sim_card_read
#endif

#define LOCKED "the T-Deck is locked"
#define BLOCK 4096                      /* what sd_bus.cpp reads in one go: the radio is not held up */

const char *lz_store_file_root(void);
/* a file or folder stays open here over several passes of loop(): a store that can start
 * the card again has its own version of these, which keep the two apart */
__attribute__((weak)) bool lz_card_use(void) { return true; }
__attribute__((weak)) void lz_card_done(void) { }

static struct {
    uint8_t  raw[BLOCK];                /* first, so it is aligned */
    char     what;                      /* 'l' list, 'g' get, 0 = nothing to do */
    bool     used;                      /* lz_card_use() said yes */
    unsigned id;
    long     at;                        /* get: the next byte; list: entries so far */
    int      left;                      /* blocks still to send */
    DIR     *dir;
    int      fd;
    char     rel[LZ_CARD_LINE], path[LZ_CARD_LINE + 32], entry[LZ_CARD_LINE + 32 + 260];
    char     out[BLOCK / 7 * 8 + 80];
} *g;                                   /* 10 KB of PSRAM, taken by the first request */

static bool say(const lz_mirror_io_t *io, const char *fmt, ...)
{
    int n = snprintf(g->out, sizeof g->out, "%cB %u ", LZ_MIRROR_RS, g->id);
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(g->out + n, sizeof g->out - (size_t)n - 1, fmt, ap);
    va_end(ap);
    g->out[n++] = '\n';
    return io->write(g->out, (size_t)n);
}

static bool say_block(const lz_mirror_io_t *io, int len)
{
    uint32_t crc = ~0u, acc = 0;
    for(int i = 0; i < len; i++) {
        crc ^= g->raw[i];
        for(int k = 0; k < 8; k++) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0);
    }
    int n = snprintf(g->out, 80, "%cB %u b %ld %d %08lx ", LZ_MIRROR_RS, g->id, g->at, len, (unsigned long)~crc);
    int bits = 0;
    for(int i = 0; i < len; i++) {
        acc = acc << 8 | g->raw[i];
        for(bits += 8; bits >= 7; ) { bits -= 7; g->out[n++] = (char)(0x80 | (acc >> bits & 0x7F)); }
    }
    if(bits) g->out[n++] = (char)(0x80 | (acc << (7 - bits) & 0x7F));
    g->out[n++] = '\n';
    return io->write(g->out, (size_t)n);
}

/* below the card only: no empty part, no "." and no ".." (FAT takes \ for / as well) */
static bool path_ok(const char *p)
{
    for(;; p++) {
        size_t n = strcspn(p, "/\\");
        if(n == 0 || (n <= 2 && !strncmp(p, "..", n))) return false;
        p += n;
        if(!*p) return true;
    }
}

static void finish(void)
{
    if(g->dir) closedir(g->dir);
    if(g->fd >= 0) close(g->fd);
    if(g->used) lz_card_done();
    g->dir = NULL;
    g->fd = -1;
    g->used = false;
    g->what = 0;
}

bool lz_card_line(const char *line, const lz_mirror_io_t *io)
{
    if(strncmp(line, "@sd ", 4)) return false;
    if(!g) {
        g = io->alloc ? io->alloc(sizeof *g) : NULL;
        if(!g) return true;
        memset(g, 0, sizeof *g);
        g->fd = -1;
    }
    finish();
    int n = 0;
    g->at = g->left = 0;
    if(sscanf(line, "@sd %u ls%n", &g->id, &n) == 1 && n) g->what = 'l';
    else if(sscanf(line, "@sd %u get %ld %d%n", &g->id, &g->at, &g->left, &n) == 3 && g->at >= 0) g->what = 'g';
    else return true;
    snprintf(g->rel, sizeof g->rel, "%s", line + n + (line[n] == ' '));
    return true;
}

static const char *why(void) { return errno == ENOENT ? "it is gone" : "cannot be read"; }

/* open what was asked for; why not, or NULL */
static const char *begin(struct stat *st)
{
    const char *root = lz_store_file_root();
    if(!root || !(g->used = lz_card_use())) return "no card";
    if(lz_card_ui_locked(true)) return LOCKED;
    bool card = g->what == 'l' && !g->rel[0];
    if(!card && !path_ok(g->rel)) return "bad path";
    snprintf(g->path, sizeof g->path, "%s%s%s", root, card ? "" : "/", g->rel);
    errno = 0;
    if(g->what == 'l') return (g->dir = opendir(g->path)) ? NULL : why();
    if(stat(g->path, st) || !S_ISREG(st->st_mode)) return why();
    g->fd = open(g->path, O_RDONLY | O_BINARY);
    return g->fd >= 0 && lseek(g->fd, g->at, SEEK_SET) == g->at ? NULL : why();
}

void lz_card_poll(const lz_mirror_io_t *io)
{
    if(!g || !g->what) return;
    struct stat st;
    memset(&st, 0, sizeof st);
    const char *bad = NULL;
    bool sent = true, end = false;
    if(!g->dir && g->fd < 0) {
        bad = begin(&st);
        if(!bad) sent = say(io, "s %ld %ld %s", (long)st.st_size, (long)st.st_mtime, g->rel);
    } else if(lz_card_ui_locked(false)) {
        bad = LOCKED;
    } else if(g->dir) {
        errno = 0;
        struct dirent *e = readdir(g->dir);
        if(!e) {
            end = !errno;
            if(end) say(io, "z %ld 0", g->at);
            else bad = "cannot be read";                 /* names would be missing */
        } else if(strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
            snprintf(g->entry, sizeof g->entry, "%s/%s", g->path, e->d_name);
            if(stat(g->entry, &st)) st.st_size = -1;     /* named all the same: the backup lacks something */
            sent = say(io, "%c %ld %ld %s", S_ISDIR(st.st_mode) ? 'd' : 'l',
                       (long)st.st_size, (long)st.st_mtime, e->d_name);
            g->at++;
        }
    } else if(g->left > 0) {
        int n = (int)read(g->fd, g->raw, BLOCK);
        if(n < 0) bad = "cannot be read";
        else if(n == 0) g->left = 0;
        else { sent = say_block(io, n); g->at += n; g->left--; }
    } else {
        end = !stat(g->path, &st);
        if(end) say(io, "z %ld %ld", (long)st.st_size, (long)st.st_mtime);
        else bad = why();
    }
    if(bad) say(io, "e %s", bad);
    if(bad || end || !sent) finish();                    /* not sent: nobody reads, the host asks again */
}
