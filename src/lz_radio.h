/**
 * SX1262 with a fast profile change, for the network hopper (radio_hop.h).
 *
 * RadioLib's setters cost about 23 SPI transactions, an image calibration and a
 * TCXO restart per profile change (~14 ms). fastRx() sends only what differs, as
 * one batch of 7 commands with the bus held once, and keeps the TCXO running. It
 * works on the chip only: RadioLib's cached settings are private and go stale, so
 * the ordinary RadioLib calls must be redone (apply_profile) after leaveHop().
 *
 * A chip that hangs keeps BUSY high. The first command that waits LZ_BUSY_MS for it
 * sets `dead` (lz_radio_hal.h); everything here then returns at once until revive().
 */
#pragma once
#include "lz_radio_hal.h"

#define LZ_WARM_US    6000         /* TCXO start: 5 ms */
#define LZ_SPI_SLOW   2000000u     /* RadioLib's clock */
#define LZ_SPI_FAST   8000000u     /* the chip allows 16 MHz */

/* chip commands for one profile, worked out in advance */
typedef struct {
    uint8_t  frf[4], mod[4], sync[2];
    bool     bw500;
    uint16_t preamble;
    uint32_t sniff_us;                  /* listening window */
    uint32_t hdr_us;                    /* longest preamble sighting -> valid header */
    uint32_t pkt_us;                    /* longest header -> end of packet */
} hop_rf_t;

class LzRadio : public SX1262 {
public:
    LzRadio(LzRadioHal *h, uint32_t cs, uint32_t irq, uint32_t rst, uint32_t busy)
        : SX1262(new Module(h, cs, irq, rst, busy)), dead(h->dead), asleep(h->asleep), m_hal(h) {}

    /* RadioLib calls this before every receive and transmit. Its own version selects the
     * chip before it has the bus, to wake it up (lz_radio_hal.h). Only nap() puts ours to
     * sleep, and wakes it itself. `wake`: ask for it all the same, to be counted. */
    bool wake = false;
    int16_t standby() override
    {
        return SX126x::standby(standbyXOSC ? RADIOLIB_SX126X_STANDBY_XOSC : RADIOLIB_SX126X_STANDBY_RC, wake);
    }

    volatile bool &dead;                /* BUSY never ended: only a hardware reset helps */
    volatile bool &asleep;              /* between two steps of nap(): it takes no commands, and that is no fault */
    volatile bool napping = false;      /* from the first step of a nap to the last */
    uint32_t      clock = LZ_SPI_SLOW;
    uint32_t      got_us = 0;           /* when the last retune got the bus */
    uint8_t       fetchAt = 0;          /* where the last packet began in the chip's buffer */
    uint32_t      slowed = 0;           /* transfer errors that made us leave the fast clock */

    /* wait until the chip takes commands; false = it does not */
    bool ready(void)
    {
        while(!dead && !asleep && m_hal->digitalRead(getMod()->getGpio()) != LOW) {}
        return !dead && !asleep;
    }
    void revive(void) { m_hal->revive(); napping = standbyXOSC = false; clock = LZ_SPI_SLOW; }

    /* stay on the crystal in standby, also after a transmit */
    void enterHop(void)
    {
        standbyXOSC = true;
        open();
        put(RADIOLIB_SX126X_CMD_SET_STANDBY, RADIOLIB_SX126X_STANDBY_XOSC);
        put(RADIOLIB_SX126X_CMD_SET_RX_TX_FALLBACK_MODE, RADIOLIB_SX126X_RX_TX_FALLBACK_MODE_STDBY_XOSC);
        put(RADIOLIB_SX126X_CMD_SET_BUFFER_BASE_ADDRESS, 0, 0);
        close();
    }
    void leaveHop(void)
    {
        standbyXOSC = false;
        clock = LZ_SPI_SLOW;            /* RadioLib does not check what it reads */
        open();
        put(RADIOLIB_SX126X_CMD_SET_STANDBY, RADIOLIB_SX126X_STANDBY_RC);
        put(RADIOLIB_SX126X_CMD_SET_RX_TX_FALLBACK_MODE, RADIOLIB_SX126X_RX_TX_FALLBACK_MODE_STDBY_RC);
        close();
    }

