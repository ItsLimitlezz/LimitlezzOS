#include "lz_http.h"
#include "appstore_port.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define IDLE_MS       15000     /* silence from the server that counts as lost */
#define MAX_REDIRECTS 3
#define MAX_HEADERS   80

extern uint32_t lz_tick_ms(void);

uint32_t lz_http_head_ms = 20000;

static bool is_https(const char *url) { return strncmp(url, "https://", 8) == 0; }
static bool is_url(const char *url)   { return is_https(url) || strncmp(url, "http://", 7) == 0; }

/* no spaces or control characters: they could smuggle header lines */
static bool clean(const char *s)
{
    for(; *s; s++) if((unsigned char)*s <= ' ' || (unsigned char)*s >= 127) return false;
    return true;
}

bool lz_url_resolve(const char *base, const char *ref, char *out, int cap)
{
    if(!ref[0] || !clean(ref)) return false;
    if(strstr(ref, "://")) {
        if(!is_url(ref) || (is_https(base) && !is_https(ref))) return false;
        return snprintf(out, (size_t)cap, "%s", ref) < cap;
    }
    if(!is_url(base) || strncmp(ref, "//", 2) == 0) return false;
    const char *path = strchr(strstr(base, "://") + 3, '/');
    int keep = path ? (int)(path - base) : (int)strlen(base);       /* https://host */
    if(ref[0] != '/' && path) {
        const char *q = strpbrk(path, "?#"), *slash = path;
        for(const char *p = path; *p && p != q; p++) if(*p == '/') slash = p;
        keep = (int)(slash - base);
    }
    return snprintf(out, (size_t)cap, "%.*s%s%s", keep, base, ref[0] == '/' ? "" : "/", ref) < cap;
}

/* more bytes into h->in; OK with in_n == 0 = the server closed */
static int fill(lz_http_t *h)
{
    uint32_t t0 = lz_tick_ms();
    h->in_pos = h->in_n = 0;
    for(;;) {
        if(h->cancel && *h->cancel) return LZ_HTTP_CANCELLED;
        int n = lz_net_recv(h->net, h->in, sizeof h->in);
        if(n >= 0) { h->in_n = n; return LZ_HTTP_OK; }
        if(n == LZ_NET_LOST || lz_tick_ms() - t0 > IDLE_MS) return LZ_HTTP_LOST;
    }
}

/* one line without its CRLF; the rest of an overlong line is dropped */
static int read_line(lz_http_t *h)
{
    int n = 0;
    h->line_cut = false;
    for(;;) {
        if(h->in_pos >= h->in_n) {
            int e = fill(h);
            if(e) return e;
            if(h->in_n == 0 || lz_tick_ms() - h->head_t0 > lz_http_head_ms) return LZ_HTTP_LOST;
        }
        char c = (char)h->in[h->in_pos++];
        if(c == '\n') break;
        if(n < (int)sizeof h->line - 1) h->line[n++] = c;
        else h->line_cut = true;
    }
    if(n && h->line[n - 1] == '\r') n--;
    h->line[n] = 0;
    return LZ_HTTP_OK;
}

static const char *header(const char *line, const char *name)
{
    size_t n = strlen(name);
    if(strncasecmp(line, name, n) != 0 || line[n] != ':') return NULL;
    line += n + 1;
    while(*line == ' ' || *line == '\t') line++;
    return line;
}

