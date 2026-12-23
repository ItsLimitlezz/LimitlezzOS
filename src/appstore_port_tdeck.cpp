/**
 * App Store on the T-Deck: a background task, TLS with certificate checks, and
 * short turns on the SPI bus that SD card, display and LoRa radio share.
 */
#ifdef LZ_TARGET_TDECK

#include <Arduino.h>
#include <SD.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include <mbedtls/platform.h>
#include "services/appstore_port.h"
#include "services/appstore_store.h"

#define STACK_BYTES   12288     /* a TLS handshake needs about 8 KB */
#define HEAP_MIN      (40 * 1024)   /* free internal RAM before starting: stack, handshake, reserve */
#define BLOCK_MIN     (STACK_BYTES + 2048)
#define CONNECT_MS    8000

/* the root certificates that come with the Arduino core (libmbedtls) */
extern const uint8_t x509_crt_bundle[] asm("_binary_x509_crt_bundle_start");

static TaskHandle_t g_task;
static void (*g_fn)(void *);

/* TLS wants two 16 KB buffers. By default they come out of the scarce internal
 * RAM; everything over 1 KB is fine in PSRAM, small things stay fast. */
static void *tls_calloc(size_t n, size_t size)
{
    void *p = NULL;
    if(n * size >= 1024) p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
static void tls_free(void *p) { heap_caps_free(p); }

/* Two SD sectors in a row would keep the display waiting: a mutex is not handed
 * over fairly, so sleep a tick. Store code on the UI task passes through. */
void lz_port_breathe(void) { if(g_task && xTaskGetCurrentTaskHandle() == g_task) vTaskDelay(1); }
void lz_port_sleep(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }

static void task_main(void *arg)
{
    g_task = xTaskGetCurrentTaskHandle();
    g_fn(arg);                  /* its last act is to say "finished": arg is gone after this */
    g_task = NULL;
    vTaskDelete(NULL);
}

bool lz_port_run(void (*fn)(void *), void *arg)
{
    if(g_task) return false;
    static bool once;
    if(!once) {
        mbedtls_platform_set_calloc_free(tls_calloc, tls_free);
        lz_store_set_breathe(lz_port_breathe);
        once = true;
    }
    g_fn = fn;
    /* core 0: the UI has core 1. Priority 1: Wi-Fi goes first. */
    return xTaskCreatePinnedToCore(task_main, "appstore", STACK_BYTES, arg, 1, NULL, 0) == pdPASS;
}

bool lz_port_memory_ok(void)
{
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= HEAP_MIN &&
           heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= BLOCK_MIN;
}

void lz_port_stats(uint32_t *stack_left, uint32_t *heap_min)
{
    *stack_left = uxTaskGetStackHighWaterMark(NULL);
    *heap_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

bool lz_port_free_space(uint64_t *bytes)
{
    uint64_t total = SD.totalBytes();
    if(!total) return false;
    *bytes = total - SD.usedBytes();
    return true;
}

/* ---- network ---- */

struct Net { WiFiClient *c; };

bool lz_net_online(void) { return WiFi.status() == WL_CONNECTED; }

void *lz_net_open(const char *host, uint16_t port, bool tls, int *result)
{
    *result = LZ_NET_UNREACHABLE;
    if(!lz_net_online()) return NULL;
    WiFiClient *c;
    bool ok;
    if(tls) {
        WiFiClientSecure *s = new WiFiClientSecure;
        s->setCACertBundle(x509_crt_bundle);
        s->setHandshakeTimeout(20);
        ok = s->connect(host, port, CONNECT_MS);
        if(!ok) {
            char msg[8];
            int e = s->lastError(msg, sizeof msg);
            /* certificate refused, by mbedTLS or by the bundle check */
            if(e == -0x2700 || e == -0x3000) *result = LZ_NET_UNTRUSTED;
        }
        c = s;
    } else {
        c = new WiFiClient;
        ok = c->connect(host, port, CONNECT_MS);
    }
    if(!ok) { c->stop(); delete c; return NULL; }
    *result = LZ_NET_OK;
    return new Net{ c };
}

bool lz_net_send(void *net, const char *data, int len)
{
    return ((Net *)net)->c->write((const uint8_t *)data, (size_t)len) == (size_t)len;
}

int lz_net_recv(void *net, uint8_t *buf, int cap)
{
    WiFiClient *c = ((Net *)net)->c;
    for(uint32_t t0 = millis(); millis() - t0 < 200; vTaskDelay(pdMS_TO_TICKS(5))) {
        int n = c->available();
        if(n > 0) {
            n = c->read(buf, (size_t)(n < cap ? n : cap));
            return n > 0 ? n : LZ_NET_LOST;
        }
        if(!c->connected()) return LZ_NET_CLOSED;
    }
    return LZ_NET_WAIT;
}

void lz_net_close(void *net)
{
    Net *n = (Net *)net;
    n->c->stop();
    delete n->c;
    delete n;
}

#endif
