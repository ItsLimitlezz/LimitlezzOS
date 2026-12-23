/**
 * The clock. There are two of them, equal once a source we trust has set the time:
 *  - the trusted clock: goes into the packets we send. It counts on from the last
 *    known time, which is kept in flash, so it does not go back after a restart.
 *  - the shown clock: for the screen and the times of stored messages.
 * After a start the trusted clock is behind by as long as the device was off, so
 * the screen says "Time not set" until the time is really known.
 *
 * Other nodes tell the time too: MeshCore adverts and Meshtastic positions carry
 * it. That only ever sets the shown clock, see lz_tk_vote().
 */
#pragma once
#include "mesh.h"

void     lz_tk_start(uint32_t newest);     /* load the saved time; newest = latest stamp in the chats and nodes */
void     lz_tk_set(uint32_t epoch, lz_time_src_t src);   /* the real time, UTC, from a trusted source */
/* A node says it is `epoch` now. True if that set the shown clock: two different
 * nodes have to agree. Nobody can prove that they are two or that they are honest
 * (MeshCore keys are free, Meshtastic numbers can be made up, and an old packet
 * can be sent again), so the damage is limited instead: only while no trusted
 * source has set the time, not before the earliest possible time, at most a year
 * after it, not into packets, not into flash. */
bool     lz_tk_vote(lz_net_t net, const uint8_t id[8], uint32_t epoch);
lz_time_src_t lz_tk_source(void);
void     lz_tk_poll(void);                 /* saves now and then; call from the main loop */
void     lz_tk_save(void);                 /* before a restart */
bool     lz_tk_trusted(void);
uint32_t lz_tk_epoch(void);                /* trusted clock; strictly later than any earlier start */
uint32_t lz_tk_now(void);                  /* shown clock */
void lz_tk_newest(uint32_t newest);        /* saved chats turned up later: while nothing has set the clock, go above them */
uint32_t lz_tk_start_time(void);           /* shown clock at the start, while nothing has set it */
uint32_t lz_tk_saved_max(void);            /* no real time stamp from before this start is later than this */
uint32_t lz_tk_floor(void);                /* the real time is not before this */

/* one entry in the device's flash: store_secret_tdeck.cpp, sim/clock_test.c */
bool lz_clock_flash_load(uint64_t *v);
void lz_clock_flash_save(uint64_t v);

#ifdef LZ_TARGET_SIM
void lz_tk_test_restart(uint32_t build_date);   /* forget all but the flash */
extern uint32_t lz_tk_test_skip_s;               /* time that passed without waiting for it */
#endif
