/**
 * Where the App Store is and whose signature counts. Filled in by
 *     python scripts/appstore.py configure --url https://your.site
 * Only PUBLIC keys belong here. The private key stays with the publisher.
 *
 * While the key is empty the App Store refuses every list and every package.
 */
#ifndef LZ_APPSTORE_KEY_H
#define LZ_APPSTORE_KEY_H

/* https address of catalog.lzcat */
#define LZ_APPSTORE_URL  "https://apps.limitlezz.tech/catalog.lzcat"
/* 64 hex digits; to change keys, ship "new old" for a while: any of them counts */
#define LZ_APPSTORE_KEYS "31e6488f4dfe40ed8d8b6a572e496c662071017a876e3f8479a2a65e3bbadf2d"

#endif
