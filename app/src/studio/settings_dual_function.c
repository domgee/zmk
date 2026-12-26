/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

#include <drivers/behavior.h>

#include <pb_encode.h>

#include <zmk/behavior.h>
#include <zmk/matrix.h>
#include <zmk/settings_store.h>

#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)
#include <zmk/hold_tap_options.h>
#endif // IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
#include <zmk/key_actions.h>
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)

#include "settings_slots.h"

BUILD_ASSERT((int)ZMK_SETTINGS_FEATURE_KEY_ACTIONS ==
             (int)zmk_settings_FeatureId_FEATURE_KEY_ACTIONS);
BUILD_ASSERT((int)ZMK_SETTINGS_FEATURE_HOLD_TAP_GLOBAL ==
             (int)zmk_settings_FeatureId_FEATURE_HOLD_TAP_GLOBAL);
BUILD_ASSERT((int)ZMK_SETTINGS_FEATURE_HOLD_TAP_POSITIONS ==
             (int)zmk_settings_FeatureId_FEATURE_HOLD_TAP_POSITIONS);
BUILD_ASSERT(!DT_HAS_COMPAT_STATUS_OKAY(zmk_behavior_key_actions) ||
                 IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS),
             "The key_actions behavior needs the hold-tap code and CONFIG_ZMK_COMBO_RUNTIME. Keep "
             "a hold-tap such as &mt in the keymap");

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)

static bool read_key_actions(uint16_t slot, zmk_settings_Slot *message) {
    struct zmk_key_actions key;
    if (zmk_key_actions_get(slot, &key) < 0) {
        return false;
    }

    message->which_record = zmk_settings_Slot_key_actions_tag;
    zmk_settings_KeyActions *record = &message->record.key_actions;
    record->has_tap = true;
    record->has_hold = true;

    zmk_keymap_BehaviorBinding *const bindings[ZMK_KEY_ACTIONS_MAX] = {
        [ZMK_KEY_ACTIONS_TAP] = &record->tap,
        [ZMK_KEY_ACTIONS_HOLD] = &record->hold,
    };

    for (int i = 0; i < ZMK_KEY_ACTIONS_MAX; i++) {
        const struct zmk_behavior_binding *action = &key.actions[i];

        // Report what is stored for a behavior that this firmware lacks
        bindings[i]->behavior_id = action->behavior_dev
                                       ? zmk_behavior_get_local_id(action->behavior_dev)
                                       : action->local_id;
        bindings[i]->param1 = action->param1;
        bindings[i]->param2 = action->param2;
    }

    return true;
}

static zmk_settings_WriteSlotResponse check_action(uint16_t slot, uint8_t index,
                                                   const zmk_keymap_BehaviorBinding *message,
                                                   struct zmk_behavior_binding *action) {
    if (!IN_RANGE(message->behavior_id, 0, UINT16_MAX)) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_BEHAVIOR;
    }

    *action = (struct zmk_behavior_binding){
        .local_id = message->behavior_id,
        .behavior_dev = zmk_behavior_find_behavior_name_from_local_id(message->behavior_id),
        .param1 = message->param1,
        .param2 = message->param2,
    };

    if (!action->behavior_dev) {
        // Take back the action the slot had at the last load, so the app can undo a change of it
        return zmk_key_actions_is_remembered(slot, index, action->local_id, action->param1,
                                             action->param2)
                   ? zmk_settings_WriteSlotResponse_WRITE_OK
                   : zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_BEHAVIOR;
    }

    if (zmk_key_actions_is_refused(action->behavior_dev)) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_BEHAVIOR;
    }

    return zmk_behavior_validate_binding(action) < 0
               ? zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_PARAMETERS
               : zmk_settings_WriteSlotResponse_WRITE_OK;
}

struct key_actions_change {
    uint16_t slot;
    struct zmk_key_actions actions;
};

static int set_key_actions_cb(void *arg) {
    const struct key_actions_change *change = arg;

    return zmk_key_actions_set(change->slot, &change->actions);
}