    /* Something read back wrong, or the chip did not do as told: the wires may not
     * carry the fast clock (any more, or while the display uses them). Slow until the
     * next setup; for good after three proven errors. true = it was fast. */
    bool goSlow(bool proven = true)
    {
        if(clock == LZ_SPI_SLOW) return false;
        clock = LZ_SPI_SLOW;
        slowed += proven;
        return true;
    }

    /* Try the fast clock on the chip's buffer; keep the slow one if a single bit is
     * wrong. In standby only. Good once is no proof on a shared bus, so every packet
     * is read twice, every frame to send is read back, and see goSlow(). */
    void pickClock(void)
    {
        if(slowed >= 3) return;
        clock = LZ_SPI_FAST;
        for(int k = 0; k < 8 && clock == LZ_SPI_FAST; k++) {
            open();
            uint8_t *b = raw();
            b[0] = RADIOLIB_SX126X_CMD_WRITE_BUFFER; b[1] = 0;
            for(int i = 0; i < 64; i++) b[2 + i] = pattern(k, i);
            xfer(66);
            b[0] = RADIOLIB_SX126X_CMD_READ_BUFFER; b[1] = 0;
            memset(b + 2, 0, 65);
            xfer(67);
            for(int i = 0; i < 64; i++) if(b[3 + i] != pattern(k, i)) clock = LZ_SPI_SLOW;
            close();
        }
    }

    /* Get the bus for a retune. false (and no bus) = an event is waiting, so the
     * radio must not leave yet. */
    bool grab(void)
    {
        open();
        got_us = micros();
        if(digitalRead(getMod()->getIrq()) == LOW) return true;
        close();
        return false;
    }
    void release(void) { close(); }

    /* Reset the receiver's gain control: it can stick at a low gain, and only sleep
     * clears that (found by Meshtastic). Warm sleep, full calibration, then put back
     * the registers that sleep or calibration may have cleared: current limit, receive
     * gain, PA clamping, IQ, sensitivity patch. Call it with step 0, 1, 2 ... from
     * standby or receive; returns the us to wait before the next step, 0 = done: then
     * napGood() tells whether the chip is all right. It is then in crystal standby and
     * must be tuned again. Whoever drives the radio must leave it alone between the
     * steps; other tasks can only get at it with reg(), which looks first. */
    uint32_t nap(int step)
    {
        static const uint16_t R[5] = { RADIOLIB_SX126X_REG_OCP_CONFIGURATION, RADIOLIB_SX126X_REG_RX_GAIN,
                                       RADIOLIB_SX126X_REG_TX_CLAMP_CONFIG, RADIOLIB_SX126X_REG_IQ_CONFIG, 0x08B5 };
        uint32_t wait = 0;
        m_hal->take(SPISettings(LZ_SPI_SLOW, MSBFIRST, SPI_MODE0));      /* these settings must be right */
        switch(step) {
            case 0:
                napOk = false;
                napping = true;
                for(int i = 0; i < 5; i++) _keep[i] = peek(R[i]);
                put(RADIOLIB_SX126X_CMD_SET_STANDBY, RADIOLIB_SX126X_STANDBY_RC);
                put(RADIOLIB_SX126X_CMD_CLEAR_DEVICE_ERRORS, 0, 0);
                put(RADIOLIB_SX126X_CMD_SET_SLEEP, RADIOLIB_SX126X_SLEEP_START_WARM);
                asleep = true;
                wait = 1000;                            /* 500 us to save its settings */
                break;
            case 1:
                raw()[0] = RADIOLIB_SX126X_CMD_GET_STATUS; raw()[1] = 0;
                m_hal->digitalWrite(getMod()->getCs(), LOW);    /* wakes it; BUSY is high while asleep */
                SPI.transferBytes(raw(), raw(), 2);
                m_hal->digitalWrite(getMod()->getCs(), HIGH);
                delayMicroseconds(1);
                asleep = false;
                put(RADIOLIB_SX126X_CMD_SET_STANDBY, RADIOLIB_SX126X_STANDBY_RC);
                put(RADIOLIB_SX126X_CMD_CALIBRATE, RADIOLIB_SX126X_CALIBRATE_ALL);
                wait = 10000;                           /* 3.5 ms + crystal */
                break;
            case 2:
                put(RADIOLIB_SX126X_CMD_CALIBRATE_IMAGE, RADIOLIB_SX126X_CAL_IMG_902_MHZ_1, RADIOLIB_SX126X_CAL_IMG_902_MHZ_2);
                wait = 6000;
                break;
            case 3:
                for(int i = 0; i < 5; i++) {
                    uint8_t d[3] = { (uint8_t)(R[i] >> 8), (uint8_t)R[i], _keep[i] };
                    putN(RADIOLIB_SX126X_CMD_WRITE_REGISTER, d, 3);
                }
                napOk = true;
                for(int i = 0; i < 5; i++) if(peek(R[i]) != _keep[i]) napOk = false;
                put(RADIOLIB_SX126X_CMD_SET_DIO2_AS_RF_SWITCH_CTRL, RADIOLIB_SX126X_DIO2_AS_RF_SWITCH);
                put(RADIOLIB_SX126X_CMD_SET_STANDBY, RADIOLIB_SX126X_STANDBY_XOSC);
                wait = LZ_WARM_US;
                break;
            default: {                                  /* what went wrong since step 0 */
                uint8_t *b = ask(RADIOLIB_SX126X_CMD_GET_DEVICE_ERRORS, 2);
                napErr = dead ? 0xFFFF : (uint16_t)(b[2] << 8 | b[3]);
                napping = false;
                break;
            }
        }
        close();
        return dead ? 0 : wait;
    }
    /* the chip kept its mode, the registers are back, and calibration, PLL and crystal
     * report no error */
    bool napGood(void) { return !dead && napOk && !napErr && isLora(); }
    bool     napOk = false;
    uint16_t napErr = 0;                /* datasheet table 13-86; 0xFFFF = no answer */

