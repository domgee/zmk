/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdint.h>

struct zmk_led_display;

/*
 * The model of the peripheral half in the tests. The receiver of the LED display calls these where
 * the peripheral half calls the split and its LEDs.
 */

/**
 * @brief Send an LED status over the emulated cable.
 *
 * @retval -ENOSPC if the test left the model no room for it.
 */
int zmk_test_led_link_send_status(uint16_t generation);

/**
 * @brief Log a display that the receiver hands to the LEDs.
 *
 * @retval -EINVAL if the effect is not a built-in one.
 */
int zmk_test_led_link_show(const struct zmk_led_display *display);

/**
 * @brief Log that the receiver asks for the low battery warning.
 */
void zmk_test_led_link_warn(void);
