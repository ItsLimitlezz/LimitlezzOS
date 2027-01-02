/**
 * App Store: the signed list of apps and one background job at a time (load the
 * list, or install one app). Everything here is called on the UI task; the job
 * runs on its own task and is picked up by lz_as_poll().
 *
 * How it works and how to publish: docs/tdeck-network-app-catalog.md
 */
#ifndef LZ_APPSTORE_H
#define LZ_APPSTORE_H

#include "mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_AS_MAX_APPS    64
#define LZ_AS_MAX_CATALOG (96 * 1024)
#define LZ_AS_MAX_KEYS    4

typedef struct {
    char     id[24], name[32], version[16], author[28], summary[72], about[241], icon[20], entry[48], api[12];
    int      hue;
    uint16_t permissions;
    bool     too_new;               /* needs a newer LimitlezzOS */
    char     url[160];              /* as listed: usually relative to the catalog */
    uint8_t  sha256[32];
    uint32_t bytes, unpacked;       /* package, and its files on the card */
    int      files;
} lz_as_app_t;

typedef struct {
    lz_app_origin_t from;           /* the source it was loaded for, and who signed it */
    uint8_t     keys[LZ_AS_MAX_KEYS][16];   /* all keys this source trusts */
    int         key_n;
    uint32_t    serial;             /* only ever grows */
    int         n;
    lz_as_app_t apps[];
} lz_as_catalog_t;

typedef enum { LZ_AS_IDLE = 0, LZ_AS_LIST, LZ_AS_DOWNLOAD, LZ_AS_VERIFY, LZ_AS_UNPACK, LZ_AS_INSTALL } lz_as_phase_t;

typedef enum {
    LZ_AS_OK = 0,
    LZ_AS_E_CANCELLED,
    LZ_AS_E_NO_SOURCE,      /* no address in this firmware */
    LZ_AS_E_NO_KEY,         /* no (usable) public key */
    LZ_AS_E_NO_WIFI,
    LZ_AS_E_NO_CARD,
    LZ_AS_E_NO_SPACE,
    LZ_AS_E_MEMORY,
    LZ_AS_E_UNREACHABLE,
    LZ_AS_E_UNTRUSTED,      /* TLS certificate */
    LZ_AS_E_SERVER,         /* HTTP error */
    LZ_AS_E_LOST,           /* connection dropped; the next try continues */
    LZ_AS_E_LIST,           /* signed, but unreadable */
    LZ_AS_E_SIGNATURE,
    LZ_AS_E_OLD_LIST,       /* older than the one we have */
    LZ_AS_E_DAMAGED,        /* size or SHA-256 differs */
    LZ_AS_E_PACKAGE,        /* contents not allowed, or not the app it claims to be */
    LZ_AS_E_CARD,           /* the card would not write or read */
    LZ_AS_E_TOO_MANY,
    LZ_AS_E_OPEN,           /* an app is running */
    LZ_AS_E_TOO_NEW,
    LZ_AS_E_OTHER_APP,      /* the app of that name here is somebody else's */
    LZ_AS_E_OTHER_DATA,     /* it is gone, but its data is still here */
    LZ_AS_E_UPDATE,         /* the software update uses the connection */
    LZ_AS_E_COUNT
} lz_as_err_t;

/* `source` is always the one chosen in Settings. A list from another one is dropped
 * at once, also when it is still being loaded: it is neither shown nor installed from. */
void lz_as_select(int source);

/* The official store has no address yet, so there is nothing to get. An address of
 * the owner's own (Community) works all the same. */
bool lz_as_coming_soon(int source);

/* The App Store screen was opened: loads the saved list, and a fresh one when
 * Wi-Fi is on and the last one is over an hour old. */
void lz_as_enter(int source);
bool lz_as_refresh(int source);                     /* "Check for new apps" */
bool lz_as_install(int source, const lz_as_app_t *app);     /* Get, Update or Try again */
void lz_as_cancel(void);
bool lz_as_busy(void);                              /* a job runs, or an app: both may be at a file */
void lz_as_card_stop(void);                         /* cancels as well, but it shows as a card problem */

/* Call while lz_as_phase() is not idle. True = something other than the
 * percentage changed: rebuild the screen. */
bool lz_as_poll(void);

const lz_as_catalog_t *lz_as_catalog(void);         /* NULL = none; valid until the next poll or enter */
const lz_as_app_t *lz_as_find(const char *id);
/* The list's app of this name is from the same people as the one on the device.
 * If not, it can't be installed over it. */
bool lz_as_same_publisher(const lz_local_app_t *have);
lz_as_phase_t lz_as_phase(void);
bool lz_as_installing(const char *id);              /* NULL = any app */
int  lz_as_percent(void);                           /* of the download, or of the unpacking */
bool lz_as_cancelling(void);

lz_as_err_t lz_as_list_error(void);
lz_as_err_t lz_as_app_error(const char *id);        /* how the last try for this app ended */
const char *lz_as_error_title(lz_as_err_t e);
const char *lz_as_error_text(lz_as_err_t e);

/* Apps and installs exclude each other: internal RAM is too small for both, and an
 * app must not be swapped while it runs. Whatever starts an app calls this first;
 * false = something is being installed, don't start it. UI task. */
bool lz_as_app_opened(void);
void lz_as_app_closed(void);

int  lz_as_version_cmp(const char *a, const char *b);
int  lz_as_diag(char *buf, int n);                  /* for the serial console */

#ifdef LZ_TARGET_SIM
/* screenshots and focus tests: an unsigned list and a frozen state, no network */
void lz_as_sim_list(const char *json);
void lz_as_sim_state(lz_as_phase_t phase, const char *id, int percent, lz_as_err_t err);
#endif

#ifdef __cplusplus
}
#endif

#endif