    /* the chip's whole packet buffer as it is now (test: `rf peek`) */
    void peekBuffer(uint8_t *dst)
    {
        open();
        uint8_t *b = raw();
        b[0] = RADIOLIB_SX126X_CMD_READ_BUFFER; b[1] = 0;
        memset(b + 2, 0, 257);
        xfer(259);
        memcpy(dst, b + 3, 256);
        close();
    }

    /* Tune to a profile and listen until told otherwise; every reported event also
     * raises DIO1. Both channels are inside the 902-928 MHz band that begin()
     * calibrated the image filter for. irq != 0 also sets which events to report,
     * needed after a transmit. `held` = after grab(). Returns false if the chip was
     * not listening before (it is now). */
    bool fastRx(const hop_rf_t &f, uint16_t irq, bool held)
    {
        if(!held) { open(); got_us = micros(); }
        uint8_t *b = raw();
        b[0] = RADIOLIB_SX126X_CMD_SET_STANDBY; b[1] = RADIOLIB_SX126X_STANDBY_XOSC;
        bool rx = xfer(2) && (b[1] & 0x70) == RADIOLIB_SX126X_STATUS_MODE_RX;     /* status from before the command */
        putN(RADIOLIB_SX126X_CMD_SET_RF_FREQUENCY, f.frf, 4);
        putN(RADIOLIB_SX126X_CMD_SET_MODULATION_PARAMS, f.mod, 4);
        packetParams(f, 0xFF);                          /* longest packet to accept */
        uint8_t s[4] = { RADIOLIB_SX126X_REG_LORA_SYNC_WORD_MSB >> 8, RADIOLIB_SX126X_REG_LORA_SYNC_WORD_MSB & 0xFF,
                         f.sync[0], f.sync[1] };
        putN(RADIOLIB_SX126X_CMD_WRITE_REGISTER, s, 4);
        if(irq) irqParams(irq);
        put(RADIOLIB_SX126X_CMD_CLEAR_IRQ_STATUS, 0xFF, 0xFF);
        uint8_t inf[3] = { 0xFF, 0xFF, 0xFF };
        putN(RADIOLIB_SX126X_CMD_SET_RX, inf, 3);
        close();
        return rx;
    }

