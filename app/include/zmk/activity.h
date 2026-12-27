/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdint.h>

enum zmk_activity_state { ZMK_ACTIVITY_ACTIVE, ZMK_ACTIVITY_IDLE, ZMK_ACTIVITY_SLEEP };

enum zmk_activity_state zmk_activity_get_state(void);

/**
 * @brief Get the uptime in ms of the last use of a key, a sensor or a touchpad, which wraps like
 *        k_uptime_get_32.
 */
uint32_t zmk_activity_last_uptime(void);
