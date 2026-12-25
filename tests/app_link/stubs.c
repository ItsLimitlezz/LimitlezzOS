/* What the services call in the rest of the firmware and what does not matter here */
#include <stdint.h>

#define NOTHING(name) long name(void) { return 0; }
NOTHING(lz_card_ui_locked)
NOTHING(lz_clock_flash_load)
NOTHING(lz_clock_flash_save)
void *lz_clock_kept(void) { static uint64_t kept[8]; return kept; }
NOTHING(lz_clock_rtc)
NOTHING(lz_clock_rtc_ms)
NOTHING(lz_mirror_ui_invalidate)
NOTHING(lz_mirror_ui_key)
NOTHING(lz_mirror_ui_perf)
NOTHING(lz_mirror_ui_state)
NOTHING(lz_mirror_ui_texts)