    /* does the chip hold what the last retune wrote? */
    bool tuned(const hop_rf_t &f)
    {
        open();
        uint8_t a = peek(RADIOLIB_SX126X_REG_LORA_SYNC_WORD_MSB), b = peek(RADIOLIB_SX126X_REG_LORA_SYNC_WORD_MSB + 1);
        close();
        return !dead && a == f.sync[0] && b == f.sync[1];
    }

    /* Listen for LoRa symbols, preamble or not, on the tuned profile: about 2.5
     * symbols long. DIO1 rises when it is done, and CAD_DETECTED tells the result. The
     * chip then drops to RC standby, whatever the fallback mode: call warmUp() and
     * wait LZ_WARM_US before the next command. Thresholds as RadioLib and so stock
     * Meshtastic (Semtech AN1200.48). */
    void cadStart(const hop_rf_t &f)
    {
        static const uint8_t peak[6] = { 22, 22, 24, 25, 26, 30 };      /* SF7..12 */
        int sf = f.mod[0] < 7 ? 7 : f.mod[0];
        uint8_t c[7] = { RADIOLIB_SX126X_CAD_ON_2_SYMB, peak[sf - 7], RADIOLIB_SX126X_CAD_PARAM_DET_MIN,
                         RADIOLIB_SX126X_CAD_GOTO_STDBY, 0, 0, 0 };
        open();
        put(RADIOLIB_SX126X_CMD_SET_STANDBY, RADIOLIB_SX126X_STANDBY_XOSC);
        irqParams(RADIOLIB_SX126X_IRQ_CAD_DONE | RADIOLIB_SX126X_IRQ_CAD_DETECTED);
        put(RADIOLIB_SX126X_CMD_CLEAR_IRQ_STATUS, 0xFF, 0xFF);
        putN(RADIOLIB_SX126X_CMD_SET_CAD_PARAMS, c, 7);
        put(RADIOLIB_SX126X_CMD_SET_CAD);
        close();
    }
    /* start the crystal; returns at once */
    void warmUp(void)
    {
        open();
        put(RADIOLIB_SX126X_CMD_SET_STANDBY, RADIOLIB_SX126X_STANDBY_XOSC);
        close();
    }

    /* Send on the profile that is tuned now; DIO1 rises when it is done. false = not
     * sent: the chip does not answer, does not hold what we wrote to it, or has lost its
     * settings: its buffer works then too, but it would send in FSK mode somewhere else. */
    bool fastTx(const hop_rf_t &f, const uint8_t *data, uint8_t len)
    {
        open();
        put(RADIOLIB_SX126X_CMD_SET_STANDBY, RADIOLIB_SX126X_STANDBY_XOSC);
        packetParams(f, len);
        irqParams(RADIOLIB_SX126X_IRQ_TX_DONE);
        put(RADIOLIB_SX126X_CMD_CLEAR_IRQ_STATUS, 0xFF, 0xFF);
        bool right = false;
        for(int k = 0; k < 4 && !dead; k++) {
            put(RADIOLIB_SX126X_CMD_SET_BUFFER_BASE_ADDRESS, 0, 0);      /* it sends from there, not from where we write */
            uint8_t *b = raw();
            b[0] = RADIOLIB_SX126X_CMD_WRITE_BUFFER; b[1] = 0;
            memcpy(b + 2, data, len);
            xfer(2 + len);
            b[0] = RADIOLIB_SX126X_CMD_READ_BUFFER; b[1] = 0;
            memset(b + 2, 0, len + 1);
            right = xfer(3 + len) && memcmp(b + 3, data, len) == 0;
            if(right) break;
            goSlow();
            close(); open();                            /* once more, slower */
            put(RADIOLIB_SX126X_CMD_SET_STANDBY, RADIOLIB_SX126X_STANDBY_XOSC);
            packetParams(f, len);
            irqParams(RADIOLIB_SX126X_IRQ_TX_DONE);
            put(RADIOLIB_SX126X_CMD_CLEAR_IRQ_STATUS, 0xFF, 0xFF);
        }
        if(!right) { close(); return false; }
        /* datasheet 15.1: modulation quality with 500 kHz bandwidth */
        uint8_t s = peek(RADIOLIB_SX126X_REG_SENSITIVITY_CONFIG);
        uint8_t w[3] = { RADIOLIB_SX126X_REG_SENSITIVITY_CONFIG >> 8, RADIOLIB_SX126X_REG_SENSITIVITY_CONFIG & 0xFF,
                         (uint8_t)(f.bw500 ? s & 0xFB : s | 0x04) };
        putN(RADIOLIB_SX126X_CMD_WRITE_REGISTER, w, 3);
        if(ask(RADIOLIB_SX126X_CMD_GET_PACKET_TYPE, 1)[2] != RADIOLIB_SX126X_PACKET_TYPE_LORA) { close(); return false; }
        uint8_t none[3] = { 0, 0, 0 };
        putN(RADIOLIB_SX126X_CMD_SET_TX, none, 3);
        close();
        return !dead;
    }

