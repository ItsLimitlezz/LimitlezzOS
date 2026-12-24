/* A simulated T-Deck, as far as its shared SPI bus goes: two cores with FreeRTOS-like
 * tasks, the bus with its lock, and the radio, the display and the SD card on it.
 * Everything happens in virtual time. The point of it: a chip takes every byte that
 * is clocked while its select line is low, no matter which task clocks it. */
#pragma once
#include <Arduino.h>
#include <string>
#include <vector>

enum { PIN_RADIO = 9, PIN_LCD = 12, PIN_BUSY = 13, PIN_RESET = 17, PIN_CARD = 39, PIN_DIO1 = 45 };

typedef uint64_t ns_t;                          /* virtual time since power-on, in ns */
#define US(x) ((ns_t)((x) * 1000.0))
#define MS(x) ((ns_t)((x) * 1000000.0))

/* ---- tasks ---- */
void board_run(void (*fn)(void *));             /* run fn as Arduino's loop task until it returns */
ns_t board_now(void);
void board_work(ns_t t);                        /* compute for so long */
void board_sleep_until(ns_t t);
extern const char *board_no_task;               /* there is no memory for the task of this name */
void board_limit(ns_t t, void (*fn)(void));     /* call fn if a fake function is still called after t: an endless loop */

/* ---- the bus, as the display and SD drivers use it ---- */
void board_bus_take(void);
void board_bus_give(void);
void board_send(const uint8_t *out, uint32_t n, uint32_t hz);     /* returns at once, like DMA */
ns_t board_sent_at(void);                       /* when that is through */

/* what must never happen */
struct board_faults_t {
    uint32_t early;                             /* radio selected by a task that did not have the bus */
    uint32_t foreign;                           /* bytes for somebody else that the radio took */
    uint32_t fights;                            /* bytes during which radio and card both drove MISO */
    uint32_t clashes;                           /* a transfer started while another one ran */
    uint32_t ended;                             /* SPI.end(): the display and the card would be cut off */
    ns_t     low;                               /* longest time the radio was selected with nobody on the bus */
};
extern board_faults_t board_faults;
extern ns_t board_kept;                         /* longest time the loop task had the bus */

/* ---- the SX1262 ---- */
struct radio_packet_t { ns_t start; float mhz; int sf; float khz; int preamble; std::string data;
                        float need = 6;         /* symbols of its preamble until the radio reports it, and no fewer may be left */
                        int cr = 5;             /* 4/5 */
                        int sync = -1, ldro = -1;   /* sync word, low data rate optimization; -1 = whatever the radio has set */
                        bool tx500 = false; };  /* sent with the setting for 500 kHz (datasheet 15.1) */
struct board_radio_t {
    std::vector<radio_packet_t> air;            /* what others send, in order */
    std::vector<radio_packet_t> sent;           /* what we sent */
    uint32_t heard;                             /* packets it received */
    uint32_t resets;                            /* falling edges of its reset line */
    uint32_t naps;                              /* times it was sent to sleep */
    uint32_t hangs;                             /* times it hung, by itself or after a command it does not know */
    uint32_t restarts;                          /* times it lost its settings by itself */
    struct { uint32_t fsk, band, old, other; } wild;     /* transmits that must not happen: in FSK mode, as after a
                                                   reset; outside 902-928 MHz; of what was sent before; of anything
                                                   else than the frame that was written to its buffer last */
    uint32_t cut;                               /* commands that came without all of their parameters */
    int      snr = 20;                          /* of all it hears, in quarters of a dB */
    uint8_t  cut_op;                            /* the last one of them */
};
extern board_radio_t board_radio;
void board_radio_hang(void);                    /* as seen on the device: BUSY and DIO1 stay high until a reset */
void board_radio_hang_at(uint8_t op);           /* the same, but when this command comes next */
void board_radio_restart_at(uint8_t op);        /* a brown-out: all settings are gone when this command comes next */
bool board_radio_hung(void);
void board_radio_slow(void);                    /* before the next transmit it is busy until it gets the frame, misses
                                                   that, and is ready again */
void board_radio_nonsense(int after, int n);    /* `after` more resets go well, n leave it answering "failed" to everything */
void board_radio_absent(void);                  /* no radio on the board at all */
bool board_radio_listens(void);                 /* for LoRa packets */
bool board_radio_sleeps(void);
ns_t radio_airtime(const radio_packet_t &p);
