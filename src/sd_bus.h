/* SD card and display manners on the shared SPI bus (T-Deck only) */
#pragma once
#include <stdint.h>
#include <stdbool.h>

/* backend_sx1262.cpp: the radio task needs the bus every few tens of ms */
extern "C" volatile bool lz_radio_shares_bus;
/* main_tdeck.cpp: finish any display DMA and free the bus (UI task only) */
extern "C" void lz_disp_release(void);
/* SD.begin() on the shared bus, with bus holds for reading kept short when needed */
bool lz_sd_begin(int cs, uint32_t hz);
