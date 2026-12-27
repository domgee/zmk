/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zmk/events/position_state_changed.h>

#define ZMK_LAYER_CHILD_LEN_PLUS_ONE(node) 1 +
#define ZMK_KEYMAP_LAYERS_LEN                                                                      \
    (COND_CODE_1(                                                                                  \
        IS_ENABLED(CONFIG_ZMK_STUDIO),                                                             \
        (DT_FOREACH_CHILD(DT_INST(0, zmk_keymap), ZMK_LAYER_CHILD_LEN_PLUS_ONE)),                  \
        (DT_FOREACH_CHILD_STATUS_OKAY(DT_INST(0, zmk_keymap), ZMK_LAYER_CHILD_LEN_PLUS_ONE))) 0)

/**
 * @brief A layer ID is a stable identifier to refer to a layer, regardless of ordering.
 */
typedef uint8_t zmk_keymap_layer_id_t;

/**
 * @brief A way to return/reference a missing or invalid layer ID
 */
#define ZMK_KEYMAP_LAYER_ID_INVAL UINT8_MAX

/**
 * @brief A layer index is a identifier to refer layer at a particular position in the order.
 */
typedef uint8_t zmk_keymap_layer_index_t;

typedef uint32_t zmk_keymap_layers_state_t;

zmk_keymap_layer_id_t zmk_keymap_layer_index_to_id(zmk_keymap_layer_index_t layer_index);

zmk_keymap_layer_id_t zmk_keymap_layer_default(void);
zmk_keymap_layers_state_t zmk_keymap_layer_state(void);
bool zmk_keymap_layer_active(zmk_keymap_layer_id_t layer);

/**
 * @brief Whether a layer of the keymap has this id, in any place of the layer order.
 */
bool zmk_keymap_layer_in_order(zmk_keymap_layer_id_t layer_id);
zmk_keymap_layer_index_t zmk_keymap_highest_layer_active(void);
int zmk_keymap_layer_activate(zmk_keymap_layer_id_t layer);
int zmk_keymap_layer_deactivate(zmk_keymap_layer_id_t layer);
int zmk_keymap_layer_toggle(zmk_keymap_layer_id_t layer);
int zmk_keymap_layer_to(zmk_keymap_layer_id_t layer);
const char *zmk_keymap_layer_name(zmk_keymap_layer_id_t layer);

const struct zmk_behavior_binding *zmk_keymap_get_layer_binding_at_idx(zmk_keymap_layer_id_t layer,
                                                                       uint8_t binding_idx);
int zmk_keymap_set_layer_binding_at_idx(zmk_keymap_layer_id_t layer, uint8_t binding_idx,
                                        const struct zmk_behavior_binding binding);

#if IS_ENABLED(CONFIG_ZMK_KEYMAP_LAYER_REORDERING)

int zmk_keymap_add_layer(void);
int zmk_keymap_remove_layer(zmk_keymap_layer_index_t index);
int zmk_keymap_restore_layer(zmk_keymap_layer_id_t id, zmk_keymap_layer_index_t at_index);

int zmk_keymap_move_layer(zmk_keymap_layer_index_t start_idx, zmk_keymap_layer_index_t dest_idx);

int zmk_keymap_set_layer_name(zmk_keymap_layer_id_t id, const char *name, size_t size);

#endif

/**
 * @brief Check if there are any unsaved keymap changes.
 *
 * @retval 0 if there are no changes.
 * @retval 1 if there are changes.
 */
int zmk_keymap_check_unsaved_changes(void);

int zmk_keymap_save_changes(void);
int zmk_keymap_discard_changes(void);
int zmk_keymap_reset_settings(void);

#if IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

/** Length of a layer order in the settings store, enough for zmk_keymap_layers_state_t */
#define ZMK_KEYMAP_STORED_ORDER_LEN 32

/**
 * @brief Check that a layer order names each layer once, without gaps, and has the default layer.
 */
bool zmk_keymap_is_stored_order_valid(const uint8_t *order);

/**
 * @brief Get a mask of the layer ids that a key press can reach with a stored order. A press never
 *        looks below the default layer.
 */
uint32_t zmk_keymap_get_reachable_layers(const uint8_t *order);

/**
 * @brief Replace the layer order with a valid stored one. Call this on the key thread.
 *
 * @param order The stored order, or NULL for the order of the keymap file.
 */
void zmk_keymap_load_stored_order(const uint8_t *order);

/**
 * @brief Write the current layer order with its unused entries.
 *
 * @param previous The last stored order or NULL. Its layers that this firmware lacks are kept.
 * @retval true if it differs from the order of the keymap file.
 */
bool zmk_keymap_get_stored_order(uint8_t *order, const uint8_t *previous);

/**
 * @brief Whether the layer order changed since the last load or save.
 */
bool zmk_keymap_stored_order_changed(void);
void zmk_keymap_mark_order_stored(void);

#endif // IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

/**
 * @brief Call a function with every binding of the layers in the order. A binding can lack its
 *        behavior.
 */
void zmk_keymap_foreach_binding(void (*fn)(const struct zmk_behavior_binding *binding));

int zmk_keymap_position_state_changed(uint8_t source, uint32_t position, bool pressed,
                                      int64_t timestamp);

/**
 * @brief Get the binding that a press of the position would reach first on the active layers,
 *        without pressing it. NULL when no layer has one.
 */
const struct zmk_behavior_binding *zmk_keymap_peek_binding(uint32_t position);

/**
 * @brief Whether a press of the position on this layer goes on to the next active layer below, as
 *        for a transparent key.
 */
bool zmk_keymap_position_passes_press(zmk_keymap_layer_id_t layer_id, uint32_t position);

#define ZMK_KEYMAP_EXTRACT_BINDING(idx, drv_inst)                                                  \
    {                                                                                              \
        .behavior_dev = DEVICE_DT_NAME(DT_PHANDLE_BY_IDX(drv_inst, bindings, idx)),                \
        .param1 = COND_CODE_0(DT_PHA_HAS_CELL_AT_IDX(drv_inst, bindings, idx, param1), (0),        \
                              (DT_PHA_BY_IDX(drv_inst, bindings, idx, param1))),                   \
        .param2 = COND_CODE_0(DT_PHA_HAS_CELL_AT_IDX(drv_inst, bindings, idx, param2), (0),        \
                              (DT_PHA_BY_IDX(drv_inst, bindings, idx, param2))),                   \
    }
