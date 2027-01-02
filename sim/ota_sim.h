/** The simulator's two program slots, for ota_test.c. */
#ifndef LZ_OTA_SIM_H
#define LZ_OTA_SIM_H

#include <stdbool.h>
#include <stdint.h>

#define SIM_SLOT 0x500000u

/* the states ESP-IDF keeps for a slot */
enum { SIM_UNDEFINED, SIM_NEW, SIM_PENDING, SIM_VALID, SIM_ABORTED, SIM_INVALID };

typedef struct {
    uint8_t *slot[2];
    int      size[2];               /* of the image that belongs there: what the bootloader's check covers */
    struct { uint32_t seq; int state; bool ok; } data[2];       /* the two sectors of otadata */
    int      running, boot_state;
    char     note[24];
    long     step, die_at;          /* the power goes at this step; 0 = never */
    bool     dead;
    bool     full;                  /* the flash refuses to be written */
    int      restarts;
} sim_flash_t;
extern sim_flash_t sim_fw;

void sim_fw_reset(void);            /* running from slot 0, as after a USB flash */
int  sim_fw_boot(void);             /* what the bootloader of ESP-IDF does; the slot that now runs */
bool sim_fw_image_ok(int slot);     /* it would start */

#endif
