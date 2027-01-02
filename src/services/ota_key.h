/**
 * Where updates of LimitlezzOS come from and whose signature counts. The key is filled in by
 *     python scripts/ota.py configure
 * Only PUBLIC keys belong here. The private key stays with the owner, and it is not
 * the App Store's. See docs/tdeck-ota-manifest.md.
 *
 * While the key is all zeros the device asks nobody and installs nothing.
 */
#ifndef LZ_OTA_KEY_H
#define LZ_OTA_KEY_H

/* The newest signed manifest: a file on the main branch. "releases/latest" would skip
 * pre-releases, and all releases so far are pre-releases. */
#ifndef LZ_OTA_URL
#define LZ_OTA_URL  "https://raw.githubusercontent.com/ItsLimitlezz/LimitlezzOS/main/ota/tdeck.lzfw"
#endif
/* 64 hex digits; to change keys, ship "new old" for a while: any of them counts */
#ifndef LZ_OTA_KEYS
#define LZ_OTA_KEYS "0000000000000000000000000000000000000000000000000000000000000000"
#endif

#endif
