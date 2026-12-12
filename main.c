/**
 * Copyright (c) 2022 Nicolai Electronics
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/board_api.h"
#include "hardware.h"
#include "hardware/adc.h"
#include "hardware/irq.h"
#include "hardware/pwm.h"
#include "hardware/structs/watchdog.h"
#include "hardware/uart.h"
#include "hardware/watchdog.h"
#include "i2c_peripheral.h"
#include "lcd.h"
#include "nec_transmit.h"
#include "pico/bootrom.h"
#include "pico/stdlib.h"
#include "tusb.h"
#include "uart_task.h"
#include "usb_descriptors.h"
#include "webusb_task.h"
#include "ws2812.h"

// The main loop normally takes well under a millisecond. The longest legitimate wait is a blocking
// write to the IR transmitter's PIO FIFO, which lasts at most one IR frame (about 110 ms).
#define WATCHDOG_TIMEOUT_MS 1000

#ifdef PICO_PANIC_FUNCTION
#define CRASH_INDICATION_MAGIC 0xFA174200

void __attribute__((noreturn)) __printflike(1, 0) custom_panic(__unused const char *fmt, ...) {
    hw_clear_bits(&watchdog_hw->ctrl, WATCHDOG_CTRL_ENABLE_BITS);
    watchdog_hw->scratch[5] = CRASH_INDICATION_MAGIC;
    watchdog_hw->scratch[6] = ~CRASH_INDICATION_MAGIC;
    watchdog_reboot(0, 0, 0);
    while (1) {
        tight_loop_contents();
        asm("");
    }
}

// Must be called before the watchdog is enabled
static void check_crashed(void) {
    bool crashed = (watchdog_hw->scratch[5] == CRASH_INDICATION_MAGIC) && (watchdog_hw->scratch[6] == ~CRASH_INDICATION_MAGIC);
    if (crashed) {
        // Report the crash once, a later watchdog reboot should not report it again
        watchdog_hw->scratch[5] = 0;
        watchdog_hw->scratch[6] = 0;
    }
    crashed |= watchdog_enable_caused_reboot();  // The firmware hung and the watchdog reset it
    i2c_set_crash_debug_state(crashed, false);
}
#else  // Debug firmware has the default panic handler to allow for debugging
static void check_crashed(void) { i2c_set_crash_debug_state(watchdog_enable_caused_reboot(), true); }
#endif

int main(void) {
    board_init();

    // Start the USB device stack on the configured root hub port
    tusb_rhport_init_t dev_init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO};
    tusb_init(BOARD_TUD_RHPORT, &dev_init);

    setup_uart();

    gpio_init(BATT_CHRG_PIN);
    gpio_set_dir(BATT_CHRG_PIN, false);

    adc_init();
    adc_gpio_init(ANALOG_VBAT_PIN);
    adc_gpio_init(ANALOG_VUSB_PIN);

    int ir_statemachine = nec_tx_init(IR_PIO, IR_PIN);  // Panics on failure

    lcd_init();

    setup_i2c_registers(ir_statemachine);
    check_crashed();  // Populate the crash & debug state register
    setup_i2c_peripheral(I2C_SYSTEM, I2C_SYSTEM_SDA_PIN, I2C_SYSTEM_SCL_PIN, 0x17, 400000, i2c_slave_handler);
    esp32_reset(false);  // Reset ESP32 to normal mode

    ws2812_setup();

    // Resets the RP2040 if the main loop stops running. Paused while a debugger has the CPU halted.
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);

    while (1) {
        watchdog_update();
        tud_task();
        uart_task();
        i2c_task();
        webusb_task();
    }

    return 0;
}

// Invoked when device is mounted
void tud_mount_cb(void) {
    webusb_reset_status();  // A new host session, the WebUSB state of the previous one is no longer valid
    i2c_usb_set_mounted(true);
}

// Invoked when device is unmounted
void tud_umount_cb(void) {
    webusb_reset_status();
    i2c_usb_set_mounted(false);
}

// Invoked when usb bus is suspended
void tud_suspend_cb(bool remote_wakeup_en) { i2c_usb_set_suspended(true, remote_wakeup_en); }

// Invoked when usb bus is resumed
void tud_resume_cb(void) { i2c_usb_set_suspended(false, false); }
