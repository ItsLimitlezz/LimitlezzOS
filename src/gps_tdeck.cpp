/** The serial port of the GPS: the T-Deck Plus has it on these pins, the T-Deck its Grove port.
 * The driver of the ESP-IDF directly: Arduino's Serial1 on top of it is another 5 KB. */
#ifdef LZ_TARGET_TDECK
#include <driver/uart.h>
#include <driver/gpio.h>
#include "services/gps.h"

static constexpr uart_port_t PORT = UART_NUM_1;
static constexpr int RX_PIN = 44, TX_PIN = 43;
static bool g_open;

extern "C" bool lz_gps_port_open(uint32_t baud)
{
    if(g_open) return uart_set_baudrate(PORT, baud) == ESP_OK && uart_flush_input(PORT) == ESP_OK;
    uart_config_t c = {};
    c.baud_rate = (int)baud;
    c.data_bits = UART_DATA_8_BITS;
    c.parity = UART_PARITY_DISABLE;
    c.stop_bits = UART_STOP_BITS_1;
    c.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    c.source_clk = UART_SCLK_XTAL;                    /* stays the same when the CPU slows down */
    if(uart_driver_install(PORT, 1024, 0, 0, NULL, 0) != ESP_OK) return false;     /* 90 ms at the highest speed */
    g_open = uart_param_config(PORT, &c) == ESP_OK && uart_set_pin(PORT, TX_PIN, RX_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) == ESP_OK;
    if(!g_open) uart_driver_delete(PORT);
    return g_open;
}

extern "C" int lz_gps_port_read(uint8_t *buf, int cap)
{
    size_t there = 0;
    if(!g_open || uart_get_buffered_data_len(PORT, &there) != ESP_OK || !there) return 0;
    int n = uart_read_bytes(PORT, buf, there < (size_t)cap ? there : (size_t)cap, 0);          /* does not wait */
    return n > 0 ? n : 0;
}

extern "C" void lz_gps_port_write(const uint8_t *data, int n)
{
    if(g_open) uart_tx_chars(PORT, (const char *)data, (uint32_t)n);     /* into the 128 byte FIFO, does not wait */
}

extern "C" void lz_gps_port_close(void)
{
    if(!g_open) return;
    uart_driver_delete(PORT);
    gpio_reset_pin((gpio_num_t)TX_PIN);
    gpio_reset_pin((gpio_num_t)RX_PIN);
    g_open = false;
}
#endif
