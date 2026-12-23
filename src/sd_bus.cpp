/**
 * Keeps the SD card from hogging the shared SPI bus while the radio hops
 * between two networks (radio_hop.h).
 *
 * The Arduino SD library holds the bus for a whole FatFs request, including the
 * time the card is busy programming (milliseconds, at worst hundreds of them).
 * While lz_radio_shares_bus is set, requests are cut into short pieces and the
 * bus is free while the card is busy. Otherwise they pass through unchanged.
 */
#ifdef LZ_TARGET_TDECK

#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
extern "C" {
#include "ff.h"
#include "diskio.h"
#include "diskio_impl.h"
}
#include "sd_bus.h"

/* the SD library's own driver (sd_diskio.cpp); it has no header for these */
DSTATUS ff_sd_initialize(uint8_t pdrv);
DSTATUS ff_sd_status(uint8_t pdrv);
DRESULT ff_sd_read(uint8_t pdrv, uint8_t *buffer, DWORD sector, UINT count);
DRESULT ff_sd_write(uint8_t pdrv, const uint8_t *buffer, DWORD sector, UINT count);
DRESULT ff_sd_ioctl(uint8_t pdrv, uint8_t cmd, void *buff);
bool sdSelectCard(uint8_t pdrv);
void sdDeselectCard(uint8_t pdrv);
char sdCommand(uint8_t pdrv, char cmd, unsigned int arg, unsigned int *resp);
char sdWriteBytes(uint8_t pdrv, const char *buffer, char token);
char sdTransaction(uint8_t pdrv, char cmd, unsigned int arg, unsigned int *resp);

#define CMD_SEND_STATUS   13
#define CMD_WRITE_SINGLE  24
#define CHUNK_SECTORS     8        /* 4 KB, about 9 ms at 4 MHz */
#define BUSY_TIMEOUT_MS   500      /* same as the library */

static uint32_t     g_hz;
static int          g_cs;
static bool         g_sdhc;
static TaskHandle_t g_ui_task;     /* the only task that draws */

static void bus_take(void) { SPI.beginTransaction(SPISettings(g_hz, MSBFIRST, SPI_MODE0)); }
static void bus_give(void) { SPI.endTransaction(); }

/* the display may still hold the bus for its last transfer: waiting for it here
 * would be waiting for ourselves */
static void display_off_bus(void)
{
    if(xTaskGetCurrentTaskHandle() == g_ui_task) lz_disp_release();
}

/* the library's sdWriteSector(), but the bus is free while the card programs */
static DRESULT write_one(uint8_t pdrv, const uint8_t *buf, DWORD sector)
{
    for(int tries = 0; tries < 3; tries++) {
        char token = 0;
        bus_take();
        bool ok = sdSelectCard(pdrv) &&
                  !sdCommand(pdrv, CMD_WRITE_SINGLE, g_sdhc ? sector : sector << 9, NULL);
        if(ok) token = sdWriteBytes(pdrv, (const char *)buf, 0xFE);
        sdDeselectCard(pdrv);
        SPI.transfer(0xFF);                    /* clock the card off the data line */
        bus_give();
        if(!ok || token == 0x0C) return RES_ERROR;

        uint32_t t0 = millis();
        for(;;) {
            bus_take();
            digitalWrite(g_cs, LOW);
            bool busy = SPI.transfer(0xFF) == 0x00;
            digitalWrite(g_cs, HIGH);
            SPI.transfer(0xFF);
            bus_give();                        /* a waiting radio task runs here */
            if(!busy || millis() - t0 > BUSY_TIMEOUT_MS) break;
            delayMicroseconds(50);
        }
        if(token == 0x0A) continue;            /* data CRC error: again */

        unsigned int resp = 0;
        bus_take();
        char st = sdTransaction(pdrv, CMD_SEND_STATUS, 0, &resp);
        bus_give();
        return st || resp ? RES_ERROR : RES_OK;
    }
    return RES_ERROR;
}

static DRESULT bus_read(unsigned char pdrv, unsigned char *buf, uint32_t sector, unsigned count)
{
    display_off_bus();
    while(lz_radio_shares_bus && count > CHUNK_SECTORS) {
        DRESULT r = ff_sd_read(pdrv, buf, sector, CHUNK_SECTORS);
        if(r != RES_OK) return r;
        buf += CHUNK_SECTORS * 512; sector += CHUNK_SECTORS; count -= CHUNK_SECTORS;
    }
    return ff_sd_read(pdrv, buf, sector, count);
}

static DRESULT bus_write(unsigned char pdrv, const unsigned char *buf, uint32_t sector, unsigned count)
{
    display_off_bus();
    if(lz_radio_shares_bus && count == 1) return write_one(pdrv, buf, sector);
    while(lz_radio_shares_bus && count > CHUNK_SECTORS) {
        DRESULT r = ff_sd_write(pdrv, buf, sector, CHUNK_SECTORS);
        if(r != RES_OK) return r;
        buf += CHUNK_SECTORS * 512; sector += CHUNK_SECTORS; count -= CHUNK_SECTORS;
    }
    return ff_sd_write(pdrv, buf, sector, count);
}

static DSTATUS bus_init(unsigned char pdrv)   { display_off_bus(); return ff_sd_initialize(pdrv); }
static DSTATUS bus_status(unsigned char pdrv) { display_off_bus(); return ff_sd_status(pdrv); }
static DRESULT bus_ioctl(unsigned char pdrv, unsigned char cmd, void *b) { display_off_bus(); return ff_sd_ioctl(pdrv, cmd, b); }

bool lz_sd_begin(int cs, uint32_t hz)
{
    unsigned char pdrv = 0xFF;
    bool have = ff_diskio_get_drive(&pdrv) == ESP_OK;      /* SD.begin() takes the same one */
    if(!SD.begin(cs, SPI, hz)) return false;
    if(have) {
        g_cs = cs; g_hz = hz;
        g_sdhc = SD.cardType() == CARD_SDHC;
        g_ui_task = xTaskGetCurrentTaskHandle();
        static const ff_diskio_impl_t impl = { bus_init, bus_status, bus_read, bus_write, bus_ioctl };
        ff_diskio_register(pdrv, &impl);
    }
    return true;
}

#endif /* LZ_TARGET_TDECK */
