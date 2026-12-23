#include "lzpkg.h"
#include "appstore_port.h"
#include "mesh.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define make_dir(p) _mkdir(p)
#else
#include <unistd.h>
#define make_dir(p) mkdir(p, 0755)
#endif
#ifndef O_BINARY
#define O_BINARY 0
#endif

#define BLOCK 512

/* ustar header fields */
enum { H_NAME = 0, H_SIZE = 124, H_SUM = 148, H_TYPE = 156, H_MAGIC = 257, H_PREFIX = 345 };

static int refuse(char *why, int cap, const char *text)
{
    snprintf(why, (size_t)cap, "%s", text);
    return LZPKG_REFUSED;
}

/* digits up to a space or NUL; anything else (GNU base-256 included) is -1 */
static long octal(const uint8_t *p, int n)
{
    long v = 0;
    int i = 0;
    while(i < n && p[i] >= '0' && p[i] <= '7' && v < (1L << 27)) v = v * 8 + (p[i++] - '0');
    return i == 0 || i == n || (p[i] != 0 && p[i] != ' ') ? -1 : v;
}

static bool checksum_ok(const uint8_t *h)
{
    long sum = 0;
    for(int i = 0; i < BLOCK; i++) sum += i >= H_SUM && i < H_SUM + 8 ? ' ' : h[i];
    return octal(h + H_SUM, 8) == sum;
}

static bool is_zero(const uint8_t *p)
{
    for(int i = 0; i < BLOCK; i++) if(p[i]) return false;
    return true;
}

/* A short whitelist: no "..", no absolute path, no drive letter, no "~1" short
 * names, no trailing dot or space (FAT drops those), nothing hidden. */
bool lzpkg_path_ok(const char *path)
{
    int len = (int)strlen(path), depth = 0, part = 0;
    if(len == 0 || len > LZPKG_MAX_PATH) return false;
    for(int i = 0; i <= len; i++) {
        char c = path[i];
        if(c == '/' || c == 0) {
            if(part == 0 || path[i - 1] == '.' || path[i - 1] == ' ') return false;
            if(c == '/' && ++depth > LZPKG_MAX_DEPTH) return false;
            part = 0;
            continue;
        }
        bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                     c == '_' || c == '-';
        if(!plain && (part == 0 || (c != '.' && c != ' '))) return false;
        part++;
    }
    /* data/ belongs to the user and survives updates */
    return !(strncasecmp(path, "data", 4) == 0 && (path[4] == 0 || path[4] == '/'));
}

/* the folders above `full` that are still missing */
static int make_parents(char *full, size_t root, int *dirs, char *why, int cap)
{
    for(char *p = full + root + 1; (p = strchr(p, '/')) != NULL; p++) {
        *p = 0;
        int at = lz_store_look(full, NULL), e = LZPKG_OK;
        lz_port_breathe();
        if(at == LZ_AT_ERROR) e = LZPKG_READ;
        else if(at == LZ_AT_FILE) e = refuse(why, cap, "a file and a folder share a name");
        else if(at == LZ_AT_NOTHING && ++*dirs > LZPKG_MAX_DIRS) e = refuse(why, cap, "too many folders");
        else if(at == LZ_AT_NOTHING) { if(make_dir(full) != 0) e = LZPKG_WRITE; lz_port_breathe(); }
        *p = '/';
        if(e) return e;
    }
    return LZPKG_OK;
}

/* The next block of the package. It is whole blocks: a part of one is a card that failed */
static int next_block(int in, uint8_t *b, char *why, int cap)
{
    int n = (int)read(in, b, BLOCK);
    lz_port_breathe();
    return n == BLOCK ? LZPKG_OK : n ? LZPKG_READ : refuse(why, cap, "ends too early");
}

static int unpack(int in, const char *dest, uint32_t max_bytes, uint8_t *b, const volatile bool *cancel,
                  volatile uint32_t *progress, char *why, int cap)
{
    char full[128 + LZPKG_MAX_PATH + 2];
    size_t root = strlen(dest);
    if(root > 128) return LZPKG_WRITE;
    uint32_t written = 0;
    int files = 0, dirs = 0;

    for(;;) {
        int e = next_block(in, b, why, cap);
        if(e) return e;
        if(is_zero(b)) return files ? LZPKG_OK : refuse(why, cap, "is empty");
        if(memcmp(b + H_MAGIC, "ustar", 5) != 0 || !checksum_ok(b)) return refuse(why, cap, "not a package");
        if(b[H_TYPE] != '0' && b[H_TYPE] != 0) return refuse(why, cap, "holds something other than files");
        if(b[H_PREFIX] || b[H_NAME + 99] || !lzpkg_path_ok((char *)b)) return refuse(why, cap, "unsafe file name");
        if(++files > LZPKG_MAX_FILES) return refuse(why, cap, "too many files");
        long size = octal(b + H_SIZE, 12);
        if(size < 0 || (uint32_t)size > max_bytes - written) return refuse(why, cap, "larger than announced");
        written += (uint32_t)size;

        snprintf(full, sizeof full, "%s/%s", dest, (char *)b);
        e = make_parents(full, root, &dirs, why, cap);
        if(e) return e;
        int at = lz_store_look(full, NULL);
        if(at != LZ_AT_NOTHING) return at == LZ_AT_ERROR ? LZPKG_READ : refuse(why, cap, "the same name twice");
        int out = open(full, O_WRONLY | O_CREAT | O_EXCL | O_BINARY, 0644);
        lz_port_breathe();
        if(out < 0) return LZPKG_WRITE;
        for(long left = size; left > 0 && !e; left -= BLOCK) {
            int n = left < BLOCK ? (int)left : BLOCK;
            if(*cancel) e = LZPKG_CANCELLED;
            else if((e = next_block(in, b, why, cap)) == LZPKG_OK) {
                if(!lz_port_write(out, b, n)) e = LZPKG_WRITE;
                *progress += (uint32_t)n;
                lz_port_breathe();
            }
        }
        if(close(out) != 0 && !e) e = LZPKG_WRITE;
        lz_port_breathe();
        if(e) return e;
    }
}

int lzpkg_unpack(const char *package, const char *dest, uint32_t max_bytes, uint8_t *buf,
                 const volatile bool *cancel, volatile uint32_t *progress, char *why, int why_cap)
{
    int in = open(package, O_RDONLY | O_BINARY);
    if(in < 0) return LZPKG_READ;
    int e = unpack(in, dest, max_bytes, buf, cancel, progress, why, why_cap);
    close(in);
    return e;
}
