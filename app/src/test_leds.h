/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/util.h>

/** Level of a test battery that cannot be read */
#define ZMK_TEST_BATTERY_NO_LEVEL 255

/**
 * @brief Log the power and the bus of the test LED strip and what the renderer still has to do.
 */
void zmk_test_leds_log(void);

/**
 * @brief Show a display as the owner of the LEDs does.
 *
 * @param args The arguments of the command set-led-display.
 */
void zmk_test_leds_set_display(const uint32_t *args);

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)

struct zmk_led_display;

/**
 * @brief Log a display that the owner of the LEDs made for the peripheral half.
 *
 * @param led_count Number of LEDs of that half.
 */
void zmk_test_leds_log_peripheral(const struct zmk_led_display *display, size_t led_count);

/**
 * @brief Log a display that the model of the peripheral half shows, with "shown" in front.
 */
void zmk_test_leds_log_shown(const struct zmk_led_display *display);

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

/**
 * @brief Let the next calls to resume the bus fail.
 */
void zmk_test_leds_fail_bus(uint32_t count);

/**
 * @brief Keep the strip from being suspended, which aborts the sleep of the keyboard.
 */
void zmk_test_leds_block_sleep(bool blocked);

/**
 * @brief Write the saved underglow as after an earlier boot.
 *
 * @param args The arguments of the command put-underglow-state.
 */
void zmk_test_leds_put_state(const uint32_t *args);

/**
 * @brief Set the level that the test battery reports from the next sample on.
 */
void zmk_test_battery_set_level(uint8_t level);
