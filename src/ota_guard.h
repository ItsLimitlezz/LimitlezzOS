/** The first start after an update, see ota_port_tdeck.cpp. */
#pragma once

/* A deliberately bad version for the device test in docs/tdeck-ota-device-test.md:
 * 1 = crashes 10 s after the start, 2 = hangs before setup(). Only while on trial. */
#ifndef LZ_OTA_TEST_BAD
#define LZ_OTA_TEST_BAD 0
#endif

void lz_fw_looped(void);        /* from loop(), every pass */
