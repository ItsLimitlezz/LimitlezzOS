/**
 * A small HTTP/1.1 GET for the App Store and the software update: one request
 * per connection, resume with Range, redirects (never from https to http), plain
 * or chunked bodies.
 */
#ifndef LZ_HTTP_H
#define LZ_HTTP_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_URL_MAX 256          /* an address that somebody types in or that a list holds */
#define LZ_URL_HOP 1536         /* one a server redirects to: GitHub's are about 1000 long */

/* A server that sends headers one byte at a time never counts as silent. This is
 * the most all of them together may take. (A slow body only takes long: it has a
 * size, shows a percentage and can be cancelled.) */
extern uint32_t lz_http_head_ms;

enum {
    LZ_HTTP_OK = 0,
    LZ_HTTP_UNREACHABLE,        /* no connection */
    LZ_HTTP_UNTRUSTED,          /* the server's certificate is wrong */
    LZ_HTTP_STATUS,             /* the server said no: see .status */
    LZ_HTTP_BAD,                /* not an answer we understand */
    LZ_HTTP_LOST,               /* went away in the middle */
    LZ_HTTP_CANCELLED,
};

typedef struct {
    void    *net;
    const volatile bool *cancel;
    int      status;
    uint32_t start;             /* first byte of the body within the file */
    int64_t  total;             /* size of the whole file, -1 = not told */
    int64_t  left;              /* body bytes to come, -1 = until the end */
    bool     chunked, body_done;
    uint32_t head_t0;           /* when the headers, or a line between chunks, began */
    int      in_n, in_pos;
    uint8_t  in[512];
    char     line[LZ_URL_HOP + 256];    /* also the request */
    bool     line_cut;          /* it was longer than that */
    char     url[LZ_URL_HOP], next[LZ_URL_HOP];
} lz_http_t;                    /* 5.5 KB: never on a stack */

/* `ref` as found in a page at `base`. False = not a web address or too long. */
bool lz_url_resolve(const char *base, const char *ref, char *out, int cap);

int  lz_http_get(lz_http_t *h, const char *url, uint32_t from, const volatile bool *cancel);
int  lz_http_read(lz_http_t *h, uint8_t *buf, int cap, int *got);   /* *got == 0 with OK = end */
void lz_http_close(lz_http_t *h);

#ifdef __cplusplus
}
#endif

#endif
