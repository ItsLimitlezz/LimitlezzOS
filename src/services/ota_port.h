/**
 * What the software update needs from the device: the program slot that is not running, and
 * the note that survives a restart. src/ota_port_tdeck.cpp has the real ones,
 * sim/ota_port_sim.c a flash that can lose power at any step.
 */
#ifndef LZ_OTA_PORT_H
#define LZ_OTA_PORT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_FW_SECTOR 4096

/* ---- on the background task. `at` counts from the start of the other slot, never of the running one. ---- */
uint32_t lz_fw_slot_size(void);                             /* 0 = there is no other slot */
bool lz_fw_slot_erase(uint32_t at);                         /* one sector */
bool lz_fw_slot_write(uint32_t at, const uint8_t *p, int n);    /* in pieces, with room for others in between */
bool lz_fw_slot_read(uint32_t at, uint8_t *p, int n);
bool lz_fw_slot_switch(void);                               /* checks the image once more; the next start is from it */

/* ---- UI task, but the note is written on the background task ---- */
enum {
    LZ_FW_BOOT_NORMAL,          /* also after a USB flash */
    LZ_FW_BOOT_PENDING,         /* first start of an update: a restart now brings the old one back */
    LZ_FW_BOOT_FELL_BACK,       /* the other slot was tried and given up */
};
int  lz_fw_boot_state(void);
bool lz_fw_boot_keep(void);                                 /* PENDING is over, the new one stays */
void lz_fw_boot_give_up(void);                              /* restarts into the old one */
void lz_fw_restart(void);

void lz_fw_note_save(const char *version);                  /* "" = none */
bool lz_fw_note_load(char *out, int cap);

#ifdef __cplusplus
}
#endif

#endif