static zmk_settings_WriteSlotResponse
write_key_actions(uint16_t slot, const zmk_settings_WriteSlotRequest *request) {
    const zmk_settings_KeyActions *record = &request->record.key_actions;
    if (!record->has_tap || !record->has_hold) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_PARAMETERS;
    }

    struct key_actions_change change = {.slot = slot};
    zmk_settings_WriteSlotResponse status = check_action(
        slot, ZMK_KEY_ACTIONS_TAP, &record->tap, &change.actions.actions[ZMK_KEY_ACTIONS_TAP]);
    if (status == zmk_settings_WriteSlotResponse_WRITE_OK) {
        status = check_action(slot, ZMK_KEY_ACTIONS_HOLD, &record->hold,
                              &change.actions.actions[ZMK_KEY_ACTIONS_HOLD]);
    }

    if (status != zmk_settings_WriteSlotResponse_WRITE_OK) {
        return status;
    }

    int err = zmk_settings_apply(set_key_actions_cb, &change);
    if (err < 0) {
        LOG_WRN("Failed to set key actions %d (%d)", slot, err);
        return zmk_settings_WriteSlotResponse_WRITE_ERR_GENERIC;
    }

    return zmk_settings_WriteSlotResponse_WRITE_OK;
}

const struct settings_slots settings_key_actions_slots = {
    .feature = zmk_settings_FeatureId_FEATURE_KEY_ACTIONS,
    .slot_count = CONFIG_ZMK_KEY_ACTIONS_SLOTS,
    .write_tag = zmk_settings_WriteSlotRequest_key_actions_tag,
    .read = read_key_actions,
    .write = write_key_actions,
    .clear = zmk_key_actions_clear,
};

struct encode_id_args {
    pb_ostream_t *stream;
    const pb_field_t *field;
};

static bool encode_id(zmk_behavior_local_id_t id, void *arg) {
    const struct encode_id_args *args = arg;

    return pb_encode_tag_for_field(args->stream, args->field) && pb_encode_varint(args->stream, id);
}

static bool encode_refused_behaviors(pb_ostream_t *stream, const pb_field_t *field,
                                     void *const *arg) {
    struct encode_id_args args = {.stream = stream, .field = field};

    return zmk_key_actions_foreach_refused(encode_id, &args);
}

#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)

#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)

BUILD_ASSERT((int)ZMK_HOLD_TAP_MODE_PERMISSIVE ==
             (int)zmk_settings_HoldTapMode_HOLD_TAP_MODE_PERMISSIVE);
BUILD_ASSERT((int)ZMK_HOLD_TAP_MODE_HOLD_ON_OTHER_KEY ==
             (int)zmk_settings_HoldTapMode_HOLD_TAP_MODE_HOLD_ON_OTHER_KEY);
BUILD_ASSERT((int)ZMK_HOLD_TAP_MODE_TIMEOUT_ONLY ==
             (int)zmk_settings_HoldTapMode_HOLD_TAP_MODE_TIMEOUT_ONLY);
BUILD_ASSERT(ZMK_HOLD_TAP_USE_GLOBAL == (int)zmk_settings_HoldTapMode_HOLD_TAP_MODE_USE_GLOBAL);
BUILD_ASSERT(ZMK_HOLD_TAP_USE_GLOBAL == (int)zmk_settings_HoldTapSwitch_HOLD_TAP_SWITCH_USE_GLOBAL);

static void put_options(const struct zmk_hold_tap_options *options, zmk_settings_Slot *message) {
    message->which_record = zmk_settings_Slot_hold_tap_options_tag;
    message->record.hold_tap_options = (zmk_settings_HoldTapOptions){
        .mode = (zmk_settings_HoldTapMode)options->mode,
        .chordal_hold = (zmk_settings_HoldTapSwitch)options->chordal,
        .speculative_hold = (zmk_settings_HoldTapSwitch)options->speculative,
        .retro_tapping = (zmk_settings_HoldTapSwitch)options->retro,
        .hold_ms = options->hold_ms,
        .quick_tap_ms = options->quick_tap_ms,
        .prior_idle_ms = options->prior_idle_ms,
        .flow_ms = options->flow_ms,
    };
}

// Keep a value that does not fit out of range instead of cutting it to one that is
static uint8_t narrow_choice(uint32_t value) { return MIN(value, UINT8_MAX); }

static uint16_t narrow_ms(uint32_t value) {
    // The largest number stands for the global value
    return value > UINT16_MAX ? UINT16_MAX - 1 : value;
}

static zmk_settings_WriteSlotResponse get_options(const zmk_settings_WriteSlotRequest *request,
                                                  bool is_position,
                                                  struct zmk_hold_tap_options *options) {
    const zmk_settings_HoldTapOptions *record = &request->record.hold_tap_options;

    *options = (struct zmk_hold_tap_options){
        .mode = narrow_choice(record->mode),
        .chordal = narrow_choice(record->chordal_hold),
        .speculative = narrow_choice(record->speculative_hold),
        .retro = narrow_choice(record->retro_tapping),
        .hold_ms = narrow_ms(record->hold_ms),
        .quick_tap_ms = narrow_ms(record->quick_tap_ms),
        .prior_idle_ms = narrow_ms(record->prior_idle_ms),
        .flow_ms = narrow_ms(record->flow_ms),
    };

    uint32_t invalid = zmk_hold_tap_options_check(options, is_position);
    if (invalid & ZMK_HOLD_TAP_INVALID_PARAMETERS) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_PARAMETERS;
    }

    return invalid & ZMK_HOLD_TAP_INVALID_TIMING
               ? zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_TIMING
               : zmk_settings_WriteSlotResponse_WRITE_OK;
}

