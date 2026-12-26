/**
 * The software update on the T-Deck: the other program slot, and the first start after an
 * update.
 *
 * While flash is erased or written, neither core can run or read anything that is kept in
 * flash or PSRAM: erasing one sector (4 KB) takes about 45 ms, writing one page (256
 * bytes) under 1 ms. So the pieces are that small and everybody else gets a turn in
 * between. Interrupt handlers that are not in internal RAM wait until it is over (ESP-IDF
 * masks them), and the radio chip keeps a received packet until it is asked for it.
 */
#ifdef LZ_TARGET_TDECK

#include <Arduino.h>
#include <Preferences.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_timer.h>
#include "ota_guard.h"
#include "services/mesh.h"
#include "services/ota_port.h"

#define PAGE 256

/* Boards whose new version hangs before the loop watchdog is on, or never gets healthy */
#define FIRST_LOOP_US  (60 * 1000000LL)
#define TRIAL_US       (11 * 60 * 1000000LL)      /* lz_fw_boot_tick() gives up after 10 minutes */

static const esp_partition_t *other(void)
{
    static const esp_partition_t *p;
    if(!p) {
        p = esp_ota_get_next_update_partition(NULL);
        if(p == esp_ota_get_running_partition()) p = NULL;      /* a table with one slot */
    }
    return p;
}

uint32_t lz_fw_slot_size(void) { return other() ? other()->size : 0; }

bool lz_fw_slot_erase(uint32_t at)
{
    bool ok = other() && esp_partition_erase_range(other(), at, LZ_FW_SECTOR) == ESP_OK;
    vTaskDelay(pdMS_TO_TICKS(20));
    return ok;
}

bool lz_fw_slot_write(uint32_t at, const uint8_t *p, int n)
{
    uint8_t page[PAGE];         /* internal RAM: PSRAM is out of reach meanwhile */
    for(int i = 0; i < n; i += PAGE) {
        int k = n - i < PAGE ? n - i : PAGE;
        memcpy(page, p + i, (size_t)k);
        if(!other() || esp_partition_write(other(), at + (uint32_t)i, page, (size_t)k) != ESP_OK) return false;
        if((i / PAGE) % 4 == 3) vTaskDelay(1);
    }
    return true;
}

bool lz_fw_slot_read(uint32_t at, uint8_t *p, int n)
{
    return other() && esp_partition_read(other(), at, p, (size_t)n) == ESP_OK;
}

bool lz_fw_slot_switch(void) { return other() && esp_ota_set_boot_partition(other()) == ESP_OK; }

/* ===== the first start ===== */

static bool g_pending;
static volatile bool g_looped;
static esp_timer_handle_t g_guard;

static void guard(void *)
{
    int64_t t = esp_timer_get_time();
    if((!g_looped && t > FIRST_LOOP_US) || t > TRIAL_US) esp_system_abort("update: the new version does not get going");
}

/* The Arduino core asks this before setup(), and would keep every new version at once if it
 * were false. From here on any restart makes the bootloader go back to the old version. */
extern "C" bool verifyRollbackLater(void)
{
    esp_ota_img_states_t state;
    g_pending = esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
                state == ESP_OTA_IMG_PENDING_VERIFY;
    if(g_pending) {
        esp_timer_create_args_t a = {};
        a.callback = guard;
        a.name = "update";
        if(esp_timer_create(&a, &g_guard) == ESP_OK) esp_timer_start_periodic(g_guard, 5000000);
    }
#if LZ_OTA_TEST_BAD == 2
    if(g_pending) for(;;) delay(100);
#endif
    return true;
}

void lz_fw_looped(void)
{
    g_looped = true;
#if LZ_OTA_TEST_BAD == 1
    if(g_pending && millis() > 10000) abort();
#endif
}

int lz_fw_boot_state(void)
{
    if(g_pending) return LZ_FW_BOOT_PENDING;
    static int state = -1;
    if(state < 0) {
        esp_ota_img_states_t s;
        state = other() && esp_ota_get_state_partition(other(), &s) == ESP_OK &&
                (s == ESP_OTA_IMG_ABORTED || s == ESP_OTA_IMG_INVALID || s == ESP_OTA_IMG_PENDING_VERIFY)
                ? LZ_FW_BOOT_FELL_BACK : LZ_FW_BOOT_NORMAL;
    }
    return state;
}

bool lz_fw_boot_keep(void)
{
    if(esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) return false;
    g_pending = false;
    if(g_guard) esp_timer_stop(g_guard);
    return true;
}

void lz_fw_boot_give_up(void)
{
    lz_svc_flush();
    esp_ota_mark_app_invalid_rollback_and_reboot();
    esp_restart();              /* it only returns when it failed; the bootloader does the same */
}

void lz_fw_restart(void)
{
    lz_svc_flush();
    delay(50);
    ESP.restart();
}

/* ===== the note ===== */

void lz_fw_note_save(const char *version)
{
    Preferences p;
    if(!p.begin("lzboot", false)) return;
    if(version[0]) p.putString("fw_to", version);
    else p.remove("fw_to");
    p.end();
}

bool lz_fw_note_load(char *out, int cap)
{
    out[0] = 0;
    Preferences p;
    if(!p.begin("lzboot", true)) return false;
    if(p.isKey("fw_to")) p.getString("fw_to", out, (size_t)cap);
    p.end();
    return out[0] != 0;
}

#endif
