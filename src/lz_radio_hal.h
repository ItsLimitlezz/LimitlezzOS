/* RadioLib's way onto the SPI bus, which the radio shares with the display and the SD card.
 *
 * A chip takes every byte that is clocked while its select line is low, whoever clocks it.
 * So the rule: the radio's select may only be low while the calling task holds the bus lock.
 * RadioLib 6.6 breaks it in one place: standby() pulls the select low to wake a sleeping
 * chip, and only then waits for the bus (SX126x.cpp:476). When another task was sending
 * pixels at that moment, the radio took them as commands and hung until its next reset.
 *
 * This class refuses every such select and counts it, so a new one cannot do harm either.
 * A chip that is put to sleep must be woken with the bus held: take(), select, wait. */
#pragma once
#include <RadioLib.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <soc/spi_struct.h>

class LzRadioHal : public ArduinoHal {
public:
    /* main_tdeck starts the bus. With this constructor RadioLib leaves that alone; with its
     * default one it ends the bus, for the display and the card too, when it finds no chip. */
    explicit LzRadioHal(uint32_t cs) : ArduinoHal(SPI), m_cs(cs) {}

    volatile uint32_t refused = 0;       /* selects by a task without the bus */
    volatile uint32_t refused_busy = 0;  /* those where somebody's bytes would have hit the radio */

    void take(const SPISettings &s)      { spi->beginTransaction(s); m_owner = xTaskGetCurrentTaskHandle(); }
    void spiBeginTransaction() override  { take(spiSettings); }
    void spiEndTransaction() override    { m_owner = NULL; spi->endTransaction(); }

    void digitalWrite(uint32_t pin, uint32_t v) override
    {
        if(pin == m_cs && v == LOW && m_owner != xTaskGetCurrentTaskHandle()) {
            refused++;
            for(int i = 0; i < 5; i++, ::delayMicroseconds(1))    /* RadioLib needs that long to get a free bus */
                if(GPSPI2.cmd.usr) { refused_busy++; break; }
            return;
        }
        if(pin != RADIOLIB_NC) ::digitalWrite(pin, v);
    }
    void pinMode(uint32_t pin, uint32_t mode) override
    {
        if(pin == m_cs) ::digitalWrite(pin, HIGH);      /* it must not start out low */
        if(pin != RADIOLIB_NC) ::pinMode(pin, mode);
    }

private:
    const uint32_t        m_cs;
    volatile TaskHandle_t m_owner = NULL;                 /* the task inside a transaction of ours */
};
