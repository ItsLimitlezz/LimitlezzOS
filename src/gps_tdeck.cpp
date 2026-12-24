/** The serial port of the GPS: the T-Deck Plus has it on these pins, the T-Deck its Grove port. */
#ifdef LZ_TARGET_TDECK
#include <Arduino.h>
#include "services/gps.h"

static constexpr int RX_PIN = 44, TX_PIN = 43;
static bool g_open;

extern "C" bool lz_gps_port_open(uint32_t baud)
{
    if(g_open) {
        uint8_t old[128];
        Serial1.updateBaudRate(baud);
        for(int i = 0; i < 8 && Serial1.available() > 0; i++) Serial1.read(old, sizeof old);
        return true;
    }
    Serial1.setRxBufferSize(1024);                   /* before begin(). 90 ms at the highest speed */
    Serial1.begin(baud, SERIAL_8N1, RX_PIN, TX_PIN);
    g_open = true;
    return true;
}

extern "C" int lz_gps_port_read(uint8_t *buf, int cap)
{
    int n = Serial1.available();
    if(n <= 0) return 0;
    return (int)Serial1.read(buf, (size_t)(n < cap ? n : cap));       /* what is there: does not wait */
}

extern "C" void lz_gps_port_write(const uint8_t *data, int n)
{
    if(Serial1.availableForWrite() >= n) Serial1.write(data, (size_t)n);     /* the 128 byte FIFO is empty when we ask */
}

extern "C" void lz_gps_port_close(void)
{
    if(!g_open) return;
    Serial1.end();
    pinMode(RX_PIN, INPUT);
    pinMode(TX_PIN, INPUT);
    g_open = false;
}
#endif
