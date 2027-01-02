/* RadioLib's way onto the SPI bus, which the radio shares with the display and the SD card.
 *
 * A chip takes every byte that is clocked while its select line is low, whoever clocks it.
 * So the rule: the radio's select may only be low while the calling task holds the bus lock.
 * RadioLib 6.6 breaks it in one place: standby() pulls the select low to wake a sleeping
 * chip, and only then waits for the bus (SX126x.cpp:476). When another task was sending
 * pixels at that moment, the radio took them as commands and hung until its next reset.
 *
 * This class refuses every such select and counts it, so a new one cannot do harm either.
 * A chip that is put to sleep must be woken with the bus held: take(), select, wait.
 *
 * It also ends RadioLib's waiting for a chip that hangs. Such a chip keeps BUSY high until
 * its next reset. RadioLib waits a second for that in every command, up to ten seconds in
 * begin(), and for ever after starting a transmit. Here the first wait that takes too long
 * sets `dead`, and from then on no wait takes any time. RadioLib still sends the rest of its
 * commands then, so a dead chip is not selected: one that was only slow could miss the frame
 * and take the command to send, with an old frame in its buffer. */
#pragma once
#include <RadioLib.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <soc/spi_struct.h>

#define LZ_RADIO_PRIO 10           /* of the radio task; the display's is 9, the main loop's 1 */
#define LZ_BUSY_MS    20           /* longest legitimate BUSY is about 9 ms: crystal start and calibration */
#define LZ_BUSY_STEP_US 2000       /* of a gap between two looks at BUSY, only so much counts */
#define LZ_HOLD_MS    500          /* longest hold(): the setup takes 32 ms (tests/radio_bus), 59 if the chip hangs on the way */

class LzRadioHal : public ArduinoHal {
public:
    /* main_tdeck starts the bus. With this constructor RadioLib leaves that alone; with its
     * default one it ends the bus, for the display and the card too, when it finds no chip. */
    LzRadioHal(uint32_t cs, uint32_t busy) : ArduinoHal(SPI), m_cs(cs), m_busy(busy) {}

    volatile uint32_t refused = 0;       /* selects by a task without the bus */
    volatile uint32_t refused_busy = 0;  /* those where somebody's bytes would have hit the radio */
    volatile bool     dead = false;      /* BUSY never ended, or see millis(): only a hardware reset helps, then revive() */
    volatile bool     asleep = false;    /* we put it to sleep, so BUSY is high until we wake it. Set with the bus held */
    uint32_t          busy_ms = LZ_BUSY_MS;

    void revive(void) { dead = asleep = false; m_high = 0; }

    void take(const SPISettings &s)
    {
        if(held()) return;
        spi->beginTransaction(s);
        m_owner = xTaskGetCurrentTaskHandle();
    }
    void spiBeginTransaction() override  { take(spiSettings); }
    void spiEndTransaction() override
    {
        if(held()) return;
        m_owner = NULL;
        spi->endTransaction();
    }
    /* Keep the bus over many commands. RadioLib takes it for every single one, a hundred
     * times in begin(). While the screen scrolls the main loop waits for each of those, up
     * to a whole frame, because the display's task is more important and takes the bus again
     * at once. So wait only once, and with a higher priority. Only for the task that has the
     * radio, and no file may be touched before unhold(): the card is on this bus. */
    void hold(void)
    {
        UBaseType_t p = uxTaskPriorityGet(NULL);
        vTaskPrioritySet(NULL, LZ_RADIO_PRIO);
        spiBeginTransaction();
        vTaskPrioritySet(NULL, p);
        m_held_at = ::millis();
        m_hold = true;
    }
    void unhold(void) { m_hold = false; spiEndTransaction(); }

    void digitalWrite(uint32_t pin, uint32_t v) override
    {
        if(pin == m_cs && v == LOW && dead) return;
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

    /* a dead chip: BUSY reads as low, delays are left out and the clock runs fast */
    uint32_t digitalRead(uint32_t pin) override
    {
        if(pin == RADIOLIB_NC) return LOW;
        uint32_t v = ::digitalRead(pin);
        if(pin != m_busy) return v;
        uint32_t now = ::micros(), step = now - m_seen;
        m_seen = now;
        if(v == LOW || asleep) m_high = 0;
        else if(!m_high) m_high = 1;
        /* Only time in which we looked counts: writing flash (a software update) stops both
         * cores for 45 ms and more, and the chip may have been ready, and busy again, in it. */
        else if((m_high += step < LZ_BUSY_STEP_US ? step : LZ_BUSY_STEP_US) > busy_ms * 1000u) dead = true;
        return dead ? LOW : v;
    }
    void delay(RadioLibTime_t ms) override { if(!dead) ::delay(ms); }
    /* RadioLib asks for the time whenever it waits. In begin() it tries for a second, ten
     * times over, while a chip answers nonsense without being busy. Such a chip counts as
     * dead too once it has kept the display and the card off the bus for too long. */
    RadioLibTime_t millis() override
    {
        if(m_hold && ::millis() - m_held_at > LZ_HOLD_MS) dead = true;
        if(dead) m_ahead += 1000;
        return ::millis() + m_ahead;
    }

private:
    bool held(void) { return m_hold && m_owner == xTaskGetCurrentTaskHandle(); }

    const uint32_t        m_cs, m_busy;
    uint32_t              m_high = 0;                     /* BUSY seen high for so many us, + 1; 0 = it was low */
    uint32_t              m_seen = 0;                     /* when we last looked, micros() */
    uint32_t              m_ahead = 0;
    volatile TaskHandle_t m_owner = NULL;                 /* the task inside a transaction of ours */
    volatile bool         m_hold = false;
    uint32_t              m_held_at = 0;
};
