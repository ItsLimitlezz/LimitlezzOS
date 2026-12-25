/**
 * The SD card on the bus it shares with the display and the radio.
 *
 * Reads go through the Arduino SD library in pieces of at most 4 KB. Writes are
 * our own (sd_write.h): the library reports sectors the card refused as saved.
 * They go out one sector at a time and the bus is free in between. Errors and
 * bus times are counted (console command `sd`).
 *
 * Only the card from the start is used. Another one put in while running is left
 * alone until a restart, or this card's settings and chats would be written to it.
 *
 * Speed: 20 MHz, and 10 or 4 MHz for cards that cannot keep up. It cannot change
 * with files open: the store asks for a slower one when it cannot read (the card is
 * then started again), and after repeated errors it is remembered for the next start.
 */
#ifdef LZ_TARGET_TDECK

#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include <sd_diskio.h>
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
extern "C" {
#include "ff.h"
#include "diskio.h"
#include "diskio_impl.h"
}
#include "sd_bus.h"
#include "sd_write.h"
#include "sd_speed.h"
#include "loop_watchdog.h"
#include "services/debug_trace.h"
#include "services/mesh.h"

/* the SD library's own driver (sd_diskio.cpp); it has no header for these */
DSTATUS ff_sd_initialize(uint8_t pdrv);
DSTATUS ff_sd_status(uint8_t pdrv);
DRESULT ff_sd_read(uint8_t pdrv, uint8_t *buffer, DWORD sector, UINT count);
DRESULT ff_sd_ioctl(uint8_t pdrv, uint8_t cmd, void *buff);
char sdCommand(uint8_t pdrv, char cmd, unsigned int arg, unsigned int *resp);
bool sdSelectCard(uint8_t pdrv);
void sdDeselectCard(uint8_t pdrv);
bool sdReadBytes(uint8_t pdrv, char *buffer, int length);
extern "C" unsigned short CRC16(const char *data, int length);

#define CHUNK_SECTORS  8           /* 4 KB */
#define ERRORS_TO_SLOW 3           /* failed requests in one session... */
#define RESENT_TO_SLOW 20          /* ...or blocks that only arrived at a later try */

static uint32_t     g_mhz = 4;     /* running speed */

static bool         g_on;          /* a card is mounted */
static int          g_cs;
static uint8_t      g_pdrv;
static bool         g_lost;        /* the card stopped answering: FatFs has to start it again */
static bool         g_known;       /* g_cid is set */
static bool         g_other;       /* the card in there now is not that one */
static uint8_t      g_cid[16];     /* serial number and so on of the card from the start */
static bool         g_stuck;       /* the last write never finished */
static TaskHandle_t g_ui_task;     /* the only task that draws */

/* reads and writes apart: a write includes the card's own programming time */
typedef struct { uint32_t n, sectors, errors, max_hold_us; } dir_stat_t;
static dir_stat_t        g_rd, g_wr;
static uint32_t          g_max_wait_us;            /* waiting for someone else's turn */
static uint32_t          g_errors;                 /* this session, never reset */
static uint32_t          g_resent;                 /* the same, without the bench's own */
static bool              g_ok_after;               /* something worked after the last error */
static lz_sd_wstat_t     g_ws;
static int               g_break_crc;              /* selftest: spoil the next n checksums */
static bool              g_break_armed;            /* ...of a bench data block */

/* the display may still hold the bus for its last transfer: waiting for it here
 * would be waiting for ourselves */
static void display_off_bus(void)
{
    if(xTaskGetCurrentTaskHandle() == g_ui_task) lz_disp_release();
    lz_wdt_feed();                 /* a failing card is slow, not hung */
}

/* ---- what sd_write.h needs ---- */

static uint32_t g_taken_us;

static void note_wait(uint32_t us) { if(us > g_max_wait_us) g_max_wait_us = us; }

