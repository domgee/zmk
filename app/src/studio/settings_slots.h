/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <zmk/studio/rpc.h>

/**
 * @brief How the settings service reads, writes and clears the slots of a feature.
 */
struct settings_slots {
    zmk_settings_FeatureId feature;
    uint16_t slot_count;
    // The kind of record that a write must have
    pb_size_t write_tag;

    /** Fill in the record. False for a slot without one. */
    bool (*read)(uint16_t slot, zmk_settings_Slot *message);
    zmk_settings_WriteSlotResponse (*write)(uint16_t slot,
                                            const zmk_settings_WriteSlotRequest *request);
    /** Runs on the key thread. */
    int (*clear)(uint16_t slot);
};

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
extern const struct settings_slots settings_key_actions_slots;
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)

#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)
extern const struct settings_slots settings_hold_tap_global_slots;
extern const struct settings_slots settings_hold_tap_position_slots;
#endif // IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
extern const struct settings_slots settings_led_colors_slots;
extern const struct settings_slots settings_led_palette_slots;
extern const struct settings_slots settings_led_options_slots;

/**
 * @brief Add the limits of the LED colors.
 */
void settings_add_led_info(zmk_settings_Info *info);
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)

/**
 * @brief Add the limits and the refused behaviors of the dual-function keys that this firmware has.
 */
void settings_add_dual_function_info(zmk_settings_Info *info);
