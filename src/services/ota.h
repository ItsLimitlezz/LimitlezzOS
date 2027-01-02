/**
 * Software update over Wi-Fi: look for a newer LimitlezzOS, download it into the program
 * slot that is not running, check it, and start from it. Nothing happens by itself: the
 * owner asks for it on the Software update page.
 *
 * Called on the UI task. The work runs on the App Store's background task, one job at a
 * time, and is picked up by lz_fw_poll(). How it all fits together, and how to publish an
 * update: docs/tdeck-ota-manifest.md
 */
#ifndef LZ_OTA_H
#define LZ_OTA_H

#include "mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_FW_MAX_JSON 2048
#define LZ_FW_MAX_FILE (128 + 1 + 6 + LZ_FW_MAX_JSON)      /* signature, newline, "LZFW1\n", manifest */

typedef enum { LZ_FW_IDLE = 0, LZ_FW_CHECK, LZ_FW_DOWNLOAD, LZ_FW_VERIFY, LZ_FW_RESTART } lz_fw_phase_t;

typedef enum {
    LZ_FW_OK = 0,
    LZ_FW_E_CANCELLED,
    LZ_FW_E_NO_KEY,             /* no usable public key in this firmware */
    LZ_FW_E_NO_WIFI,
    LZ_FW_E_BATTERY,
    LZ_FW_E_BUSY,               /* an app or the App Store */
    LZ_FW_E_PENDING,            /* this version has not proven itself yet */
    LZ_FW_E_MEMORY,
    LZ_FW_E_UNREACHABLE,
    LZ_FW_E_UNTRUSTED,          /* TLS certificate */
    LZ_FW_E_SERVER,             /* HTTP error */
    LZ_FW_E_NONE,               /* 404: no manifest has been published */
    LZ_FW_E_LOST,
    LZ_FW_E_SIGNATURE,
    LZ_FW_E_MANIFEST,           /* signed, but unreadable, or of an unknown kind */
    LZ_FW_E_BOARD,
    LZ_FW_E_STEP,               /* needs a version in between first */
    LZ_FW_E_SIZE,               /* larger than the slot */
    LZ_FW_E_DAMAGED,            /* size or SHA-256 differs */
    LZ_FW_E_IMAGE,              /* not a program for this chip */
    LZ_FW_E_FLASH,
    LZ_FW_E_COUNT
} lz_fw_err_t;

bool lz_fw_set_up(void);                    /* there is a key */
void lz_fw_enter(void);                     /* the page was opened: forgets what is long past */
bool lz_fw_check(void);                     /* false = not started, lz_fw_error() says why */
bool lz_fw_install(void);                   /* what the last check found */
void lz_fw_cancel(void);                    /* works until the slots are switched */
bool lz_fw_poll(void);                      /* true = more than the percentage changed */
void lz_fw_watch_power(void);               /* about once a second while an install may start: see lz_fw_power_low() */

lz_fw_phase_t lz_fw_phase(void);            /* RESTART stays until the restart */
int  lz_fw_percent(void);
bool lz_fw_cancelling(void);
const lz_ota_manifest_t *lz_fw_update(void);        /* the newer one found; NULL = none */
bool lz_fw_newest(void);                    /* the last check found nothing newer */
lz_fw_err_t lz_fw_error(void);              /* how the last check or install ended */
const char *lz_fw_error_title(lz_fw_err_t e);
const char *lz_fw_error_text(lz_fw_err_t e);

bool lz_fw_running(void);                   /* a job runs: no app and no App Store meanwhile */
bool lz_fw_pending(void);                   /* the new version is on trial: no app either, it could crash it */

const char *lz_fw_this(void);               /* "Beta 0.7" */
const char *lz_fw_build(void);              /* which device and variant: scripts/ota.py looks for it in firmware.bin */
void lz_fw_name(const lz_ota_manifest_t *m, char *out, int cap);    /* "Beta 0.8" */

/* From the main loop. `ready` = everything has started; `frames` = screens drawn so far. */
void lz_fw_boot_tick(uint32_t now_ms, bool ready, uint32_t frames);
/* Once each: the update worked, it was taken back, or a job ended while another screen was open. */
bool lz_fw_news(const char **title, const char **text);

/* ---- parts, for the tests ---- */
bool lz_fw_version_ok(const char *v);       /* 1 to 3 numbers with dots */
bool lz_fw_image_ok(const uint8_t *p, int n);       /* the start of an ESP32-S3 application */
bool lz_fw_power_low(const int8_t *pct, const bool *usb, int n);
lz_fw_err_t lz_fw_open(const char *file, int len, const char *keys, lz_ota_manifest_t *out);

#ifdef LZ_TARGET_SIM
void lz_fw_sim_state(lz_fw_phase_t phase, int percent, lz_fw_err_t err, bool newest, const char *json);
void lz_fw_sim_reset(void);                 /* as after a restart */
#endif

#ifdef __cplusplus
}
#endif

#endif