static bool read_global(uint16_t slot, zmk_settings_Slot *message) {
    struct zmk_hold_tap_options options;
    zmk_hold_tap_options_get_global(&options);
    put_options(&options, message);

    return true;
}

static int set_global_cb(void *options) { return zmk_hold_tap_options_set_global(options); }

static zmk_settings_WriteSlotResponse write_global(uint16_t slot,
                                                   const zmk_settings_WriteSlotRequest *request) {
    struct zmk_hold_tap_options options;
    zmk_settings_WriteSlotResponse status = get_options(request, false, &options);
    if (status != zmk_settings_WriteSlotResponse_WRITE_OK) {
        return status;
    }

    int err = zmk_settings_apply(set_global_cb, &options);
    if (err < 0) {
        LOG_WRN("Failed to set the global hold-tap options (%d)", err);
        return zmk_settings_WriteSlotResponse_WRITE_ERR_GENERIC;
    }

    return zmk_settings_WriteSlotResponse_WRITE_OK;
}

static int clear_global(uint16_t slot) { return zmk_hold_tap_options_reset_global(); }

const struct settings_slots settings_hold_tap_global_slots = {
    .feature = zmk_settings_FeatureId_FEATURE_HOLD_TAP_GLOBAL,
    .slot_count = 1,
    .write_tag = zmk_settings_WriteSlotRequest_hold_tap_options_tag,
    .read = read_global,
    .write = write_global,
    .clear = clear_global,
};

static bool read_position(uint16_t position, zmk_settings_Slot *message) {
    struct zmk_hold_tap_options options;
    if (zmk_hold_tap_options_get_position(position, &options) < 0) {
        return false;
    }

    put_options(&options, message);

    return true;
}

struct position_change {
    uint16_t position;
    struct zmk_hold_tap_options options;
};

static int set_position_cb(void *arg) {
    const struct position_change *change = arg;

    return zmk_hold_tap_options_set_position(change->position, &change->options);
}

static zmk_settings_WriteSlotResponse write_position(uint16_t position,
                                                     const zmk_settings_WriteSlotRequest *request) {
    struct position_change change = {.position = position};
    zmk_settings_WriteSlotResponse status = get_options(request, true, &change.options);
    if (status != zmk_settings_WriteSlotResponse_WRITE_OK) {
        return status;
    }

    int err = zmk_settings_apply(set_position_cb, &change);
    if (err < 0) {
        LOG_WRN("Failed to set the hold-tap options of position %d (%d)", position, err);
        return zmk_settings_WriteSlotResponse_WRITE_ERR_GENERIC;
    }

    return zmk_settings_WriteSlotResponse_WRITE_OK;
}

const struct settings_slots settings_hold_tap_position_slots = {
    .feature = zmk_settings_FeatureId_FEATURE_HOLD_TAP_POSITIONS,
    .slot_count = ZMK_KEYMAP_LEN,
    .write_tag = zmk_settings_WriteSlotRequest_hold_tap_options_tag,
    .read = read_position,
    .write = write_position,
    .clear = zmk_hold_tap_options_clear_position,
};

#endif // IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)

void settings_add_dual_function_info(zmk_settings_Info *info) {
#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)
    info->limits.hold_tap_hold_min_ms = ZMK_HOLD_TAP_HOLD_MIN_MS;
    info->limits.hold_tap_hold_max_ms = ZMK_HOLD_TAP_HOLD_MAX_MS;
    info->limits.hold_tap_quick_tap_max_ms = ZMK_HOLD_TAP_QUICK_TAP_MAX_MS;
    info->limits.hold_tap_prior_idle_max_ms = ZMK_HOLD_TAP_PRIOR_IDLE_MAX_MS;
    info->limits.hold_tap_flow_max_ms = ZMK_HOLD_TAP_FLOW_MAX_MS;
#endif // IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
    info->limits.key_actions_max = ZMK_KEY_ACTIONS_MAX;
    info->key_action_refused_behaviors.funcs.encode = encode_refused_behaviors;
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
}
