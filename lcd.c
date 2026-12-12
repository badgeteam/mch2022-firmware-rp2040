/**
 * Copyright (c) 2022 Nicolai Electronics
 *
 * SPDX-License-Identifier: MIT
 */

#include "lcd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/board.h"
#include "hardware.h"
#include "hardware/clocks.h"
#include "hardware/pwm.h"
#include "pico/stdlib.h"

static uint32_t pwm_set_freq_duty(uint slice_num, uint chan, uint32_t freq, uint8_t duty) {
    uint64_t clock = clock_get_hz(clk_sys);
    // Smallest clock divider (in 1/16 steps) that makes one PWM period fit in at most 65535 counts. The period
    // is then wrap + 1 counts with wrap + 1 <= 65535, so a level of wrap + 1 (always high) still fits in 16 bits.
    uint64_t period16  = clock * 16;
    uint64_t steps     = (uint64_t) freq * 65535;
    uint64_t divider16 = (period16 + steps - 1) / steps;
    if (divider16 < 16) {
        divider16 = 16;
    }
    uint32_t wrap = (uint32_t) (period16 / divider16 / freq) - 1;
    pwm_set_clkdiv_int_frac(slice_num, (uint8_t) (divider16 / 16), (uint8_t) (divider16 & 0xF));
    pwm_set_wrap(slice_num, (uint16_t) wrap);
    pwm_set_chan_level(slice_num, chan, (uint16_t) ((wrap + 1) * duty / 255));  // 255 is fully on
    return wrap;
}

void lcd_init() {
    gpio_init(LCD_BACKLIGHT_PIN);
    gpio_set_dir(LCD_BACKLIGHT_PIN, true);
    gpio_put(LCD_BACKLIGHT_PIN, false);
    gpio_set_function(LCD_BACKLIGHT_PIN, GPIO_FUNC_PWM);
    uint slice_num = pwm_gpio_to_slice_num(LCD_BACKLIGHT_PIN);
    uint chan      = pwm_gpio_to_channel(LCD_BACKLIGHT_PIN);
    pwm_set_freq_duty(slice_num, chan, 200, 0);
    pwm_set_enabled(slice_num, true);
    lcd_backlight(255);
}

void lcd_backlight(uint8_t value) {
    uint slice_num = pwm_gpio_to_slice_num(LCD_BACKLIGHT_PIN);
    uint chan      = pwm_gpio_to_channel(LCD_BACKLIGHT_PIN);
    pwm_set_freq_duty(slice_num, chan, 200, value);
}
