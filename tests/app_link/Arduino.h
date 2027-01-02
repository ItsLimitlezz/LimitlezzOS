/* What mt_companion.cpp uses of the Arduino core, ESP-IDF and NimBLE. The serial port is a
 * TCP connection (host.cpp). Bluetooth has one phone, at most: what it does is typed in, see
 * "ble" in host.cpp. As the library does it: a characteristic that needs a paired phone does
 * not even call us for another one. With g_ble_lax it does, to try our own second lock. */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

uint32_t millis(void);
void     delay(uint32_t ms);
void     esp_fill_random(void *b, size_t n);

struct SerialPort {
    int    available(void);
    int    read(void);
    size_t write(const uint8_t *b, size_t n);
    void   flush(void) {}
};
extern SerialPort Serial;

#define MALLOC_CAP_SPIRAM 0
#define MALLOC_CAP_8BIT   0
inline void *heap_caps_calloc(size_t n, size_t size, int) { return calloc(n, size); }

typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define taskENTER_CRITICAL(m) (void)(m)
#define taskEXIT_CRITICAL(m)  (void)(m)
#define pdMS_TO_TICKS(ms) (ms)
inline void vTaskDelay(int) {}

inline uint32_t esp_random() { uint32_t r; esp_fill_random(&r, sizeof r); return r; }
struct Preferences {
    bool begin(const char *, bool) { return false; }
    bool isKey(const char *) { return false; }
    bool clear() { return false; }
    void end() {}
};

#define CONFIG_BT_NIMBLE_MAX_BONDS 6
#define BLE_HS_IO_DISPLAY_ONLY 0
static struct { unsigned sm_sc_only; } ble_hs_cfg;
namespace NIMBLE_PROPERTY { enum { READ = 1, WRITE = 2, NOTIFY = 4, READ_ENC = 8, READ_AUTHEN = 16, WRITE_ENC = 32, WRITE_AUTHEN = 64 }; }
struct NimBLEConnInfo {
    uint16_t conn;
    bool     paired;
    uint16_t getConnHandle() { return conn; }
    bool isEncrypted() { return paired; }
    bool isAuthenticated() { return paired; }
};
struct NimBLECharacteristic;
struct NimBLEServer;
struct NimBLEServerCallbacks {
    virtual void onConnect(NimBLEServer *, NimBLEConnInfo &) {}
    virtual void onDisconnect(NimBLEServer *, NimBLEConnInfo &, int) {}
    virtual void onMTUChange(uint16_t, NimBLEConnInfo &) {}
    virtual uint32_t onPassKeyDisplay() { return 0; }
    virtual void onAuthenticationComplete(NimBLEConnInfo &) {}
};
struct NimBLECharacteristicCallbacks {
    virtual void onRead(NimBLECharacteristic *, NimBLEConnInfo &) {}
    virtual void onWrite(NimBLECharacteristic *, NimBLEConnInfo &) {}
};
inline NimBLEConnInfo g_phone;                       /* conn 0 = nobody is connected */
inline NimBLEServerCallbacks *g_ble_calls;
inline bool g_ble_lax;
struct NimBLECharacteristic {
    std::string value;
    int  props = 0;
    NimBLECharacteristicCallbacks *calls = nullptr;
    void setValue(const uint8_t *b, size_t n) { value.assign(n ? (const char *)b : "", n); }
    inline bool notify(const uint8_t *b, size_t n, uint16_t conn);
    std::string getValue() { return value; }
    void setCallbacks(NimBLECharacteristicCallbacks *c) { calls = c; }
};
inline NimBLECharacteristic g_chr[5];                /* in the order they are made: from, to, number; of the MeshCore app: to us, from us */
inline std::vector<std::string> g_told;              /* what the MeshCore app was notified of */
inline int g_deaf;                                   /* so many notifications find no buffer */
bool NimBLECharacteristic::notify(const uint8_t *b, size_t n, uint16_t conn)
{
    if(this != &g_chr[4]) return true;
    if(!g_phone.paired || conn != g_phone.conn) return false;
    if(g_deaf > 0) { g_deaf--; return false; }
    g_told.emplace_back((const char *)b, n);
    return true;
}
struct NimBLEService {
    int n = 0;
    NimBLECharacteristic *createCharacteristic(const char *, int props, int) { g_chr[n].props = props; return &g_chr[n++]; }
};
struct NimBLEServer {
    NimBLEService svc;
    void setCallbacks(NimBLEServerCallbacks *c, bool) { g_ble_calls = c; }
    NimBLEService *createService(const char *) { return &svc; }
    void start() {}
    void updateConnParams(uint16_t, int, int, int, int) {}
    void setDataLen(uint16_t, int) {}
    std::vector<uint16_t> getPeerDevices() { return g_phone.conn ? std::vector<uint16_t>{ g_phone.conn } : std::vector<uint16_t>{}; }
    void disconnect(uint16_t conn)
    {
        if(!g_phone.conn || conn != g_phone.conn) return;
        NimBLEConnInfo was = g_phone;
        g_phone = {};
        g_ble_calls->onDisconnect(this, was, 0);
    }
};
inline NimBLEServer g_ble_srv;
struct NimBLEAdvertising {
    std::string name, uuid;
    bool        more = false, name_apart = false;    /* in the scan response: whether that was so when it got the name */
    void setName(const char *s) { name = s; name_apart = more; }
    void addServiceUUID(const char *s) { uuid = s; }
    void enableScanResponse(bool on) { more = on; }
    bool isAdvertising() { return false; }
};
inline NimBLEAdvertising g_adv;
struct NimBLEDevice {
    static bool init(const char *) { return true; }
    static void setMTU(int) {}
    static void setSecurityAuth(bool, bool, bool) {}
    static void setSecurityIOCap(int) {}
    static NimBLEServer *createServer() { g_ble_srv.svc.n = 0; return &g_ble_srv; }
    static NimBLEAdvertising *getAdvertising() { return &g_adv; }
    static void startAdvertising() {}
    static void stopAdvertising() {}
    static void deinit(bool) { g_adv = {}; }
};