static int request(lz_http_t *h, uint32_t from)
{
    bool tls = is_https(h->url);
    const char *host = strstr(h->url, "://") + 3, *path = strpbrk(host, "/?#");
    int host_n = path ? (int)(path - host) : (int)strlen(host);
    char name[100];
    if(host_n <= 0 || host_n >= (int)sizeof name || memchr(host, '@', (size_t)host_n)) return LZ_HTTP_BAD;
    memcpy(name, host, (size_t)host_n);
    name[host_n] = 0;
    int port = tls ? 443 : 80;
    char *colon = strchr(name, ':');
    if(colon) { *colon = 0; port = atoi(colon + 1); }
    if(port <= 0 || port > 65535) return LZ_HTTP_BAD;

    int res = LZ_NET_UNREACHABLE;
    h->net = lz_net_open(name, (uint16_t)port, tls, &res);
    if(!h->net) return res == LZ_NET_UNTRUSTED ? LZ_HTTP_UNTRUSTED : LZ_HTTP_UNREACHABLE;

    char range[40] = "";
    if(from) snprintf(range, sizeof range, "Range: bytes=%lu-\r\n", (unsigned long)from);
    int n = snprintf(h->line, sizeof h->line,
                     "GET %s%s HTTP/1.1\r\nHost: %.*s\r\nUser-Agent: LimitlezzOS\r\n"
                     "Accept-Encoding: identity\r\n%sConnection: close\r\n\r\n",
                     path && *path == '/' ? "" : "/", path ? path : "", host_n, host, range);
    if(n >= (int)sizeof h->line) return LZ_HTTP_BAD;
    if(!lz_net_send(h->net, h->line, n)) return LZ_HTTP_LOST;
    h->head_t0 = lz_tick_ms();

    int e = read_line(h);
    if(e) return e;
    if(strncmp(h->line, "HTTP/1.", 7) != 0 || strlen(h->line) < 12) return LZ_HTTP_BAD;
    h->status = atoi(h->line + 9);
    for(int i = 0; ; i++) {
        if(i == MAX_HEADERS) return LZ_HTTP_BAD;
        if((e = read_line(h)) != 0) return e;
        if(!h->line[0]) break;
        const char *v;
        if((v = header(h->line, "Content-Length"))) h->left = strtoll(v, NULL, 10);
        else if((v = header(h->line, "Transfer-Encoding"))) h->chunked = strcasecmp(v, "chunked") == 0;
        else if((v = header(h->line, "Location"))) {
            if(h->line_cut || snprintf(h->next, sizeof h->next, "%s", v) >= (int)sizeof h->next) return LZ_HTTP_BAD;
        }
        else if((v = header(h->line, "Content-Encoding"))) { if(strcasecmp(v, "identity") != 0) return LZ_HTTP_BAD; }
        else if((v = header(h->line, "Content-Range"))) {
            unsigned long a, b, all;
            if(sscanf(v, "bytes %lu-%lu/%lu", &a, &b, &all) == 3) { h->start = (uint32_t)a; h->total = all; }
        }
    }
    if(h->left < 0) h->left = -1;
    return LZ_HTTP_OK;
}

int lz_http_get(lz_http_t *h, const char *url, uint32_t from, const volatile bool *cancel)
{
    memset(h, 0, sizeof *h);
    if(!is_url(url) || !clean(url) || snprintf(h->url, sizeof h->url, "%s", url) >= (int)sizeof h->url)
        return LZ_HTTP_BAD;
    for(int hop = 0; ; hop++) {
        h->next[0] = 0;
        h->cancel = cancel;
        h->total = h->left = -1;
        h->start = 0;
        h->chunked = false;
        h->in_n = h->in_pos = 0;
        if(cancel && *cancel) return LZ_HTTP_CANCELLED;
        int e = request(h, from);
        if(e) { lz_http_close(h); return e; }
        if(h->status == 200) { h->start = 0; h->total = h->chunked ? -1 : h->left; return LZ_HTTP_OK; }
        if(h->status == 206 && from && h->start == from) return LZ_HTTP_OK;
        lz_http_close(h);
        if(h->status < 300 || h->status > 399) return h->status == 206 ? LZ_HTTP_BAD : LZ_HTTP_STATUS;
        /* the new address ends up in h->url; `line` is free to build it in */
        if(hop == MAX_REDIRECTS || !lz_url_resolve(h->url, h->next, h->line, sizeof h->url)) return LZ_HTTP_BAD;
        memcpy(h->url, h->line, sizeof h->url);
    }
}

int lz_http_read(lz_http_t *h, uint8_t *buf, int cap, int *got)
{
    *got = 0;
    while(*got < cap && !h->body_done) {
        if(h->chunked && h->left <= 0) {
            /* -1 = the first chunk, 0 = one just ended (its CRLF comes first) */
            h->head_t0 = lz_tick_ms();
            int e = h->left == 0 ? read_line(h) : LZ_HTTP_OK;
            if(!e) e = read_line(h);
            if(e) return e;
            char *end;
            long n = strtol(h->line, &end, 16);
            if(end == h->line || n < 0) return LZ_HTTP_BAD;
            h->left = n;
            if(n == 0) { h->body_done = true; break; }
        }
        if(h->left == 0) { h->body_done = true; break; }
        if(h->in_pos >= h->in_n) {
            int e = fill(h);
            if(e) return e;
            if(h->in_n == 0) {
                if(h->left > 0 || h->chunked) return LZ_HTTP_LOST;
                h->body_done = true;            /* no length given: the end is the end */
                break;
            }
        }
        int n = h->in_n - h->in_pos;
        if(n > cap - *got) n = cap - *got;
        if(h->left > 0 && n > h->left) n = (int)h->left;
        memcpy(buf + *got, h->in + h->in_pos, (size_t)n);
        h->in_pos += n;
        *got += n;
        if(h->left > 0) h->left -= n;
    }
    return LZ_HTTP_OK;
}

void lz_http_close(lz_http_t *h)
{
    if(h->net) lz_net_close(h->net);
    h->net = NULL;
}
