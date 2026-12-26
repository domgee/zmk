/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <zmk/behavior.h>
#include <zmk/keys.h>

enum zmk_hold_tap_mode {
    // An other key that is pressed and released inside the hold gives the hold
    ZMK_HOLD_TAP_MODE_PERMISSIVE = 0,
    // An other key that is pressed gives the hold
    ZMK_HOLD_TAP_MODE_HOLD_ON_OTHER_KEY = 1,
    // Only the hold time gives the hold
    ZMK_HOLD_TAP_MODE_TIMEOUT_ONLY = 2,
};

enum zmk_hold_tap_hand {
    // A thumb key, or a position that is not on the keyboard
    ZMK_HOLD_TAP_HAND_NONE,
    ZMK_HOLD_TAP_HAND_LEFT,
    ZMK_HOLD_TAP_HAND_RIGHT,
};

enum zmk_hold_tap_hold_class {
    ZMK_HOLD_TAP_HOLD_MOD,
    ZMK_HOLD_TAP_HOLD_LAYER,
    ZMK_HOLD_TAP_HOLD_OTHER,
};

// Marks of a key position that takes the global value
#define ZMK_HOLD_TAP_USE_GLOBAL 3
#define ZMK_HOLD_TAP_MS_USE_GLOBAL 0xFFFF

#define ZMK_HOLD_TAP_HOLD_MIN_MS 1
#define ZMK_HOLD_TAP_HOLD_MAX_MS 2000
#define ZMK_HOLD_TAP_QUICK_TAP_MAX_MS 1000
#define ZMK_HOLD_TAP_PRIOR_IDLE_MAX_MS 1000
#define ZMK_HOLD_TAP_FLOW_MAX_MS 250

// Results of zmk_hold_tap_options_check
#define ZMK_HOLD_TAP_INVALID_PARAMETERS BIT(0)
#define ZMK_HOLD_TAP_INVALID_TIMING BIT(1)

/**
 * @brief The global values, or the values of a key position, where a field can hold the mark for
 *        the global value. The functions that change them run on the key thread, see
 *        zmk_settings_apply.
 */
struct zmk_hold_tap_options {
    uint8_t mode;
    uint8_t chordal;
    uint8_t speculative;
    uint8_t retro;
    uint16_t hold_ms;
    // 0 for off
    uint16_t quick_tap_ms;
    // 0 for off
    uint16_t prior_idle_ms;
    // Global only, a key position ignores it
    uint16_t flow_ms;
};

/**
 * @brief Get the fields that are out of range, as ZMK_HOLD_TAP_INVALID bits. Only a key position
 *        can hold the marks for the global value.
 */
uint32_t zmk_hold_tap_options_check(const struct zmk_hold_tap_options *options, bool is_position);

void zmk_hold_tap_options_get_global(struct zmk_hold_tap_options *options);

/**
 * @brief Replace the global values. Pending combo keys are settled with the old values first, and a
 *        held key keeps the ones it was pressed with. The other changes do the same.
 *
 * @retval -EINVAL if a field is out of range.
 * @retval -EBUSY if the pending keys could not be settled. Nothing changed.
 */
int zmk_hold_tap_options_set_global(const struct zmk_hold_tap_options *options);

/**
 * @brief Return the global values to those of the keymap file.
 */
int zmk_hold_tap_options_reset_global(void);

/**
 * @retval -ENOENT if every field of the position uses the global value.
 * @retval -EINVAL if the position is not on the keyboard.
 */
int zmk_hold_tap_options_get_position(uint16_t position, struct zmk_hold_tap_options *options);

/**
 * @retval -EINVAL if the position is not on the keyboard or a field is out of range.
 */
int zmk_hold_tap_options_set_position(uint16_t position,
                                      const struct zmk_hold_tap_options *options);

/**
 * @brief Make every field of the position use the global value, also where the keymap file gives
 *        the position a value.
 *
 * @retval -EINVAL if the position is not on the keyboard.
 */
int zmk_hold_tap_options_clear_position(uint16_t position);

/**
 * @brief Get the values that a press uses. A position outside the keymap, such as the result of a
 *        combo, gets the global ones.
 */
void zmk_hold_tap_options_resolve(uint32_t position, struct zmk_hold_tap_options *effective);

/**
 * @brief Get the hand that presses a key position, from the zmk,key-hands node of the board.
 */
enum zmk_hold_tap_hand zmk_hold_tap_hand_of(uint32_t position);

/**
 * @brief Get what kind of hold a binding is. A binding without a behavior is an other hold.
 */
enum zmk_hold_tap_hold_class zmk_hold_tap_classify_hold(const struct zmk_behavior_binding *hold);

/**
 * @brief Whether a binding presses a modifier key and nothing else.
 */
bool zmk_hold_tap_is_modifier_key(const struct zmk_behavior_binding *binding);

/**
 * @brief Get the modifiers that the encoded parameter of a modifier key press sets.
 */
zmk_mod_flags_t zmk_hold_tap_modifier_flags(uint32_t encoded);

// Uptime in ms of the last use of a touchpad, which wraps like k_uptime_get_32
extern atomic_t zmk_hold_tap_pointer_use_time;

/**
 * @brief Note that a touchpad of the keyboard was used, which cancels a retro tap. Safe on any
 *        thread.
 */
static inline void zmk_hold_tap_note_pointer_use(void) {
    atomic_set(&zmk_hold_tap_pointer_use_time, (atomic_val_t)k_uptime_get_32());
}

/**
 * @brief Take back the modifier that an undecided key holds down for Speculative Hold, before
 *        something else than a key press of the user reaches the computer. Runs on the key
 *        thread.
 */
void zmk_hold_tap_take_back_speculation(void);
