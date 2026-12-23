/**
 * Ed25519 signature check (RFC 8032), for the App Store catalog.
 * Works on public data only, so it does not try to run in constant time.
 */
#ifndef LZ_ED25519_H
#define LZ_ED25519_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool lz_ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t len, const uint8_t pub[32]);

#ifdef __cplusplus
}
#endif

#endif
