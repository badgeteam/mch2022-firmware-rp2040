#include "ws2812.h"

#include <stdio.h>
#include <stdlib.h>

#include "hardware.h"
#include "hardware/clocks.h"
#include "hardware/pio.h"
#include "pico/stdlib.h"
#include "ws2812.pio.h"

#define WS2812_SM 0

static uint pio_offset = 0;
static bool enabled    = false;

void ws2812_setup() { pio_offset = pio_add_program(WS2812_PIO, &ws2812_program); }

void ws2812_enable(bool rgbw) {
    ws2812_program_init(WS2812_PIO, WS2812_SM, pio_offset, SAO_IO0_PIN, 800000, rgbw);
    enabled = true;
}

void ws2812_disable() {
    pio_sm_set_enabled(WS2812_PIO, WS2812_SM, false);
    enabled = false;
}

void ws2812_put(uint32_t data) {
    // A disabled state machine never drains its FIFO, so a blocking put would hang the firmware
    if (!enabled) {
        return;
    }
    pio_sm_put_blocking(WS2812_PIO, WS2812_SM, data);
}
