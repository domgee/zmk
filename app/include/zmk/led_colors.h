/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/sys/util.h>

#include <zmk/keymap.h>
#include <zmk/matrix.h>
#include <zmk/rgb_underglow.h>

/** Value of a key without a color, and of a battery key background that is off */
#define ZMK_LED_NO_COLOR 0xFF

#define ZMK_LED_DIGIT_COUNT 10

#define ZMK_LED_TIMEOUT_MIN_S 5
#define ZMK_LED_TIMEOUT_MAX_S 3600

// Results of zmk_led_colors_check_options
#define ZMK_LED_INVALID_TIMING BIT(0)
#define ZMK_LED_INVALID_KEYS BIT(1)
#define ZMK_LED_INVALID_PARAMETERS BIT(2)

/**
 * @brief The settings of the LEDs that are not colors of keys. A color is a palette index.
 */
struct zmk_led_options {
    /** Seconds without use until the LEDs turn off, 0 for never */
    uint16_t timeout_s;
    /** The keys that show the digits 0 to 9 of a battery level */
    uint16_t digit_positions[ZMK_LED_DIGIT_COUNT];
    uint8_t tens_color;
    uint8_t ones_color;
    /** For two equal digits */
    uint8_t both_color;
    /** ZMK_LED_NO_COLOR for off */
    uint8_t background_color;
};

/*
 * The colors, the palette and the options belong to the key thread. The functions that change them
 * run there, see zmk_settings_apply. The others run there too, or on a thread that holds the store
 * lock.
 */

/**
 * @brief Get the palette index of each key position of a layer, ZMK_LED_NO_COLOR for a key without
 *        a color.
 *
 * @return ZMK_KEYMAP_LEN values, or NULL for a layer that this firmware lacks.
 */
const uint8_t *zmk_led_colors_get_layer(zmk_keymap_layer_id_t layer_id);

/**
 * @brief Whether any key of a layer in the order has a color.
 */
bool zmk_led_colors_has_colors(void);

/**
 * @brief Whether every value is a palette index or ZMK_LED_NO_COLOR.
 */
bool zmk_led_colors_check_layer(const uint8_t *colors, size_t count);

/**
 * @brief Replace the colors of a layer.
 *
 * @param colors ZMK_KEYMAP_LEN values.
 *
 * @retval -ENOENT if no layer in the order has the id.
 * @retval -EINVAL if a value is no palette index.
 */
int zmk_led_colors_set_layer(zmk_keymap_layer_id_t layer_id, const uint8_t *colors);

/**
 * @brief Take the colors off every key of a layer, also of a layer that is not in the order.
 */
int zmk_led_colors_clear_layer(zmk_keymap_layer_id_t layer_id);

/**
 * @brief Note that a layer was added to or taken out of the order, so the next save writes or drops
 *        its colors.
 */
void zmk_led_colors_layer_changed(zmk_keymap_layer_id_t layer_id);

/**
 * @brief Get the ZMK_LED_PALETTE_COLORS colors of the palette.
 */
const struct zmk_led_rgb *zmk_led_colors_get_palette(void);

int zmk_led_colors_set_palette(const struct zmk_led_rgb *palette);

int zmk_led_colors_reset_palette(void);

const struct zmk_led_options *zmk_led_colors_get_options(void);

/**
 * @brief Get the fields that are out of range, as ZMK_LED_INVALID bits.
 */
uint32_t zmk_led_colors_check_options(const struct zmk_led_options *options);

/**
 * @retval -EINVAL if a field is out of range.
 */
int zmk_led_colors_set_options(const struct zmk_led_options *options);

int zmk_led_colors_reset_options(void);