static void io_bus(bool take)
{
    if(take) {
        uint32_t t0 = micros();
        SPI.beginTransaction(SPISettings(g_mhz * 1000000u, MSBFIRST, SPI_MODE0));
        g_taken_us = micros();
        note_wait(g_taken_us - t0);
    } else {
        uint32_t hold = micros() - g_taken_us;
        SPI.endTransaction();
        if(hold > g_wr.max_hold_us) g_wr.max_hold_us = hold;
    }
}
static void     io_select(bool on)                  { digitalWrite(g_cs, on ? LOW : HIGH); }
static uint8_t  io_xfer(uint8_t out)                { return SPI.transfer(out); }
static void     io_send(const uint8_t *p, int n)    { SPI.writeBytes(p, n); }
static uint32_t io_ms(void)                         { return millis(); }

/* the library's command sender: it repeats a garbled command, and marks a card
 * that is gone so that FatFs starts the next one from scratch */
static uint8_t io_cmd(uint8_t cmd, uint32_t arg, uint8_t *extra)
{
    unsigned int resp = 0;
    uint8_t r = (uint8_t)sdCommand(g_pdrv, (char)cmd, arg, extra ? &resp : NULL);
    if(r == 0xFF) g_lost = true;
    if(extra) *extra = (uint8_t)resp;
    return r;
}

static uint16_t io_crc(const uint8_t *p, int n)
{
    uint16_t c = CRC16((const char *)p, n);
    if(g_break_armed && g_break_crc > 0) { g_break_crc--; c ^= 0x0001; }
    return c;
}

static const lz_sd_io_t g_io = { io_bus, io_select, io_xfer, io_send, io_cmd, io_crc, io_ms };

/* after a write that never finished: nothing else may go to the card before it
 * is ready, or it would be taken for a dead one */
static bool still_stuck(void)
{
    if(!g_stuck) return false;
    io_bus(true);
    io_select(true);
    g_stuck = !lz_sd_ready(&g_io, LZ_SD_BUSY_MS);
    lz_sd_let_go(&g_io);
    return g_stuck;
}

/* ---- the driver FatFs talks to ---- */

static DRESULT bus_read(unsigned char pdrv, unsigned char *buf, uint32_t sector, unsigned count)
{
    display_off_bus();
    if(g_lost || still_stuck()) return RES_ERROR;
    while(count) {
        unsigned n = count < CHUNK_SECTORS ? count : CHUNK_SECTORS;
        /* The library takes the bus itself, so the hold is timed around its call;
         * taking our turn first keeps the wait for others out of that number. */
        uint32_t t0 = micros();
        SPI.beginTransaction(SPISettings(g_mhz * 1000000u, MSBFIRST, SPI_MODE0));
        SPI.endTransaction();
        uint32_t t1 = micros();
        note_wait(t1 - t0);
        DRESULT r = ff_sd_read(pdrv, buf, sector, n);
        uint32_t hold = micros() - t1;
        if(hold > g_rd.max_hold_us) g_rd.max_hold_us = hold;
        g_rd.n++;
        g_rd.sectors += n;
        if(r != RES_OK) { g_rd.errors++; g_errors++; g_ok_after = false; return r; }
        g_ok_after = true;
        lz_wdt_feed();
        buf += n * LZ_SD_SECTOR; sector += n; count -= n;
    }
    return RES_OK;
}

static DRESULT bus_write(unsigned char pdrv, const unsigned char *buf, uint32_t sector, unsigned count)
{
    display_off_bus();
    if(g_lost) return RES_NOTRDY;
    /* SDHC and SDXC count in sectors, older cards in bytes */
    const unsigned step = sdcard_type(pdrv) == CARD_SDHC ? 1 : LZ_SD_SECTOR;
    g_break_armed = count > 1;               /* never a directory or FAT sector */
    for(; count; count--, sector++, buf += LZ_SD_SECTOR) {
        uint32_t late = g_ws.timeouts, again = g_ws.resent;
        bool spoiled = g_break_armed && g_break_crc > 0;
        g_wr.n++;
        g_wr.sectors++;
        bool ok = lz_sd_write_sector(&g_io, sector * step, buf, &g_ws);
        if(!spoiled) g_resent += g_ws.resent - again;
        if(ok) { g_stuck = false; g_ok_after = true; lz_wdt_feed(); continue; }
        g_stuck = g_ws.timeouts != late;
        g_wr.errors++;
        if(!spoiled) { g_errors++; g_ok_after = false; }
        return RES_ERROR;
    }
    return RES_OK;
}

