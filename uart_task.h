#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "hardware.h"

void setup_uart();

// USB CDC serial port
void uart_task(void);

// Hardware serial port (UART receive interrupt handlers)
void on_esp32_uart_rx(void);
void on_fpga_uart_rx(void);

// Stdio via CDC 2
bool stdio_usb_init_cdc2();

// ESP32 control
void esp32_reset(bool download_mode);
void wake_up_esp32();
void send_interrupt_to_esp32();

// FPGA special functions
void fpga_loopback(bool enable);

// WebUSB baudrate control
void webusb_set_uart_baudrate(uint8_t index, uint32_t baudrate);
