/** The software update on the desktop: two slots and otadata in memory, see ota_sim.h. */
#include "ota_sim.h"
#include "services/appstore_port.h"
#include "services/mc_crypto.h"
#include "services/ota.h"
#include "services/ota_port.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

sim_flash_t sim_fw;

/* one thing the flash does. 0 = no power, 1 = it goes in the middle of this, 2 = all of it */
static int step(void)
{
    if(sim_fw.dead) return 0;
    if(++sim_fw.step != sim_fw.die_at) return 2;
    sim_fw.dead = true;
    return 1;
}

static int other(void) { return !sim_fw.running; }

static uint8_t *at_slot(int slot)
{
    if(!sim_fw.slot[slot]) {
        sim_fw.slot[slot] = malloc(SIM_SLOT);
        if(sim_fw.slot[slot]) memset(sim_fw.slot[slot], 0xFF, SIM_SLOT);
    }
    return sim_fw.slot[slot];
}

void sim_fw_reset(void)
{
    free(sim_fw.slot[0]);
    free(sim_fw.slot[1]);
    memset(&sim_fw, 0, sizeof sim_fw);
    sim_fw.data[0].seq = 1;
    sim_fw.data[0].ok = true;
}

uint32_t lz_fw_slot_size(void) { return SIM_SLOT; }

bool lz_fw_slot_erase(uint32_t at)
{
    uint8_t *p = at_slot(other());
    if(!p || at % LZ_FW_SECTOR || at >= SIM_SLOT || sim_fw.full) return false;
    int s = step();
    if(s) memset(p + at, 0xFF, s == 1 ? LZ_FW_SECTOR / 2 : LZ_FW_SECTOR);
    return s == 2;
}

bool lz_fw_slot_write(uint32_t at, const uint8_t *p, int n)
{
    uint8_t *to = at_slot(other());
    if(!to || at + (uint32_t)n > SIM_SLOT) return false;
    for(int i = 0; i < n; i += 1024) {
        int k = n - i < 1024 ? n - i : 1024, s = step();
        if(s == 1) k /= 3;
        if(s) for(int b = 0; b < k; b++) to[at + (uint32_t)(i + b)] &= p[i + b];      /* flash only clears bits */
        if(s != 2) return false;
    }
    return true;
}

bool lz_fw_slot_read(uint32_t at, uint8_t *p, int n)
{
    uint8_t *from = at_slot(other());
    if(!from || sim_fw.dead || at + (uint32_t)n > SIM_SLOT) return false;
    memcpy(p, from + at, (size_t)n);
    return true;
}

/* the last 32 bytes are the SHA-256 of all before it: what the bootloader looks at */
bool sim_fw_image_ok(int slot)
{
    uint8_t sum[32];
    int n = sim_fw.size[slot];
    if(!n) return slot == 0;                    /* the one that came over USB */
    if(!sim_fw.slot[slot] || !lz_fw_image_ok(sim_fw.slot[slot], n)) return false;
    lz_sha256(sim_fw.slot[slot], (size_t)n - 32, sum);
    return memcmp(sum, sim_fw.slot[slot] + n - 32, 32) == 0;
}

static int newest_data(void)
{
    int best = -1;
    for(int i = 0; i < 2; i++) {
        if(!sim_fw.data[i].ok || sim_fw.data[i].state == SIM_ABORTED || sim_fw.data[i].state == SIM_INVALID) continue;
        if(best < 0 || sim_fw.data[i].seq > sim_fw.data[best].seq) best = i;
    }
    return best;
}

/* esp_rewrite_ota_data(): the sector that is not in use is erased and written */
bool lz_fw_slot_switch(void)
{
    if(!sim_fw_image_ok(other())) return false;
    int now = newest_data(), to = now < 0 ? 0 : !now;
    uint32_t seq = now < 0 ? 1 : sim_fw.data[now].seq + 1;
    while((int)((seq - 1) % 2) != other()) seq++;
    int s = step();
    if(s) sim_fw.data[to].ok = false;
    if(s == 2) s = step();
    if(s == 2) {
        sim_fw.data[to].seq = seq;
        sim_fw.data[to].state = SIM_NEW;
        sim_fw.data[to].ok = true;
    }
    return s == 2;
}

int sim_fw_boot(void)
{
    sim_fw.dead = false;
    sim_fw.step = sim_fw.die_at = 0;
    for(int i = 0; i < 2; i++) if(sim_fw.data[i].ok && sim_fw.data[i].state == SIM_PENDING) sim_fw.data[i].state = SIM_ABORTED;
    int d = newest_data(), slot = d < 0 ? 0 : (int)((sim_fw.data[d].seq - 1) % 2);
    if(d >= 0 && sim_fw.data[d].state == SIM_NEW) sim_fw.data[d].state = SIM_PENDING;
    if(!sim_fw_image_ok(slot)) slot = !slot;
    if(!sim_fw_image_ok(slot)) return -1;       /* bricked */
    sim_fw.running = slot;
    sim_fw.boot_state = LZ_FW_BOOT_NORMAL;
    for(int i = 0; i < 2; i++) {
        if(!sim_fw.data[i].ok) continue;
        bool mine = (int)((sim_fw.data[i].seq - 1) % 2) == slot;
        int st = sim_fw.data[i].state;
        if(mine && st == SIM_PENDING) { sim_fw.boot_state = LZ_FW_BOOT_PENDING; break; }
        if(!mine && (st == SIM_ABORTED || st == SIM_INVALID || st == SIM_PENDING)) sim_fw.boot_state = LZ_FW_BOOT_FELL_BACK;
    }
    return slot;
}

int lz_fw_boot_state(void) { return sim_fw.boot_state; }

static void mark(int state)
{
    for(int i = 0; i < 2; i++) if(sim_fw.data[i].ok && sim_fw.data[i].state == SIM_PENDING) sim_fw.data[i].state = state;
}
bool lz_fw_boot_keep(void) { mark(SIM_VALID); sim_fw.boot_state = LZ_FW_BOOT_NORMAL; return true; }
void lz_fw_boot_give_up(void) { mark(SIM_INVALID); lz_fw_restart(); }
void lz_fw_restart(void) { sim_fw.restarts++; }

void lz_fw_note_save(const char *version) { if(!sim_fw.dead) snprintf(sim_fw.note, sizeof sim_fw.note, "%s", version); }
bool lz_fw_note_load(char *out, int cap) { snprintf(out, (size_t)cap, "%s", sim_fw.note); return out[0] != 0; }