static bool read_cid(uint8_t pdrv, uint8_t cid[16])
{
    bool ok = false;
    for(int i = 0; i < 3 && !ok; i++) {
        io_bus(true);
        if(sdSelectCard(pdrv)) {
            ok = sdCommand(pdrv, 10 /* SEND_CID */, 0, NULL) == 0 && sdReadBytes(pdrv, (char *)cid, 16);
            sdDeselectCard(pdrv);
        }
        io_bus(false);
    }
    return ok;
}

/* the card has just been started: is it still the same one? */
static bool same_card(uint8_t pdrv)
{
    uint8_t cid[16];
    if(!read_cid(pdrv, cid)) return !g_known;           /* no answer: trust nothing for now */
    if(!g_known) { memcpy(g_cid, cid, sizeof g_cid); g_known = true; }
    bool same = memcmp(cid, g_cid, sizeof cid) == 0;
    if(same == g_other)
        lz_dbg_log(same ? LZ_DBG_SYS : LZ_DBG_ERR, NULL, same ? "sd: the first card is back" : "sd: another card, not used until a restart");
    g_other = !same;
    return same;
}

static DSTATUS bus_init(unsigned char pdrv)
{
    display_off_bus();
    if(g_lost) ff_sd_status(pdrv);           /* notices a card that was changed since */
    DSTATUS s = ff_sd_initialize(pdrv);
    if(!(s & STA_NOINIT) && !same_card(pdrv)) s = STA_NOINIT;
    g_lost = (s & STA_NOINIT) != 0;
    return s;
}

static DSTATUS bus_status(unsigned char pdrv)
{
    display_off_bus();
    if(g_other) return STA_NOINIT;           /* FatFs then asks bus_init() each time */
    if(still_stuck()) return 0;              /* there, but busy: reads and writes will say so */
    DSTATUS s = ff_sd_status(pdrv);
    g_lost = (s & STA_NOINIT) != 0;
    return s;
}

static DRESULT bus_ioctl(unsigned char pdrv, unsigned char cmd, void *b)
{
    display_off_bus();
    if(cmd == CTRL_SYNC && still_stuck()) return RES_ERROR;
    return ff_sd_ioctl(pdrv, cmd, b);
}

/* ---- speed ---- */

static uint32_t saved_speed(void)
{
    Preferences p;
    if(!p.begin("lzboot", false)) return LZ_SD_SPEEDS[0];
    uint32_t v = p.getUChar("sdmhz", LZ_SD_SPEEDS[0]);
    p.end();
    return LZ_SD_SPEEDS[lz_sd_speed_index(v)];
}

static bool save_speed(uint32_t mhz)
{
    Preferences p;
    if(!p.begin("lzboot", false)) return false;
    bool ok = p.putUChar("sdmhz", (uint8_t)mhz) == 1;
    p.end();
    return ok;
}

static bool card_begin(uint32_t mhz)
{
    unsigned char pdrv = 0xFF;
    g_mhz = mhz;
    lz_wdt_feed();                           /* a dead card takes seconds to say so */
    if(ff_diskio_get_drive(&pdrv) != ESP_OK) return false;      /* SD.begin() takes the same one */
    if(!SD.begin(g_cs, SPI, mhz * 1000000u)) return false;   /* this only reads */
    g_pdrv = pdrv;
    g_ui_task = xTaskGetCurrentTaskHandle();
    if(!same_card(pdrv)) { SD.end(); return false; }            /* nothing was written to it */
    static const ff_diskio_impl_t impl = { bus_init, bus_status, bus_read, bus_write, bus_ioctl };
    ff_diskio_register(pdrv, &impl);
    g_lost = g_stuck = false;
    return g_on = true;
}

