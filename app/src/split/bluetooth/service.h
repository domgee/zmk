/*
 * Copyright (c) 2025 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zmk/split/transport/types.h>

int zmk_split_transport_peripheral_bt_report_event(
    const struct zmk_split_transport_peripheral_event *ev);

/**
 * @brief Forget the held keys and the states that wait to be sent.
 *
 * Call it on the system work queue only, as the key events.
 */
void zmk_split_transport_peripheral_bt_clear_positions(void);
