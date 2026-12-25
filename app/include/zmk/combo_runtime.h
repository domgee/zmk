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

#define ZMK_COMBO_WINDOW_MIN_MS 1
#define ZMK_COMBO_WINDOW_MAX_MS 500
#define ZMK_COMBO_IDLE_MAX_MS 1000

// Results of zmk_combo_check
#define ZMK_COMBO_INVALID_KEYS BIT(0)
#define ZMK_COMBO_INVALID_LAYERS BIT(1)
#define ZMK_COMBO_INVALID_TIMING BIT(2)

/**
 * @brief A combo slot. The functions that change one run on the key thread, see zmk_settings_apply.
 */
struct zmk_combo_config {
    uint16_t key_positions[CONFIG_ZMK_COMBO_RUNTIME_MAX_KEYS];
    uint8_t key_count;
    // A combo that is off keeps its slot and takes no part in key presses
    bool enabled;
    // The output ends with the last key, else with the first one
    bool release_on_last_key;
    uint16_t window_ms;
    // Time without typing that the first key needs, 0 for none
    uint16_t idle_ms;
    // One bit per layer id. The combo fires when the highest active layer is one of them.
    uint32_t layer_mask;
    // NULL for a behavior that this firmware lacks. Such a combo takes no part in key presses.
    const char *behavior_dev;
    // Id of the behavior that this firmware lacks
    uint16_t unresolved_id;
    uint32_t param1;
    uint32_t param2;
};

/**
 * @brief Get the fields of a combo that are out of range, as ZMK_COMBO_INVALID bits. The behavior
 *        is not checked.
 */
uint32_t zmk_combo_check(const struct zmk_combo_config *config);

/**
 * @retval -ENOENT if the slot is empty.
 */
int zmk_combo_get(uint16_t slot, struct zmk_combo_config *config);

/**
 * @brief Replace a slot. Pending combo keys are settled with the old combos first, and a held
 *        output keeps the settings it was pressed with.
 *
 * @retval -EINVAL if the slot or a field is out of range.
 * @retval -ENOTSUP if the behavior is missing and is not the one the slot had since the last load.
 * @retval -EBUSY if the pending keys could not be settled. Nothing changed.
 */
int zmk_combo_set(uint16_t slot, const struct zmk_combo_config *config);

/**
 * @brief Empty a slot, with the rules of zmk_combo_set.
 */
int zmk_combo_clear(uint16_t slot);

/**
 * @brief Take a layer id out of every combo, for a new layer that gets the id.
 */
void zmk_combo_clear_layer(zmk_keymap_layer_id_t layer_id);

/**
 * @brief Settle the keys that wait for a combo, as their timeout would.
 *
 * @retval -EBUSY if keys are still pending.
 */
int zmk_combo_drain_pending(void);

/**
 * @brief Whether this is the output the slot had since the last load, of a behavior that this
 *        firmware lacks.
 */
bool zmk_combo_is_remembered_output(uint16_t slot, uint16_t id, uint32_t param1, uint32_t param2);

/**
 * @brief Give a slot an output that this firmware lacks, without any check. For tests.
 */
int zmk_combo_set_raw_output(uint16_t slot, uint16_t id, uint32_t param1, uint32_t param2);
