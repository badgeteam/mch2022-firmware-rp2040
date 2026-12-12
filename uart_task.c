/*
 * Copyright (c) 2022 Nicolai Electronics
 *
 * SPDX-License-Identifier: MIT
 */

#include "uart_task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/board.h"
#include "hardware.h"
#include "hardware/irq.h"
#include "hardware/uart.h"
#include "i2c_peripheral.h"
#include "pico/binary_info.h"
#include "pico/stdio/driver.h"
#include "pico/stdlib.h"
#include "pico/time.h"
#include "pico/types.h"
#include "tusb.h"
#include "usb_descriptors.h"
#include "webusb_task.h"

#define ESP32_RESET_PULSE_MS            1      // Time the EN line of the ESP32 is held low
#define ESP32_BOOT_PIN_HOLD_MS          50     // Time the boot pin is held low after EN is released (same as esptool)
#define ESP32_RESET_SEQUENCE_TIMEOUT_MS 10000  // Partial DTR/RTS reset sequences that do not progress for this long are discarded

#define UART_RX_BUFFER_SIZE 4096  // Must be a power of two
#define UART_TX_BUFFER_SIZE 64

// Data received from a UART, filled by the UART interrupt handler and emptied by the main loop
typedef struct {
    uint8_t           data[UART_RX_BUFFER_SIZE];
    volatile uint32_t head;  // Only written by the interrupt handler
    volatile uint32_t tail;  // Only written by the main loop
} uart_rx_buffer_t;

// Data received from USB that has not been written to the UART yet
typedef struct {
    uint8_t  data[UART_TX_BUFFER_SIZE];
    uint32_t length;
    uint32_t position;
} uart_tx_buffer_t;

typedef struct {
    uart_inst_t*     uart;
    uint8_t          cdc_itf;
    uint8_t          webusb_idx;
    uart_rx_buffer_t rx;
    uart_tx_buffer_t tx;
} uart_bridge_t;

static uart_bridge_t bridges[2];  // Indexed by USB_CDC_ESP32 and USB_CDC_FPGA

static bool            esp32_reset_active = false;  // True while the EN line of the ESP32 is held low
static absolute_time_t esp32_reset_timeout;
static bool            esp32_boot_pin_release_pending = false;  // True while the boot pin is held low after a reset into download mode
static absolute_time_t esp32_boot_pin_release_timeout;

static uint8_t         esp32_reset_state     = 0;
static uint8_t         esp32_reset_app_state = 0;
static absolute_time_t esp32_reset_state_timeout;
static absolute_time_t esp32_reset_app_state_timeout;
static bool            prev_dtr = false;
static bool            prev_rts = false;

static bool fpga_loopback_active = false;

static cdc_line_coding_t current_line_coding[2];
static cdc_line_coding_t cdc_requested_line_coding[2];
static cdc_line_coding_t webusb_requested_line_coding[2];
static cdc_line_coding_t fpga_loopback_requested_line_coding;

static void __not_in_flash_func(uart_rx_irq_handler)(uart_bridge_t* bridge) {
    uart_hw_t*        hw     = uart_get_hw(bridge->uart);
    uart_rx_buffer_t* buffer = &bridge->rx;
    while (!(hw->fr & UART_UARTFR_RXFE_BITS)) {
        uint8_t  value = (uint8_t) hw->dr;
        uint32_t head  = buffer->head;
        uint32_t next  = (head + 1) & (UART_RX_BUFFER_SIZE - 1);
        if (next == buffer->tail) {
            continue;  // Buffer full, drop the byte
        }
        buffer->data[head] = value;
        __compiler_memory_barrier();  // Store the data before making it available
        buffer->head = next;
    }
}

void __not_in_flash_func(on_esp32_uart_rx)(void) { uart_rx_irq_handler(&bridges[USB_CDC_ESP32]); }

void __not_in_flash_func(on_fpga_uart_rx)(void) { uart_rx_irq_handler(&bridges[USB_CDC_FPGA]); }

