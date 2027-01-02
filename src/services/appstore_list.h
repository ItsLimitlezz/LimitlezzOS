/** Checks and reads the signed app list. */
#ifndef LZ_APPSTORE_LIST_H
#define LZ_APPSTORE_LIST_H

#include "appstore.h"

/* "keys": one or more public keys, 64 hex digits each. The all-zero key is
 * refused: anybody could sign for it. */
bool lz_as_keys_ok(const char *keys);
int  lz_as_next_key(const char **keys, uint8_t key[32]);    /* 1 = got one, 0 = no more, -1 = not a key */
bool lz_as_unhex(const char *s, uint8_t *out, int n);       /* n bytes from 2 n digits */

/* an app from this list may take the place, and the data, of what `have` stands for */
bool lz_as_list_may_replace(const lz_as_catalog_t *c, const lz_app_origin_t *have);

/* `raw` = the whole catalog.lzcat. The caller frees the result. */
lz_as_catalog_t *lz_as_list_open(const char *raw, int len, const char *keys, int source, lz_as_err_t *err);

lz_as_catalog_t *lz_as_list_parse(const char *json, int len);     /* no signature check */

#endif
