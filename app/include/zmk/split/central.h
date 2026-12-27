/*
 * Copyright (c) 2025 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zephyr/bluetooth/addr.h>
#include <zmk/behavior.h>
#include <zmk/split/transport/central.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)

#include <zmk/ble.h>
#define BLE_PERIPHERAL_COUNT ZMK_SPLIT_BLE_PERIPHERAL_COUNT

#else

#define BLE_PERIPHERAL_COUNT 0

#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED)
#define WIRED_PERIPHERAL_COUNT 1
#else
#define WIRED_PERIPHERAL_COUNT 0
#endif

#define ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT MAX(BLE_PERIPHERAL_COUNT, WIRED_PERIPHERAL_COUNT)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_HID_INDICATORS)
#include <zmk/hid_indicators_types.h>
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_HID_INDICATORS)

int zmk_split_central_invoke_behavior(uint8_t source, struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event, bool state);

/**
 * @brief Whether the peripheral can run behaviors now, over the transport in use.
 */
bool zmk_split_central_peripheral_connected(uint8_t source);

/**
 * @brief Release the keys held on a peripheral that was just told to restart.
 *
 * Call it on the system work queue, right after the command was sent.
 */
void zmk_split_central_peripheral_restarting(uint8_t source);

const struct zmk_split_transport_central *zmk_split_central_get_active_transport(void);

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED)

bool zmk_split_wired_is_selected(void);

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_HID_INDICATORS)

int zmk_split_central_update_hid_indicator(zmk_hid_indicators_t indicators);

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_HID_INDICATORS)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)

int zmk_split_central_get_peripheral_battery_level(uint8_t source, uint8_t *level);

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)

/**
 * @brief Get the level that a peripheral reported over the transport in use, since it connected.
 *
 * @retval -ENODATA if it reported none, also when it is not connected.
 */
int zmk_split_central_get_known_peripheral_battery_level(uint8_t source, uint8_t *level);

/**
 * @brief Forget the level of a peripheral that is gone. Can be called from any context.
 */
void zmk_split_central_forget_peripheral_battery_level(uint8_t source);

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
