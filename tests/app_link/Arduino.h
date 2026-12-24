/* What mt_companion.cpp uses of the Arduino core, ESP-IDF and NimBLE. The serial port is a
 * TCP connection (host.cpp); Bluetooth is not there: BLE.init() fails, as without memory. */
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
    uint16_t getConnHandle() { return 0; }
    bool isEncrypted() { return false; }
    bool isAuthenticated() { return false; }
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
struct NimBLECharacteristic {
    void setValue(const uint8_t *, size_t) {}
    void notify(const uint8_t *, size_t, uint16_t) {}
    std::string getValue() { return ""; }
    void setCallbacks(NimBLECharacteristicCallbacks *) {}
};
struct NimBLEService { NimBLECharacteristic *createCharacteristic(const char *, int, int) { return nullptr; } };
struct NimBLEServer {
    void setCallbacks(NimBLEServerCallbacks *, bool) {}
    NimBLEService *createService(const char *) { return nullptr; }
    void start() {}
    void updateConnParams(uint16_t, int, int, int, int) {}
    void setDataLen(uint16_t, int) {}
    std::vector<uint16_t> getPeerDevices() { return {}; }
    void disconnect(uint16_t) {}
};
struct NimBLEAdvertising {
    void setName(const char *) {}
    void addServiceUUID(const char *) {}
    void enableScanResponse(bool) {}
    bool isAdvertising() { return false; }
};
struct NimBLEDevice {
    static bool init(const char *) { return false; }
    static void setMTU(int) {}
    static void setSecurityAuth(bool, bool, bool) {}
    static void setSecurityIOCap(int) {}
    static NimBLEServer *createServer() { return nullptr; }
    static NimBLEAdvertising *getAdvertising() { return nullptr; }
    static void startAdvertising() {}
    static void stopAdvertising() {}
    static void deinit(bool) {}
};
