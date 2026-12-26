#ifndef LZ_OTA_BOOT_H
#define LZ_OTA_BOOT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LZ_OTA_BOOT_CLEAN = 0,
    LZ_OTA_BOOT_PENDING_VERIFY,
    LZ_OTA_BOOT_MARK_VALID,
    LZ_OTA_BOOT_ROLLBACK
} lz_ota_boot_action_t;

typedef struct {
    bool pending_verify;        /* booted into a newly selected image */
    bool boot_selftest_passed;  /* local startup checks passed */
    bool user_confirmed;        /* the health check below passed (or a user accepted the image) */
    bool critical_fault;        /* device entered a fault before confirmation */
} lz_ota_boot_signals_t;

typedef struct {
    lz_ota_boot_action_t action;
    bool allow_app_launch;
    bool allow_new_update;
    char reason[64];
} lz_ota_boot_decision_t;

const char *lz_ota_boot_action_name(lz_ota_boot_action_t action);
bool lz_ota_boot_decide(const lz_ota_boot_signals_t *signals,
                        lz_ota_boot_decision_t *out);

/* The trial of a new image. It passes when everything has started, the screen was drawn
 * after that, and the main loop has then kept running for LZ_OTA_STEADY_MS. A missing
 * card or radio does not count against it: the old image would not have them either.
 * It fails after LZ_OTA_TRIAL_MS. */
#define LZ_OTA_STEADY_MS  20000u
#define LZ_OTA_STALL_MS    5000u        /* a longer gap starts the time again */
#define LZ_OTA_TRIAL_MS  600000u

typedef struct {
    uint32_t begin_ms, last_ms, steady_ms;
    uint32_t frames;            /* drawn when everything had started */
    bool     ready;
} lz_ota_health_t;

void lz_ota_health_begin(lz_ota_health_t *h, uint32_t now_ms);
void lz_ota_health_tick(lz_ota_health_t *h, uint32_t now_ms, bool ready, uint32_t frames,
                        lz_ota_boot_signals_t *out);        /* sets the two "passed" signals */

bool lz_ota_boot_selftest(char *err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif
