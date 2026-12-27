/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>

/**
 * @brief Switch the power of a zmk,ext-power-generic device for as long as the caller needs it.
 *
 * Keeps the state that ext_power_enable and ext_power_disable set, which is the one that is saved
 * and returned by ext_power_get. Writes nothing to flash.
 *
 * @retval 0 If successful.
 * @retval Negative errno code if failure.
 */
int zmk_ext_power_generic_set_unsaved(const struct device *dev, bool on);

/**
 * @brief Get whether the power is really on, whoever switched it last.
 */
bool zmk_ext_power_generic_is_on(const struct device *dev);

/**
 * @brief Get the uptime in milliseconds of the last time the power came on, whoever switched it.
 */
int64_t zmk_ext_power_generic_on_since(const struct device *dev);
