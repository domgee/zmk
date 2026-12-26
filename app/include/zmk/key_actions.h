/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <zmk/behavior.h>

// Places of the actions. A place is also the bit of the action in a stored slot, so never change
// one. The next three are kept for tap and hold, double tap, and double tap and hold.
#define ZMK_KEY_ACTIONS_TAP 0
#define ZMK_KEY_ACTIONS_HOLD 1
#define ZMK_KEY_ACTIONS_MAX 2

/**
 * @brief The actions of a dual-function key. An action without behavior_dev names a behavior that
 *        this firmware lacks by its local_id. The functions that change a slot run on the key
 *        thread, see zmk_settings_apply.
 */
struct zmk_key_actions {
    struct zmk_behavior_binding actions[ZMK_KEY_ACTIONS_MAX];
};

/**
 * @param slot The full parameter of a binding, so a number out of range never names another slot.
 * @retval -ENOENT if the slot is empty.
 * @retval -EINVAL if there is no such slot.
 */
int zmk_key_actions_get(uint32_t slot, struct zmk_key_actions *actions);

/**
 * @brief Replace a slot. Pending combo keys are settled with the old actions first, and a held key
 *        keeps the actions it was pressed with. The parameters of the actions are not checked.
 *
 * @retval -EINVAL if there is no such slot.
 * @retval -ENOTSUP if a slot refuses a behavior, or if a behavior is missing and is not the one the
 *         action had since the last load.
 * @retval -EACCES if the last load could not read the record of the slot. A save would replace it.
 * @retval -EBUSY if the pending keys could not be settled. Nothing changed.
 */
int zmk_key_actions_set(uint16_t slot, const struct zmk_key_actions *actions);

/**
 * @brief Empty a slot, with the rules of zmk_key_actions_set.
 */
int zmk_key_actions_clear(uint16_t slot);

/**
 * @brief Whether a behavior cannot be an action, since it decides between actions itself.
 */
bool zmk_key_actions_is_refused(const char *behavior_dev);

/**
 * @brief Call a function with the id of each behavior that cannot be an action, until it returns
 *        false.
 *
 * @retval false if a call returned false.
 */
bool zmk_key_actions_foreach_refused(bool (*fn)(zmk_behavior_local_id_t id, void *arg), void *arg);

/**
 * @brief Whether the slot had this action at the last load, of a behavior that this firmware
 *        lacks.
 */
bool zmk_key_actions_is_remembered(uint16_t slot, uint8_t action, uint16_t id, uint32_t param1,
                                   uint32_t param2);
