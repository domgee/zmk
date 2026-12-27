/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

struct zmk_led_hsb {
    uint16_t h;
    uint8_t s;
    uint8_t b;
};

int zmk_rgb_underglow_toggle(void);
int zmk_rgb_underglow_calc_toggle(bool *turn_on);
int zmk_rgb_underglow_get_state(bool *state);
int zmk_rgb_underglow_on(void);
int zmk_rgb_underglow_off(void);
int zmk_rgb_underglow_cycle_effect(int direction);
int zmk_rgb_underglow_calc_effect(int direction);
int zmk_rgb_underglow_select_effect(int effect);
struct zmk_led_hsb zmk_rgb_underglow_calc_hue(int direction);
struct zmk_led_hsb zmk_rgb_underglow_calc_sat(int direction);
struct zmk_led_hsb zmk_rgb_underglow_calc_brt(int direction);
int zmk_rgb_underglow_change_hue(int direction);
int zmk_rgb_underglow_change_sat(int direction);
int zmk_rgb_underglow_change_brt(int direction);
int zmk_rgb_underglow_change_spd(int direction);
int zmk_rgb_underglow_set_hsb(struct zmk_led_hsb color);
int zmk_rgb_underglow_status(void);

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)

#define ZMK_LED_PALETTE_COLORS 16

/** Value of an effect that stands for the colors of the layers */
#define ZMK_LED_EFFECT_LAYERS 4

enum zmk_led_show {
    /** The built-in effect while the RGB state is on, until another display is set */
    ZMK_LED_SHOW_LEGACY,
    ZMK_LED_SHOW_DARK,
    /** The built-in effect, whether the RGB state is on or off */
    ZMK_LED_SHOW_EFFECT,
    /** One palette color per LED */
    ZMK_LED_SHOW_PICTURE,
};

struct zmk_led_rgb {
    uint8_t r;
    uint8_t g;
    uint8_t b;
};

struct zmk_led_effect {
    struct zmk_led_hsb color;
    uint8_t effect;
    uint8_t speed;
};

/** What the LEDs of this half show. A part that is NULL stays as it was. */
struct zmk_led_display {
    enum zmk_led_show show;
    /** Show a picture also over the status and with a low battery */
    bool forced;
    /** A palette index for each LED of this half, any other value for a dark one */
    const uint8_t *picture;
    /** ZMK_LED_PALETTE_COLORS colors at full brightness */
    const struct zmk_led_rgb *palette;
    /** Replaces the values of the RGB state, without a save */
    const struct zmk_led_effect *effect;
};

/**
 * @brief Set what the LEDs of this half show. Can be called from any context.
 *
 * An animation goes on where it was unless the effect changes. An effect set before the settings
 * are loaded wins over the saved one.
 *
 * @retval -EINVAL if the show or a value of the effect is unknown. Nothing changes then.
 */
int zmk_rgb_underglow_set_display(const struct zmk_led_display *display);

/** What the RGB keys have set */
struct zmk_led_state {
    bool on;
    /** The effect key chose the layer colors instead of a built-in effect */
    bool layers;
    struct zmk_led_effect effect;
};

/**
 * @brief Get the values that the RGB keys change. Can be called from any context.
 */
void zmk_rgb_underglow_get_led_state(struct zmk_led_state *led_state);

/**
 * @brief Draw for the first time, after the settings are loaded.
 *
 * Everything set before is kept until then.
 */
void zmk_rgb_underglow_start(void);

/**
 * @brief Bring the external power in line with the LEDs after something else switched it.
 */
void zmk_rgb_underglow_power_changed(void);

/**
 * @brief Whether a palette color of a picture gives light at a brightness of the RGB state, with
 *        the transport of the split that is in use now.
 *
 * @param is_dimmed The battery of the half is so low that its LEDs show half the brightness.
 */
bool zmk_rgb_underglow_is_color_visible(const struct zmk_led_rgb *color, uint8_t brightness,
                                        bool is_dimmed);

/**
 * @brief Show the low battery warning when the LEDs are meant to be lit and the battery keeps them
 *        dark, as after the RGB key that turns them on. Can be called from any context.
 */
void zmk_rgb_underglow_request_low_battery_warning(void);

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

#if IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)

bool zmk_rgb_underglow_test_is_timer_running(void);
bool zmk_rgb_underglow_test_is_tick_pending(void);

#endif // IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)
