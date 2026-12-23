/* SD card and display manners on the shared SPI bus (T-Deck only) */
#pragma once
#include <stdint.h>
#include <stdbool.h>

/* main_tdeck.cpp: finish any display DMA and free the bus (UI task only) */
extern "C" void lz_disp_release(void);

/* SD.begin() with our own write path; tries again for a card that is still
 * powering up */
bool lz_sd_start(int cs);
/* once per loop(): bench runs. dir = folder for the bench file, NULL = no card */
void lz_sd_poll(const char *dir);
/* console: sd | sd bench [runs|crc|fail] | sd reset */
void lz_sd_command(const char *args);
