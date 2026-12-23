/* Universal search (liquid UI idea 03): type anywhere on Home to search
 * contacts/nodes, conversations, apps and settings. Pure C, no LVGL objects:
 * the Search screen calls lz_search() on every keystroke and lz_search_open()
 * on Enter. */
#ifndef LZ_SEARCH_H
#define LZ_SEARCH_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_SEARCH_MAX   20      /* results returned at most */
#define LZ_SEARCH_QMAX  24      /* query buffer size, incl. NUL */

typedef enum {
    LZ_SR_NODE,      /* heard node / contact: ival = index into lz_svc_nodes() */
    LZ_SR_THREAD,    /* conversation (name or last message): ival = display index for lz_svc_thread_at() */
    LZ_SR_APP,       /* built-in app: ival = index into LZ_APPS */
    LZ_SR_LOCAL,     /* installed app: ival = index into lz_app_lists()->apps */
    LZ_SR_SETTING    /* settings row or screen: ival = index into the static settings table */
} lz_sr_kind_t;

typedef struct {
    lz_sr_kind_t kind;
    int  ival;
    void *thread;    /* LZ_SR_THREAD: the chat itself; list positions move as messages arrive */
    int  score;          /* higher = better; see lz_search_score() */
    char title[40];      /* "Base-01", "Basecamp-2G", "Battery" */
    char sub[56];        /* "Contact \xC2\xB7 Router \xC2\xB7 +9.5 SNR" ... */
    int  hl_at;          /* byte offset of the match inside title */
    int  hl_len;         /* match length in bytes (strlen of the query) */
} lz_search_result_t;

/* Case-insensitive (ASCII) match score of q inside s:
 *   100  s starts with q
 *    80  a word inside s starts with q (word = after a space, '-', '_', '/', '.', '#' or ':')
 *    50  q appears anywhere else in s
 *     0  no match, or q is empty
 * *at (may be NULL) receives the byte offset of the match used, or -1. */
int lz_search_score(const char *s, const char *q, int *at);

/* Run every provider for q and fill out[] sorted by score (desc), ties by
 * kind order NODE, THREAD, APP, SETTING, then title. Returns the count
 * (0..cap, cap <= LZ_SEARCH_MAX). Empty q returns 0.
 * A thread whose name does not match but whose last_text does is still
 * returned as a message hit: title = last_text, sub = "Message \xC2\xB7 <name>",
 * score = the last_text score - 20, hl_at = offset inside last_text. */
int lz_search(const char *q, lz_search_result_t *out, int cap);

/* Navigate to a result (lz_go / lz_open_convo / settings focus). */
void lz_search_open(const lz_search_result_t *r);

/* Pure-logic self test for the sim's --selftest (no radio or UI state needed).
 * Returns true on success, else false with a message in err. */
bool lz_search_selftest(char *err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif
