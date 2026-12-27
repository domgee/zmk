/*
 * Copyright (c) 2021 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

uint8_t zmk_battery_state_of_charge(void);

/**
 * @brief Get whether the level comes from the sensor. Before the first sample it is 0.
 */
bool zmk_battery_has_sample(void);