bool lz_sd_start(int cs)
{
    g_cs = cs;
    uint32_t first = saved_speed(), mhz;
    for(int i = 0; (mhz = lz_sd_try(first, i)) != 0; i++) {
        if(i) { SD.end(); delay(100); }
        if(!card_begin(mhz)) continue;
        lz_dbg_log(LZ_DBG_SYS, NULL, "sd: %u MHz, attempt %d", (unsigned)mhz, i + 1);
        /* the next start should not have to find that out again */
        if(mhz < first && save_speed(mhz))
            lz_dbg_log(LZ_DBG_ERR, NULL, "sd: %u MHz did not work, %u from now on", (unsigned)first, (unsigned)mhz);
        return true;
    }
    return false;
}

extern "C" int lz_store_card_state(void)
{
    return g_other ? LZ_CARD_OTHER : g_on ? LZ_CARD_OK : LZ_CARD_GONE;
}

/* From the UI task, with no file open. Until it works again nothing is mounted, so a
 * card that was in use gets more than one go. */
extern "C" bool lz_store_card_restart(void)
{
    if(!g_cs) return false;
    int goes = g_on ? 3 : 1;
    g_on = false;
    display_off_bus();
    for(int i = 0; i < goes; i++) {
        SD.end();
        delay(i ? 100 : 20);
        int k = lz_sd_speed_index(g_mhz) + 1;      /* one step slower each time, until a restart */
        bool ok = card_begin(LZ_SD_SPEEDS[k < LZ_SD_N_SPEEDS ? k : LZ_SD_N_SPEEDS - 1]);
        lz_dbg_log(LZ_DBG_SYS, NULL, "sd: started again at %u MHz: %s", (unsigned)g_mhz, ok ? "ok" : "failed");
        if(ok) return true;
        if(g_other) break;
    }
    return false;
}

/* ---- bench ---- */

#define BENCH_NAME   ".lz-sdbench.tmp"
#define BENCH_MAGIC  "LZSDBENCH"
#define BENCH_BLOCK  4096
#define BENCH_BLOCKS 64            /* 256 KB */

enum { BENCH_PLAIN, BENCH_CRC, BENCH_FAIL };
static int  g_bench_left, g_bench_run, g_bench_bad, g_bench_mode;

static void bench_fill(uint8_t *b, int block, uint32_t seed)
{
    uint32_t x = seed ^ ((uint32_t)block * 2654435761u) ^ 0x9E3779B9u;
    for(int i = 0; i < BENCH_BLOCK; i += 4) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        memcpy(b + i, &x, 4);
    }
    if(block == 0) memcpy(b, BENCH_MAGIC, sizeof BENCH_MAGIC);
}

/* A leftover of ours (empty, or with our mark) may go; anything else stays. */
static bool bench_name_free(const char *path)
{
    struct stat st;
    if(stat(path, &st) != 0) return true;
    char head[sizeof BENCH_MAGIC] = {0};
    int fd = open(path, O_RDONLY);
    if(fd < 0) return false;
    int n = read(fd, head, sizeof head);
    close(fd);
    if(n != 0 && memcmp(head, BENCH_MAGIC, sizeof BENCH_MAGIC) != 0) return false;
    return unlink(path) == 0;
}

