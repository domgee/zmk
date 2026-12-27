/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdint.h>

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
