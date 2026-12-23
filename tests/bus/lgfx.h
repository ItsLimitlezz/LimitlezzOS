#pragma once
/* As much of LovyanGFX 1.3.1 as main_tdeck.cpp uses, in the order it does things:
 *   begin: bus lock, registers, display select low
 *   end:   wait for the wire, display select high, D/C high, registers, bus unlock */
#include "sim.h"
#include "SPI.h"
#define SPI2_HOST 1
#define SPI_DMA_CH_AUTO 3
namespace lgfx {
struct swap565_t { uint16_t v; };
struct rgb565_t  { uint16_t v; };
struct Bus_SPI {
    struct config_t { int spi_host, spi_mode; uint32_t freq_write, freq_read; bool spi_3wire, use_lock; int dma_channel, pin_sclk, pin_mosi, pin_miso, pin_dc; } cfg = {};
    config_t config(void) { return cfg; }
    void config(const config_t &c) { cfg = c; }
    /* the code of the library is in flash: composing has pushed it out of the cache */
    void writeCommand(uint32_t v, int bits) { spi_wait(); spend(150 + (v == 0x2A ? g_flash_ns : 0)); spi_begin_wire(&v, bits / 8, nullptr, cfg.freq_write, false, false); }
    void writeData(uint32_t v, int bits)    { spi_wait(); spend(150); spi_begin_wire(&v, bits / 8, nullptr, cfg.freq_write, true, false); }
    void writeBytes(const uint8_t *p, uint32_t n, bool dc, bool dma) { spi_wait(); spend(1500); spi_begin_wire(p, n, nullptr, cfg.freq_write, dc, dma); }
};
struct Panel_ST7789 {
    struct config_t { int pin_cs, pin_rst, pin_busy, panel_width, panel_height, offset_x, offset_y, offset_rotation; bool readable, invert, rgb_order, dlen_16bit, bus_shared; } cfg = {};
    Bus_SPI *bus = nullptr;
    config_t config(void) { return cfg; }
    void config(const config_t &c) { cfg = c; }
    void setBus(Bus_SPI *b) { bus = b; }
    uint32_t readCommand(int, int, int) { return 0; }
    static constexpr uint8_t CMD_SWRESET = 0x01, CMD_INIT_DELAY = 0x80;
    virtual const uint8_t *getInitCommands(uint8_t n) const       /* the end of the library's list */
    {
        static constexpr uint8_t list[] = { 0xB0, 2, 0x00, 0xC0, 0x11, 0 + CMD_INIT_DELAY, 130, 0x38, 0, 0x29, 0, 0xFF, 0xFF };
        return n ? nullptr : list;
    }
};
class LGFX_Device {
    Panel_ST7789 *p = nullptr;
    int count = 0; TaskHandle_t by = nullptr;        /* a plain counter in the library, too: one task at a time */
    void one_task(void) { if(count && by != xTaskGetCurrentTaskHandle()) sim_error("two tasks use LovyanGFX at once"); }
public:
    void setPanel(Panel_ST7789 *x) { p = x; }
    Panel_ST7789 *getPanel(void) { return p; }
    void init(void)
    {
        startWrite();
        for(int i = 0; const uint8_t *c = p->getInitCommands(i); i++) while(c[0] != 0xFF || c[1] != 0xFF) {
            p->bus->writeCommand(*c++, 8);
            const int n = *c++;
            for(int k = n & 0x7F; k; k--) p->bus->writeData(*c++, 8);
            spi_wait();
            if(n & 0x80) delay(*c++);
        }
        p->bus->writeCommand(0x3A, 8); p->bus->writeData(0x55, 8);
        endWrite();
        setRotation(0);
    }
    void startWrite(void)
    {
        one_task();
        by = xTaskGetCurrentTaskHandle();
        if(count++) return;
        spiSimpleTransaction(SPI.bus());
        if(!bus_mine()) sim_error("the display did not get the bus");
        spend(700);
        digitalWrite(p->cfg.pin_cs, LOW);
    }
    void endWrite(void)
    {
        one_task();
        if(!count) { sim_error("endWrite without startWrite"); return; }
        if(--count) return;
        spi_wait();
        digitalWrite(p->cfg.pin_cs, HIGH);
        spend(600);
        spiEndTransaction(SPI.bus());
    }
    int  getStartCount(void) { return count; }
    void waitDMA(void) { spi_wait(); }
    bool dmaBusy(void) { spend(60); return spi_busy(); }
    void setRotation(int r)
    {
        const uint32_t madctl = 0x40 | 0x08 | (r == 1 ? 0x20 : 0x04);
        startWrite(); p->bus->writeCommand(0x36, 8); p->bus->writeData(madctl, 8); endWrite();
    }
    void pushImageDMA(int x, int y, int w, int h, swap565_t *px)
    {
        auto be = [](int v) { return (uint32_t)((v >> 8 & 255) | (v & 255) << 8); };
        startWrite();
        p->bus->writeCommand(0x2A, 8); p->bus->writeData(be(x) | be(x + w - 1) << 16, 32);
        p->bus->writeCommand(0x2B, 8); p->bus->writeData(be(y) | be(y + h - 1) << 16, 32);
        p->bus->writeCommand(0x2C, 8); p->bus->writeBytes((const uint8_t *)px, 2 * w * h, true, true);
        endWrite();
    }
};
}
