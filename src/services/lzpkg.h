/**
 * Unpacks an app package (.lzapp): a plain, uncompressed ustar file with
 * regular files only. One 512-byte block in, one SD sector out.
 */
#ifndef LZ_PKG_H
#define LZ_PKG_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* scripts/appstore.py keeps to the same limits */
#define LZPKG_MAX_BYTES (2u * 1024 * 1024)
#define LZPKG_MAX_FILES 64
#define LZPKG_MAX_DIRS  16
#define LZPKG_MAX_DEPTH 3       /* folders above a file */
#define LZPKG_MAX_PATH  80

enum { LZPKG_OK = 0, LZPKG_REFUSED, LZPKG_READ, LZPKG_WRITE, LZPKG_CANCELLED };

/* Unpacks `package` into the existing empty folder `dest`. Never writes outside
 * it, nor more than `max_bytes`. `buf` holds 512 bytes; `why` gets the reason. */
int lzpkg_unpack(const char *package, const char *dest, uint32_t max_bytes, uint8_t *buf,
                 const volatile bool *cancel, volatile uint32_t *progress, char *why, int why_cap);

/* a path inside a package, as strict as the unpacker */
bool lzpkg_path_ok(const char *path);

#ifdef __cplusplus
}
#endif

#endif
