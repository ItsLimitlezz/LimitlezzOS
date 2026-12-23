/**
 * SX1262 with a fast profile change, for the network hopper (radio_hop.h).
 *
 * RadioLib's setters cost about 23 SPI transactions, an image calibration and a
 * TCXO restart per profile change (~14 ms). fastRx() sends only what differs, as
 * 9 commands (~1-2 ms), and keeps the TCXO running. It works on the chip only:
 * RadioLib's cached settings are private and go stale, so the ordinary RadioLib
 * calls must be redone (apply_profile) after leaveHop().
 */
#pragma once
#include <RadioLib.h>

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
    explicit LzRadio(Module *m) : SX1262(m) {}

    /* stay on the crystal in standby, also after a transmit */
    void enterHop(void)
    {
        uint8_t fb = RADIOLIB_SX126X_RX_TX_FALLBACK_MODE_STDBY_XOSC;
        standbyXOSC = true;
        standby();
        cmd(RADIOLIB_SX126X_CMD_SET_RX_TX_FALLBACK_MODE, &fb, 1);
    }
    void leaveHop(void)
    {
        uint8_t fb = RADIOLIB_SX126X_RX_TX_FALLBACK_MODE_STDBY_RC;
        standbyXOSC = false;
        standby();
        cmd(RADIOLIB_SX126X_CMD_SET_RX_TX_FALLBACK_MODE, &fb, 1);
    }

    /* tune to a profile and listen until told otherwise; every reported event
     * also raises DIO1. Both channels are inside the 902-928 MHz band that
     * begin() calibrated the image filter for. */
    void fastRx(const hop_rf_t &f, uint16_t irq)
    {
        uint8_t xosc = RADIOLIB_SX126X_STANDBY_XOSC;
        cmd(RADIOLIB_SX126X_CMD_SET_STANDBY, &xosc, 1);
        cmd(RADIOLIB_SX126X_CMD_SET_RF_FREQUENCY, f.frf, 4);
        cmd(RADIOLIB_SX126X_CMD_SET_MODULATION_PARAMS, f.mod, 4);
        packetParams(f, 0xFF);                          /* longest packet to accept */
        uint8_t c[3] = { RADIOLIB_SX126X_CMD_WRITE_REGISTER, RADIOLIB_SX126X_REG_LORA_SYNC_WORD_MSB >> 8,
                         RADIOLIB_SX126X_REG_LORA_SYNC_WORD_MSB & 0xFF };
        getMod()->SPIwriteStream(c, 3, (uint8_t *)f.sync, 2, true, false);
        irqParams(irq);
        uint8_t base[2] = { 0, 0 };
        cmd(RADIOLIB_SX126X_CMD_SET_BUFFER_BASE_ADDRESS, base, 2);
        irqClear(RADIOLIB_SX126X_IRQ_ALL);
        uint8_t inf[3] = { 0xFF, 0xFF, 0xFF };
        cmd(RADIOLIB_SX126X_CMD_SET_RX, inf, 3, false);
    }

    /* send on the profile that is tuned now; DIO1 rises when it is done */
    void fastTx(const hop_rf_t &f, const uint8_t *data, uint8_t len)
    {
        uint8_t xosc = RADIOLIB_SX126X_STANDBY_XOSC;
        cmd(RADIOLIB_SX126X_CMD_SET_STANDBY, &xosc, 1);
        packetParams(f, len);
        irqParams(RADIOLIB_SX126X_IRQ_TX_DONE);
        uint8_t base[2] = { 0, 0 };
        cmd(RADIOLIB_SX126X_CMD_SET_BUFFER_BASE_ADDRESS, base, 2);
        writeBuffer((uint8_t *)data, len);
        irqClear(RADIOLIB_SX126X_IRQ_ALL);
        /* datasheet 15.1: modulation quality with 500 kHz bandwidth */
        uint8_t s = 0;
        readRegister(RADIOLIB_SX126X_REG_SENSITIVITY_CONFIG, &s, 1);
        s = f.bw500 ? s & 0xFB : s | 0x04;
        writeRegister(RADIOLIB_SX126X_REG_SENSITIVITY_CONFIG, &s, 1);
        uint8_t none[3] = { 0, 0, 0 };
        cmd(RADIOLIB_SX126X_CMD_SET_TX, none, 3);
    }

    /* the finished packet; returns its length, 0 = nothing usable */
    int fetch(uint8_t *buf, int cap, float *snr, int16_t *rssi)
    {
        uint8_t st[2] = { 0, 0 };                       /* length, start in the chip's buffer */
        getMod()->SPIreadStream((uint16_t)RADIOLIB_SX126X_CMD_GET_RX_BUFFER_STATUS, st, 2);
        if(!st[0] || st[0] > cap) return 0;
        if(readBuffer(buf, st[0], st[1]) != RADIOLIB_ERR_NONE) return 0;
        uint8_t ps[3] = { 0, 0, 0 };                    /* RSSI, SNR, RSSI of the signal */
        getMod()->SPIreadStream((uint16_t)RADIOLIB_SX126X_CMD_GET_PACKET_STATUS, ps, 3);
        *snr = (int8_t)ps[1] / 4.0f;
        *rssi = (int16_t)(-(int)ps[2] / 2);
        return st[0];
    }

    void irqClear(uint16_t mask)
    {
        uint8_t d[2] = { (uint8_t)(mask >> 8), (uint8_t)mask };
        cmd(RADIOLIB_SX126X_CMD_CLEAR_IRQ_STATUS, d, 2);
    }

    /* is the chip still in receive mode? */
    bool receiving(void)
    {
        uint8_t s = 0;
        getMod()->SPIreadStream((uint16_t)RADIOLIB_SX126X_CMD_GET_STATUS, &s, 1, true, false);
        return (s & 0x70) == RADIOLIB_SX126X_STATUS_MODE_RX;
    }

private:
    /* one command, without RadioLib's extra status read after each write */
    void cmd(uint8_t op, const uint8_t *d, size_t n, bool wait = true)
    {
        getMod()->SPIwriteStream((uint16_t)op, (uint8_t *)d, n, wait, false);
    }
    void packetParams(const hop_rf_t &f, uint8_t len)
    {
        uint8_t d[6] = { (uint8_t)(f.preamble >> 8), (uint8_t)f.preamble, RADIOLIB_SX126X_LORA_HEADER_EXPLICIT,
                         len, RADIOLIB_SX126X_LORA_CRC_ON, RADIOLIB_SX126X_LORA_IQ_STANDARD };
        cmd(RADIOLIB_SX126X_CMD_SET_PACKET_PARAMS, d, 6);
    }
    void irqParams(uint16_t m)
    {
        uint8_t d[8] = { (uint8_t)(m >> 8), (uint8_t)m, (uint8_t)(m >> 8), (uint8_t)m, 0, 0, 0, 0 };
        cmd(RADIOLIB_SX126X_CMD_SET_DIO_IRQ_PARAMS, d, 8);
    }
};
