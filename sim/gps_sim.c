/** A serial port for the GPS code: silent, unless a test puts text into it. */
#include "../src/services/gps.h"
#include <string.h>

static char g_in[2048];
static int  g_n;
static uint32_t g_baud;                              /* 0 = closed */
uint32_t sim_gps_speaks;                             /* the module answers at this speed only */
char sim_gps_written[256];
int  sim_gps_written_n, sim_gps_opens;

uint32_t sim_gps_baud(void) { return g_baud; }
void sim_gps_say(const char *text)
{
    int n = (int)strlen(text);
    if(!g_baud || g_baud != sim_gps_speaks || g_n + n > (int)sizeof g_in) return;
    memcpy(g_in + g_n, text, (size_t)n);
    g_n += n;
}

bool lz_gps_port_open(uint32_t baud) { g_baud = baud; g_n = 0; sim_gps_opens++; return true; }
int lz_gps_port_read(uint8_t *buf, int cap)
{
    int n = g_n < cap ? g_n : cap;
    memcpy(buf, g_in, (size_t)n);
    g_n -= n;
    memmove(g_in, g_in + n, (size_t)g_n);
    return n;
}
void lz_gps_port_write(const uint8_t *data, int n)
{
    for(int i = 0; i < n && sim_gps_written_n < (int)sizeof sim_gps_written; i++) sim_gps_written[sim_gps_written_n++] = (char)data[i];
}
void lz_gps_port_close(void) { g_baud = 0; g_n = 0; }