static uint32_t uart_rx_buffer_read(uart_rx_buffer_t* buffer, uint8_t* destination, uint32_t max_length) {
    uint32_t head = buffer->head;
    uint32_t tail = buffer->tail;
    __compiler_memory_barrier();  // Read the data only after reading head
    uint32_t length = 0;
    while ((tail != head) && (length < max_length)) {
        destination[length++] = buffer->data[tail];
        tail                  = (tail + 1) & (UART_RX_BUFFER_SIZE - 1);
    }
    __compiler_memory_barrier();  // Release the space only after the data has been read
    buffer->tail = tail;
    return length;
}

static void setup_uart_bridge(uint8_t cdc_itf, uart_inst_t* uart, uint8_t webusb_idx, irq_handler_t rx_handler) {
    uart_bridge_t* bridge = &bridges[cdc_itf];
    bridge->uart          = uart;
    bridge->cdc_itf       = cdc_itf;
    bridge->webusb_idx    = webusb_idx;

    irq_set_exclusive_handler(UART_IRQ_NUM(uart), rx_handler);
    irq_set_enabled(UART_IRQ_NUM(uart), true);
    uart_set_irqs_enabled(uart, true, false);
}

void setup_uart() {
    gpio_init(ESP32_BL_PIN);
    gpio_set_dir(ESP32_BL_PIN, false);
    gpio_put(ESP32_BL_PIN, false);

    gpio_init(ESP32_EN_PIN);
    gpio_set_dir(ESP32_EN_PIN, true);
    gpio_put(ESP32_EN_PIN, false);

    // Note: the stop_bits field uses the CDC encoding, 0 means 1 stop bit

    uart_init(UART_ESP32, 115200);
    gpio_set_function(UART_ESP32_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(UART_ESP32_RX_PIN, GPIO_FUNC_UART);
    uart_set_format(UART_ESP32, 8, 1, UART_PARITY_NONE);

    current_line_coding[0].bit_rate  = 115200;
    current_line_coding[0].data_bits = 8;
    current_line_coding[0].parity    = 0;
    current_line_coding[0].stop_bits = 0;
    memcpy(&cdc_requested_line_coding[0], &current_line_coding[0], sizeof(cdc_line_coding_t));
    memcpy(&webusb_requested_line_coding[0], &current_line_coding[0], sizeof(cdc_line_coding_t));

    uart_init(UART_FPGA, 115200);
    gpio_set_function(UART_FPGA_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(UART_FPGA_RX_PIN, GPIO_FUNC_UART);
    uart_set_format(UART_FPGA, 8, 1, UART_PARITY_NONE);

    current_line_coding[1].bit_rate  = 115200;
    current_line_coding[1].data_bits = 8;
    current_line_coding[1].parity    = 0;
    current_line_coding[1].stop_bits = 0;
    memcpy(&cdc_requested_line_coding[1], &current_line_coding[1], sizeof(cdc_line_coding_t));
    memcpy(&webusb_requested_line_coding[1], &current_line_coding[1], sizeof(cdc_line_coding_t));

    fpga_loopback_requested_line_coding.bit_rate  = 1000000;
    fpga_loopback_requested_line_coding.data_bits = 8;
    fpga_loopback_requested_line_coding.parity    = 0;
    fpga_loopback_requested_line_coding.stop_bits = 0;

    setup_uart_bridge(USB_CDC_ESP32, UART_ESP32, WEBUSB_IDX_ESP32, on_esp32_uart_rx);
    setup_uart_bridge(USB_CDC_FPGA, UART_FPGA, WEBUSB_IDX_FPGA, on_fpga_uart_rx);
}

uint calc_data_bits(uint requested) {
    uint data_bits;
    switch (requested) {
        case 5:
            data_bits = 5;
            break;
        case 6:
            data_bits = 6;
            break;
        case 7:
            data_bits = 7;
            break;
        case 8:
            data_bits = 8;
            break;
        case 16:
        default:
            data_bits = 8;
            break;  // Not supported
    }
    return data_bits;
}

uint calc_stop_bits(uint requested) {
    uint stop_bits;
    switch (requested) {
        case 0:
            stop_bits = 1;
            break;  // 1 stop bit
        case 2:
            stop_bits = 2;
            break;  // 2 stop bits
        case 1:
        default:
            stop_bits = 1;
            break;  // 1.5 stop bits (not supported)
    }
    return stop_bits;
}

uint calc_parity(uint requested) {
    uart_parity_t parity;
    switch (requested) {
        case 0:
            parity = UART_PARITY_NONE;
            break;
        case 1:
            parity = UART_PARITY_ODD;
            break;
        case 2:
            parity = UART_PARITY_EVEN;
            break;
        case 3:
        case 4:
        default:
            parity = UART_PARITY_NONE;
            break;  // 3: mark, 4: space (not supported)
    }
    return parity;
}

void apply_line_coding(uint8_t itf) {
    uart_inst_t* uart;
    uint8_t      webusb_index;
    if (itf == USB_CDC_ESP32) {
        uart         = UART_ESP32;
        webusb_index = WEBUSB_IDX_ESP32;
    } else if (itf == USB_CDC_FPGA) {
        uart         = UART_FPGA;
        webusb_index = WEBUSB_IDX_FPGA;
    } else {
        return;
    }

    cdc_line_coding_t* target_line_coding;

    if ((itf == USB_CDC_FPGA) && (fpga_loopback_active)) {  // If FPGA loopback is active the loopback settings take priority
        target_line_coding = &fpga_loopback_requested_line_coding;
    } else if (get_webusb_connected(webusb_index)) {  // If WebUSB is connected WebUSB controls the settings
        target_line_coding = &webusb_requested_line_coding[itf];
    } else {  // And if WebUSB is not connected the settings are controlled by the CDC interface
        target_line_coding = &cdc_requested_line_coding[itf];
    }

    bool changed = false;

    if (current_line_coding[itf].bit_rate != target_line_coding->bit_rate) {
        uart_set_baudrate(uart, target_line_coding->bit_rate);
        changed = true;
    }

    if ((current_line_coding[itf].data_bits != target_line_coding->data_bits) || (current_line_coding[itf].stop_bits != target_line_coding->stop_bits) ||
        (current_line_coding[itf].parity != target_line_coding->parity)) {
        uart_set_format(uart, calc_data_bits(target_line_coding->data_bits), calc_stop_bits(target_line_coding->stop_bits),
                        calc_parity(target_line_coding->parity));
        changed = true;
    }

    if (changed) {
        memcpy(&current_line_coding[itf], target_line_coding, sizeof(cdc_line_coding_t));
    }
}

// Get the next block of data from USB for the UART: data from WebUSB is always forwarded,
// data from the CDC interface only while WebUSB is not in use
static bool uart_tx_buffer_fill(uart_bridge_t* bridge) {
    uart_tx_buffer_t* tx = &bridge->tx;
    tx->position         = 0;
    tx->length           = 0;
    if (tud_vendor_n_available(bridge->webusb_idx)) {
        tx->length = tud_vendor_n_read(bridge->webusb_idx, tx->data, sizeof(tx->data));
    } else if (!get_webusb_connected(bridge->webusb_idx) && tud_cdc_n_available(bridge->cdc_itf)) {
        tx->length = tud_cdc_n_read(bridge->cdc_itf, tx->data, sizeof(tx->data));
    }
    return tx->length > 0;
}

// USB to UART. Only as much data is taken from USB as the UART can accept, the rest stays
// in the USB buffers, which makes the host wait instead of the main loop blocking on the UART.
static void uart_bridge_usb_to_uart(uart_bridge_t* bridge, bool accept_usb_data) {
    uart_tx_buffer_t* tx = &bridge->tx;
    while (uart_is_writable(bridge->uart)) {
        if (tx->position >= tx->length) {
            if (!accept_usb_data || !uart_tx_buffer_fill(bridge)) {
                break;
            }
        }
        uart_putc_raw(bridge->uart, (char) tx->data[tx->position++]);
    }
}

static uint32_t min_u32(uint32_t a, uint32_t b) { return (a < b) ? a : b; }

// UART to USB. Data is only taken from the receive buffer when there is room for it in the USB buffer.
static void uart_bridge_uart_to_usb(uart_bridge_t* bridge) {
    uint8_t  buffer[64];
    uint32_t length;
    bool     written = false;

    if (get_webusb_connected(bridge->webusb_idx)) {
        while ((length = uart_rx_buffer_read(&bridge->rx, buffer, min_u32(tud_vendor_n_write_available(bridge->webusb_idx), sizeof(buffer)))) > 0) {
            tud_vendor_n_write(bridge->webusb_idx, buffer, length);
            written = true;
        }
        if (written) {
            tud_vendor_n_write_flush(bridge->webusb_idx);
        }
    } else if (tud_cdc_n_connected(bridge->cdc_itf)) {
        while ((length = uart_rx_buffer_read(&bridge->rx, buffer, min_u32(tud_cdc_n_write_available(bridge->cdc_itf), sizeof(buffer)))) > 0) {
            tud_cdc_n_write(bridge->cdc_itf, buffer, length);
            written = true;
        }
        if (written) {
            tud_cdc_n_write_flush(bridge->cdc_itf);
        }
    } else {
        // No terminal has the port open (DTR not set). TinyUSB lets new data overwrite old data in that
        // case, so pass everything on: a program that does read without setting DTR still gets the data.
        while ((length = uart_rx_buffer_read(&bridge->rx, buffer, sizeof(buffer))) > 0) {
            tud_cdc_n_write(bridge->cdc_itf, buffer, length);
            written = true;
        }
        if (written) {
            tud_cdc_n_write_flush(bridge->cdc_itf);
        }
    }
}

// FPGA loopback test: everything received is sent back, XOR'ed with 0xA5
static void uart_bridge_loopback(uart_bridge_t* bridge) {
    uint8_t value;
    while (uart_is_writable(bridge->uart) && (uart_rx_buffer_read(&bridge->rx, &value, 1) == 1)) {
        uart_putc_raw(bridge->uart, (char) (value ^ 0xa5));
    }
}

void uart_task(void) {
    apply_line_coding(USB_CDC_ESP32);
    apply_line_coding(USB_CDC_FPGA);

    uart_bridge_t* esp32_bridge = &bridges[USB_CDC_ESP32];
    uart_bridge_usb_to_uart(esp32_bridge, true);
    uart_bridge_uart_to_usb(esp32_bridge);

    uart_bridge_t* fpga_bridge = &bridges[USB_CDC_FPGA];
    uart_bridge_usb_to_uart(fpga_bridge, !fpga_loopback_active);
    if (fpga_loopback_active) {
        uart_bridge_loopback(fpga_bridge);
    } else {
        uart_bridge_uart_to_usb(fpga_bridge);
    }

    absolute_time_t now = get_absolute_time();
    if (esp32_reset_active && absolute_time_diff_us(esp32_reset_timeout, now) > 0) {
        gpio_put(ESP32_EN_PIN, true);  // Release the ESP32 from reset
        esp32_reset_active             = false;
        esp32_boot_pin_release_timeout = delayed_by_ms(now, ESP32_BOOT_PIN_HOLD_MS);
    }
    if (!esp32_reset_active && esp32_boot_pin_release_pending && absolute_time_diff_us(esp32_boot_pin_release_timeout, now) > 0) {
        gpio_set_dir(ESP32_BL_PIN, false);  // Input, ext. pull-up high
        esp32_boot_pin_release_pending = false;
    }
}

void tud_cdc_line_coding_cb(uint8_t itf, cdc_line_coding_t const* new_line_coding) {
    if ((itf != USB_CDC_ESP32) && (itf != USB_CDC_FPGA)) {
        return;
    }
    uint32_t bit_rate = cdc_requested_line_coding[itf].bit_rate;
    memcpy(&cdc_requested_line_coding[itf], new_line_coding, sizeof(cdc_line_coding_t));
    if (cdc_requested_line_coding[itf].bit_rate == 0) {
        cdc_requested_line_coding[itf].bit_rate = bit_rate;  // A bit rate of 0 is not valid (it means "hang up"), keep the current one
    }
}

void esp32_reset(bool download_mode) {
    if (esp32_reset_active) return;
    esp32_reset_active = true;
    gpio_put(FPGA_RESET, false);    // Always disable the FPGA if the ESP32 gets reset
    gpio_put(ESP32_EN_PIN, false);  // Disable the ESP32
    if (download_mode) {
        gpio_set_dir(ESP32_BL_PIN, true);  // Output, RP2040 pulls low, released again by uart_task() after the ESP32 has started
        esp32_boot_pin_release_pending = true;
    } else {
        gpio_set_dir(ESP32_BL_PIN, false);  // Input, ext. pull-up high
        esp32_boot_pin_release_pending = false;
    }
    esp32_reset_timeout = delayed_by_ms(get_absolute_time(), ESP32_RESET_PULSE_MS);

    esp32_reset_state     = 0;
    esp32_reset_app_state = 0;
}

void webusb_set_uart_baudrate(uint8_t index, uint32_t baudrate) {
    uint8_t usb_cdcs[] = {USB_CDC_ESP32, USB_CDC_FPGA};
    if (index >= sizeof(usb_cdcs)) return;  // Ignore invalid index
    if (baudrate == 0) return;              // Ignore invalid baudrate
    webusb_requested_line_coding[usb_cdcs[index]].bit_rate = baudrate;
}

void fpga_loopback(bool enable) {
    fpga_loopback_active = enable;
    if (enable) {
        apply_line_coding(USB_CDC_FPGA);
    }
}

void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts) {
    if ((itf == USB_CDC_ESP32) && (!get_webusb_connected(WEBUSB_IDX_ESP32))) {
        bool dtr2 = dtr || prev_dtr;
        bool rts2 = rts || prev_rts;

        // Forget partial reset sequences that stopped progressing, these were not sent by esptool
        absolute_time_t now = get_absolute_time();
        if ((esp32_reset_state != 0) && absolute_time_diff_us(esp32_reset_state_timeout, now) > 0) {
            esp32_reset_state = 0;
        }
        if ((esp32_reset_app_state != 0) && absolute_time_diff_us(esp32_reset_app_state_timeout, now) > 0) {
            esp32_reset_app_state = 0;
        }

        if (!esp32_reset_active) {
            uint8_t previous_reset_state     = esp32_reset_state;
            uint8_t previous_reset_app_state = esp32_reset_app_state;

            if ((esp32_reset_state == 0) && (dtr2) && (rts2)) esp32_reset_state = 1;
            if ((esp32_reset_state == 1) && (dtr2) && (!rts2)) esp32_reset_state = 2;
            if ((esp32_reset_state == 2) && (!dtr2) && (rts2)) esp32_reset_state = 3;
            if ((esp32_reset_state == 3) && (dtr2) && (rts2)) {
                if (i2c_get_reset_allowed()) {
                    esp32_reset(true);
                } else {
                    i2c_set_reset_attempted(true);
                    esp32_reset(false);
                }
            }

            if ((esp32_reset_app_state == 0) && ((!dtr2) && rts2)) esp32_reset_app_state = 1;
            if ((esp32_reset_app_state == 1) && ((!dtr2) && (!rts2))) {
                esp32_reset(false);
            }

            if (esp32_reset_state != previous_reset_state) {
                esp32_reset_state_timeout = delayed_by_ms(now, ESP32_RESET_SEQUENCE_TIMEOUT_MS);
            }
            if (esp32_reset_app_state != previous_reset_app_state) {
                esp32_reset_app_state_timeout = delayed_by_ms(now, ESP32_RESET_SEQUENCE_TIMEOUT_MS);
            }
        }

        prev_dtr = dtr;
        prev_rts = rts;
    }
}
