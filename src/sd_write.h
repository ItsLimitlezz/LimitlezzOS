/**
 * Writing one sector to an SD card over SPI, checked at every step. No hardware
 * in here: the T-Deck driver (sd_bus.cpp) and the selftest's fake card supply it.
 *
 * Why not the Arduino library's own writer: the card answers every block with
 * xxx0sss1, so 0x05 accepted, 0x0B transmission error, 0x0D write error. The
 * library looks for 0x0A and 0x0C, which cannot occur, so a refused single
 * sector counted as saved.
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>

/* 1 = let go of the bus while the card programs. Allowed by the specification,
 * not proven on our cards yet: keep it off. */
#ifndef LZ_SD_RELEASE_WHILE_BUSY
#define LZ_SD_RELEASE_WHILE_BUSY 0
#endif

#define LZ_SD_RESENDS   3        /* after a transmission error */
#define LZ_SD_BUSY_MS   600      /* the specification allows 250, 500 for SDXC */
#define LZ_SD_SECTOR    512

typedef struct {
    void     (*bus)(bool take);
    void     (*select)(bool on);
    uint8_t  (*xfer)(uint8_t out);
    void     (*send)(const uint8_t *p, int n);
    uint8_t  (*cmd)(uint8_t cmd, uint32_t arg, uint8_t *extra);   /* card selected; 0 = ok */
    uint16_t (*crc)(const uint8_t *p, int n);
    uint32_t (*ms)(void);
} lz_sd_io_t;

typedef struct { uint32_t resent, refused, no_answer, timeouts; } lz_sd_wstat_t;

/* A busy card holds the line at 0. One byte that is not 0 proves little: right
 * after select the line can still float high, and the byte in which the card
 * finishes is a mix. Four clean 0xFF in a row mean ready. */
static bool lz_sd_ready(const lz_sd_io_t *io, uint32_t limit_ms)
{
    uint32_t t0 = io->ms();
    int clean = 0;
    for(;;) {
        clean = io->xfer(0xFF) == 0xFF ? clean + 1 : 0;
        if(clean == 4) return true;
        if(!clean && io->ms() - t0 > limit_ms) return false;
    }
}

static void lz_sd_let_go(const lz_sd_io_t *io)
{
    io->select(false);
    io->xfer(0xFF);              /* the card frees the data line on the next clocks */
    io->bus(false);
}

static bool lz_sd_programmed(const lz_sd_io_t *io)
{
#if LZ_SD_RELEASE_WHILE_BUSY
    uint32_t t0 = io->ms();
    while(!lz_sd_ready(io, 0)) {
        if(io->ms() - t0 > LZ_SD_BUSY_MS) return false;
        lz_sd_let_go(io);        /* a waiting radio task runs here */
        io->bus(true);
        io->select(true);
        io->xfer(0xFF);
    }
    return true;
#else
    return lz_sd_ready(io, LZ_SD_BUSY_MS);
#endif
}

/* true only if the card took the data, programmed it and reports no error */
static bool lz_sd_write_sector(const lz_sd_io_t *io, uint32_t addr, const uint8_t *buf, lz_sd_wstat_t *st)
{
    for(int tries = 0; tries <= LZ_SD_RESENDS; tries++) {
        io->bus(true);
        io->select(true);
        if(!lz_sd_ready(io, LZ_SD_BUSY_MS)) { st->timeouts++; lz_sd_let_go(io); return false; }
        if(io->cmd(24, addr, 0) != 0)       { st->refused++;  lz_sd_let_go(io); return false; }

        uint16_t crc = io->crc(buf, LZ_SD_SECTOR);
        io->xfer(0xFF);
        io->xfer(0xFE);                      /* start of block */
        io->send(buf, LZ_SD_SECTOR);
        io->xfer((uint8_t)(crc >> 8));
        io->xfer((uint8_t)crc);

        uint8_t answer = 0;
        for(int i = 0; i < 8 && !answer; i++) {
            uint8_t b = io->xfer(0xFF);
            if((b & 0x11) == 0x01) answer = b & 0x1F;
        }
        bool ready = lz_sd_programmed(io);
        uint8_t err = 0, more = 0;
        if(answer == 0x05 && ready) {        /* accepted; did programming work? */
            io->select(false);
            io->xfer(0xFF);
            io->select(true);
            ready = lz_sd_ready(io, LZ_SD_BUSY_MS);
            if(ready) err = io->cmd(13, 0, &more);
        }
        lz_sd_let_go(io);

        if(!ready)          { st->timeouts++;  return false; }
        if(answer == 0x0B)  { st->resent++;    continue; }
        if(answer == 0)     { st->no_answer++; return false; }
        if(answer != 0x05 || err || more) { st->refused++; return false; }
        return true;
    }
    return false;
}