    /* the finished packet; returns its length, 0 = nothing usable. The radio's own
     * checksum does not cover the way to us, so read it until two copies agree. */
    int fetch(uint8_t *buf, int cap, float *snr, int16_t *rssi)
    {
        int len = 0, n = -1;
        for(int k = 0; k < 4 && !dead; k++) {
            open();
            uint8_t *b = ask(RADIOLIB_SX126X_CMD_GET_RX_BUFFER_STATUS, 2);      /* length, start in the chip's buffer */
            int m = b[2], at = b[3];
            fetchAt = (uint8_t)at;
            if(m && m <= cap) {
                b[0] = RADIOLIB_SX126X_CMD_READ_BUFFER; b[1] = (uint8_t)at;
                memset(b + 2, 0, m + 1);
                xfer(3 + m);
            }
            bool same = m == n && (m == 0 || m > cap || memcmp(buf, b + 3, m) == 0);
            if(same) len = m <= cap ? m : 0;
            else if(m && m <= cap) memcpy(buf, b + 3, m);
            n = m;
            if(same) {
                b = ask(RADIOLIB_SX126X_CMD_GET_PACKET_STATUS, 3);              /* RSSI, SNR, RSSI of the signal */
                *snr = (int8_t)b[3] / 4.0f;
                *rssi = (int16_t)(-(int)b[4] / 2);
            }
            close();
            if(same) break;
            if(k) goSlow();                             /* the second copy differs from the first */
        }
        return dead ? 0 : len;
    }

    uint16_t irqs(void)
    {
        open();
        uint8_t *b = ask(RADIOLIB_SX126X_CMD_GET_IRQ_STATUS, 2);
        uint16_t v = dead ? 0 : (uint16_t)(b[2] << 8 | b[3]);
        close();
        return v;
    }
    void irqClear(uint16_t mask)
    {
        open();
        put(RADIOLIB_SX126X_CMD_CLEAR_IRQ_STATUS, (uint8_t)(mask >> 8), (uint8_t)mask);
        close();
    }
    /* signal strength on the channel now, dBm */
    float rssiNow(void)
    {
        open();
        float v = rssiHeld();
        close();
        return v;
    }
    float rssiHeld(void)                /* after grab() */
    {
        uint8_t *b = ask(RADIOLIB_SX126X_CMD_GET_RSSI_INST, 1);
        return dead ? 0.0f : b[2] / -2.0f;
    }
    /* is the chip still in receive mode? */
    bool receiving(void)
    {
        open();
        uint8_t *b = ask(RADIOLIB_SX126X_CMD_GET_STATUS, 0);
        bool rx = !dead && (b[1] & 0x70) == RADIOLIB_SX126X_STATUS_MODE_RX;
        close();
        return rx;
    }
    /* false = it lost its settings (a reset puts it in FSK mode) */
    bool isLora(void)
    {
        open();
        uint8_t *b = ask(RADIOLIB_SX126X_CMD_GET_PACKET_TYPE, 1);
        bool l = !dead && b[2] == RADIOLIB_SX126X_PACKET_TYPE_LORA;
        close();
        return l;
    }
    /* does an SX1262 answer at all? */
    bool present(void)
    {
        char v[7] = "";
        open();
        for(int i = 0; i < 6; i++) v[i] = (char)peek(RADIOLIB_SX126X_REG_VERSION_STRING + i);
        close();
        return !dead && strcmp(v, "SX1262") == 0 || !dead && strcmp(v, "SX1261") == 0;
    }
    /* One register. -1 = no answer, or not now: ask again. For any task: a nap of the
     * task that drives the radio can begin while we wait for the bus. */
    int reg(uint16_t addr)
    {
        open();
        int v = napping ? -1 : peek(addr);
        close();
        return dead ? -1 : v;
    }

private:
    LzRadioHal *m_hal;
    uint8_t  _keep[5];
    uint32_t _w[66];                    /* one command with its data; the SPI driver works in words */
    uint8_t *raw(void) { return (uint8_t *)_w; }
    static uint8_t pattern(int k, int i) { return k & 1 ? (uint8_t)(i * 37 + k * 91) : (i & 1 ? 0xAA : 0x55); }