static bool bench_once(const char *dir, uint32_t *wr_us, uint32_t *rd_us, const char **why)
{
    char path[96];
    snprintf(path, sizeof path, "%s/%s", dir, BENCH_NAME);
    if(!bench_name_free(path)) { *why = "a file that is not ours has the bench name"; return false; }
    uint8_t *b = (uint8_t *)heap_caps_malloc(2 * BENCH_BLOCK, MALLOC_CAP_SPIRAM);
    if(!b) { *why = "no memory"; return false; }
    uint8_t *want = b + BENCH_BLOCK;
    uint32_t seed = esp_random();
    *why = NULL;

    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if(fd < 0) { heap_caps_free(b); *why = "cannot create the file"; return false; }
    uint32_t us = 0;
    for(int i = 0; i < BENCH_BLOCKS && !*why; i++) {
        bench_fill(b, i, seed);
        uint32_t t = micros();
        /* spoiled checksums: the card must refuse the block and nothing of it may
         * reach the file. Data blocks only, once the file has its first ones */
        if(i % 8 == 4 && g_bench_mode == BENCH_CRC)  g_break_crc = 1;
        if(i == 12    && g_bench_mode == BENCH_FAIL) g_break_crc = LZ_SD_RESENDS + 1;
        bool put = write(fd, b, BENCH_BLOCK) == BENCH_BLOCK;
        bool unused = g_break_crc > 0;
        g_break_crc = 0;
        if(unused) *why = "the test did not reach the card";
        else if(i == 12 && g_bench_mode == BENCH_FAIL) { *why = put ? "A REFUSED WRITE WAS REPORTED AS SAVED" : "refused"; break; }
        else if(!put) *why = "write failed";
        us += micros() - t;
        if(i == 3 && fsync(fd) != 0 && !*why) *why = "sync failed";
    }
    uint32_t t = micros();
    if(close(fd) != 0 && !*why) *why = "close failed";
    *wr_us = us + (micros() - t);

    us = 0;
    fd = *why ? -1 : open(path, O_RDONLY);
    if(fd < 0 && !*why) *why = "cannot open the file again";
    for(int i = 0; i < BENCH_BLOCKS && !*why; i++) {
        t = micros();
        if(read(fd, b, BENCH_BLOCK) != BENCH_BLOCK) *why = "read failed";
        us += micros() - t;
        bench_fill(want, i, seed);
        if(!*why && memcmp(b, want, BENCH_BLOCK) != 0) *why = "DATA DIFFERS";
    }
    *rd_us = us;
    if(fd >= 0) close(fd);
    heap_caps_free(b);
    if(unlink(path) != 0 && !*why) *why = "cannot delete the bench file";
    return *why == NULL;
}

static void bench_step(const char *dir)
{
    uint32_t w = 1, r = 1;
    const char *why = NULL;
    g_bench_left--;
    g_bench_run++;
    uint32_t resent = g_ws.resent;
    bool good = bench_once(dir, &w, &r, &why);
    resent = g_ws.resent - resent;
    if(g_bench_mode == BENCH_FAIL && why && strcmp(why, "refused") == 0) {
        Serial.println("[sd] a write refused by the card came back as an error: good");
    } else if(good && g_bench_mode == BENCH_CRC && resent < BENCH_BLOCKS / 8) {
        g_bench_bad++;
        Serial.printf("[sd] only %u of %d spoiled blocks were sent again\n", (unsigned)resent, BENCH_BLOCKS / 8);
    } else if(good) {
        const uint32_t kb = BENCH_BLOCK / 1024 * BENCH_BLOCKS;
        Serial.printf("[sd] run %d: write %u KB/s, read %u KB/s, contents ok, %u sent again\n", g_bench_run,
                      (unsigned)((uint64_t)kb * 1000000u / (w ? w : 1)),
                      (unsigned)((uint64_t)kb * 1000000u / (r ? r : 1)), (unsigned)resent);
    } else {
        g_bench_bad++;
        g_bench_left = 0;                  /* do not keep writing to a card in trouble */
        Serial.printf("[sd] run %d FAILED: %s\n", g_bench_run, why);
    }
    if(!g_bench_left) {
        Serial.printf("[%s] sd bench: %d of %d runs good\n", g_bench_bad ? "err" : "ok",
                      g_bench_run - g_bench_bad, g_bench_run);
        lz_sd_command(NULL);
    }
}

