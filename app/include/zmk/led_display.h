/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <zmk/endpoints_types.h>
#include <zmk/keymap.h>

/*
 * The half that runs the keymap decides what the LEDs of both halves show. Its state belongs to the
 * key thread. Other threads only ask for a new decision.
 */

enum zmk_led_activity {
    ZMK_LED_ACTIVITY_KEY_PRESS,
    ZMK_LED_ACTIVITY_KEY_RELEASE,
    /** A touchpad or a sensor */
    ZMK_LED_ACTIVITY_POINTER,
};

/**
 * @brief Work out again what the LEDs show, on the key thread. Can be called from any context, and
 *        several calls give one run.
 */
void zmk_led_display_request(void);

/**
 * @brief Note a use of the keyboard, which turns LEDs back on that the timeout turned off. Runs on
 *        the key thread, before anything handles the event.
 *
 * @param position Key position of a press, as the key matrix reports it.
 * @param timestamp Time stamp of the event of a press.
 */
void zmk_led_display_note_activity(enum zmk_led_activity kind, uint32_t position,
                                   int64_t timestamp);

/**
 * @brief Show the battery level of a half while the key is held. Runs on the key thread.
 *
 * @param half 0 for the half that runs the keymap, 1 for the peripheral.
 * @param position Position of the binding event, which the release has too.
 * @param timestamp Time stamp of the binding event, which is the one of the key press it came from.
 */
void zmk_led_display_battery_key_pressed(uint8_t half, uint32_t position, int64_t timestamp);

void zmk_led_display_battery_key_released(uint32_t position);

/**
 * @brief Show a layer over the default layer, also while the LEDs are off, or end that. Runs on the
 *        key thread.
 *
 * @param transport Transport of the Studio client that asks.
 * @param client The client, see zmk_rpc_get_request_client. The preview ends when it is gone.
 *
 * @retval -ENOENT if no layer in the order has the id.
 * @retval -ENOTCONN if the client is gone. Nothing changed.
 */
int zmk_led_display_set_preview(bool active, zmk_keymap_layer_id_t layer_id,
                                enum zmk_transport transport, uint32_t client);

/**
 * @brief Check whether the client of a preview is still there. Can be called from any context.
 */
void zmk_led_display_preview_client_changed(void);

#if IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)

bool zmk_led_display_test_is_timeout_pending(void);

#endif // IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)
