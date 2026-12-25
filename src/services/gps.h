/**
 * Looks for a GPS on the serial port (the T-Deck Plus has one built in, others can have one
 * plugged in), and hands its position to mt_position.c. Only while the switch is on: then the
 * port is open, otherwise its pins are left alone. Never waits: lz_gps_poll() takes what has
 * come in.
 */
#ifndef LZ_GPS_H
#define LZ_GPS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LZ_GPS_OFF,
    LZ_GPS_LOOKING,                      /* no answer yet, at any speed */
    LZ_GPS_NONE,                         /* nothing there; it is tried again now and then */
    LZ_GPS_SEARCHING,                    /* it is there, and does not know where it is yet */
    LZ_GPS_FIX,
} lz_gps_state_t;

void lz_gps_set(bool on);                /* the switch. The same again changes nothing */
void lz_gps_poll(void);
lz_gps_state_t lz_gps_state(void);
const char *lz_gps_text(char *buf, size_t n);       /* "12 satellites", "Searching", "No GPS found", "Off" */

/* the port: src/gps_tdeck.cpp, sim/gps_sim.c */
bool lz_gps_port_open(uint32_t baud);    /* also changes the speed */
int  lz_gps_port_read(uint8_t *buf, int cap);
void lz_gps_port_write(const uint8_t *data, int n);
void lz_gps_port_close(void);

#ifdef __cplusplus
}
#endif
#endif