    /* the bus is ours from open() to close() */
    void open(void)  { m_hal->take(SPISettings(clock, MSBFIRST, SPI_MODE0)); }
    void close(void) { m_hal->spiEndTransaction(); }

    /* exchange n bytes of the buffer with the chip */
    bool xfer(int n)
    {
        if(!ready()) return false;
        m_hal->digitalWrite(getMod()->getCs(), LOW);
        SPI.transferBytes(raw(), raw(), n);
        m_hal->digitalWrite(getMod()->getCs(), HIGH);
        delayMicroseconds(1);           /* BUSY takes up to 0.6 us to rise */
        return true;
    }
    /* Not one more put(): a literal 0 is a null pointer too, so put(op, 0, 0) would mean "no
     * parameters". That sent the buffer base command without its addresses, and then every
     * frame of the hopper left from the wrong place in the chip's buffer: nobody heard us. */
    void putN(uint8_t op, const uint8_t *d, int n)
    {
        raw()[0] = op;
        if(n) memcpy(raw() + 1, d, n);
        xfer(1 + n);
    }
    void put(uint8_t op)                       { putN(op, NULL, 0); }
    void put(uint8_t op, uint8_t a)            { putN(op, &a, 1); }
    void put(uint8_t op, uint8_t a, uint8_t b) { uint8_t d[2] = { a, b }; putN(op, d, 2); }
    /* read command: the status comes at [1], n bytes of answer from [2] */
    uint8_t *ask(uint8_t op, int n)
    {
        memset(raw(), 0, 2 + n);
        raw()[0] = op;
        xfer(2 + n);
        return raw();
    }
    uint8_t peek(uint16_t addr)
    {
        uint8_t *b = raw();
        b[0] = RADIOLIB_SX126X_CMD_READ_REGISTER; b[1] = (uint8_t)(addr >> 8); b[2] = (uint8_t)addr;
        b[3] = b[4] = 0;
        xfer(5);
        return b[4];
    }
    void packetParams(const hop_rf_t &f, uint8_t len)
    {
        uint8_t d[6] = { (uint8_t)(f.preamble >> 8), (uint8_t)f.preamble, RADIOLIB_SX126X_LORA_HEADER_EXPLICIT,
                         len, RADIOLIB_SX126X_LORA_CRC_ON, RADIOLIB_SX126X_LORA_IQ_STANDARD };
        putN(RADIOLIB_SX126X_CMD_SET_PACKET_PARAMS, d, 6);
    }
    void irqParams(uint16_t m)
    {
        uint8_t d[8] = { (uint8_t)(m >> 8), (uint8_t)m, (uint8_t)(m >> 8), (uint8_t)m, 0, 0, 0, 0 };
        putN(RADIOLIB_SX126X_CMD_SET_DIO_IRQ_PARAMS, d, 8);
    }
};
