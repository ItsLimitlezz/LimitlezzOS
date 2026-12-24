/* The serial port of the phone app, as a TCP port. Built with the Arduino.h of ../app_link, where the port has the
 * name Phone (run.sh), so that it is not the one of the simulated board. */
#include <Arduino.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#include "loop_watchdog.h"
extern "C" bool lz_mcc_usb_active(void) { return false; }
extern "C" void lz_mcc_usb_set_active(bool) {}
extern "C" bool btStarted(void) { return false; }
extern "C" {
#include "services/mt_admin.h"
void lz_phone_settings(lz_phone_settings_t *out) { memset(out, 0, sizeof *out); }
void lz_phone_settings_set(const lz_phone_settings_t *) {}
void lz_phone_note(const char *) {}
}

void lz_wdt_feed(void) {}
void esp_fill_random(void *b, size_t n) { arc4random_buf(b, n); }

SerialPort Serial;
static int g_srv = -1, g_app = -1;
static uint8_t g_in[4096];
static int g_in_n, g_in_at;

bool phone_open(int port)
{
    signal(SIGPIPE, SIG_IGN);
    int on = 1;
    g_srv = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(g_srv, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    struct sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    fcntl(g_srv, F_SETFL, O_NONBLOCK);
    return !bind(g_srv, (struct sockaddr *)&a, sizeof a) && !listen(g_srv, 1);
}
void phone_poll(void)
{
    if(g_app >= 0) return;
    g_app = accept(g_srv, nullptr, nullptr);
    if(g_app >= 0) { fcntl(g_app, F_SETFL, 0); g_in_n = g_in_at = 0; }
}
int SerialPort::available(void)
{
    if(g_app < 0) return 0;
    if(g_in_at < g_in_n) return g_in_n - g_in_at;
    ssize_t n = recv(g_app, g_in, sizeof g_in, MSG_DONTWAIT);
    if(n == 0) { close(g_app); g_app = -1; }
    g_in_at = 0;
    g_in_n = n > 0 ? (int)n : 0;
    return g_in_n;
}
int SerialPort::read(void) { return g_in[g_in_at++]; }
size_t SerialPort::write(const uint8_t *b, size_t n)
{
    for(size_t at = 0; g_app >= 0 && at < n; ) {
        ssize_t k = send(g_app, b + at, n - at, 0);
        if(k <= 0) { close(g_app); g_app = -1; break; }
        at += (size_t)k;
    }
    return n;
}