void lz_sd_poll(const char *dir)
{
    static uint32_t logged;
    if(g_errors != logged) {
        logged = g_errors;
        lz_dbg_log(LZ_DBG_ERR, NULL, "sd: %u failed requests at %u MHz", (unsigned)logged, (unsigned)g_mhz);
    }
    /* a card that was pulled out fails too, but then nothing works afterwards */
    static bool slowed;
    if(!slowed && g_ok_after && (g_errors >= ERRORS_TO_SLOW || g_resent >= RESENT_TO_SLOW)) {
        slowed = true;
        int k = lz_sd_speed_index(g_mhz);
        if(k + 1 < LZ_SD_N_SPEEDS && save_speed(LZ_SD_SPEEDS[k + 1]))
            lz_dbg_log(LZ_DBG_ERR, NULL, "sd: %d MHz from the next start", (int)LZ_SD_SPEEDS[k + 1]);
    }
    if(g_bench_left && dir) bench_step(dir);
}

void lz_sd_command(const char *args)
{
    while(args && *args == ' ') args++;
    if(args && strncmp(args, "bench", 5) == 0 && (!args[5] || args[5] == ' ')) {
        if(!g_on) { Serial.println("[err] no card"); return; }
        const char *a = args[5] ? args + 6 : "";
        int n = atoi(a);
        g_bench_mode = strcmp(a, "crc") == 0 ? BENCH_CRC : strcmp(a, "fail") == 0 ? BENCH_FAIL : BENCH_PLAIN;
        g_bench_left = n < 1 ? 1 : n > 20 ? 20 : n;
        g_bench_run = g_bench_bad = 0;
        Serial.printf("[ok] sd bench: %d x 256 KB in its own file\n", g_bench_left);
        return;
    }
    if(args && strncmp(args, "speed ", 6) == 0) {
        uint32_t mhz = (uint32_t)atoi(args + 6);
        if(LZ_SD_SPEEDS[lz_sd_speed_index(mhz)] != mhz) { Serial.println("[err] sd speed 20|10|4"); return; }
        if(save_speed(mhz)) Serial.printf("[ok] sd: %u MHz from the next start\n", (unsigned)mhz);
        else                Serial.println("[err] could not save the speed");
        return;
    }
    if(args && strcmp(args, "reset") == 0) {
        memset(&g_rd, 0, sizeof g_rd); memset(&g_wr, 0, sizeof g_wr); memset(&g_ws, 0, sizeof g_ws);
        g_max_wait_us = 0;
        Serial.println("[ok] sd counters cleared");
        return;
    }
    if(args && strcmp(args, "again") == 0) {
        lz_svc_card_drill();
        Serial.println("[ok] sd: starts again once no app and no install is using it, after a minute anyway");
        return;
    }
    if(args && args[0]) { Serial.println("usage: sd | sd bench [runs|crc|fail] | sd speed 20|10|4 | sd again | sd reset"); return; }
    if(!g_on) { Serial.println("[sd] no card"); return; }
    Serial.printf("[sd] %u MHz now, %u MHz from the next start\n", (unsigned)g_mhz, (unsigned)saved_speed());
    Serial.printf("[sd] read:  %u requests, %u KB, %u errors, longest bus hold %u us\n",
                  (unsigned)g_rd.n, (unsigned)(g_rd.sectors / 2), (unsigned)g_rd.errors, (unsigned)g_rd.max_hold_us);
    Serial.printf("[sd] write: %u sectors, %u errors, longest bus hold %u us (card busy included)\n",
                  (unsigned)g_wr.sectors, (unsigned)g_wr.errors, (unsigned)g_wr.max_hold_us);
    Serial.printf("[sd] write answers: %u sent again, %u refused, %u missing, %u timeouts\n",
                  (unsigned)g_ws.resent, (unsigned)g_ws.refused, (unsigned)g_ws.no_answer, (unsigned)g_ws.timeouts);
    Serial.printf("[sd] longest wait for the bus %u us\n", (unsigned)g_max_wait_us);
}

#endif /* LZ_TARGET_TDECK */
