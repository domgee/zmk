/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

#include <drivers/behavior.h>

#include <zmk/behavior.h>
#include <zmk/combo_runtime.h>
#include <zmk/settings_store.h>
#include <zmk/studio/rpc.h>

#include <pb_encode.h>

ZMK_RPC_SUBSYSTEM(settings)

#define SETTINGS_RESPONSE(type, ...) ZMK_RPC_RESPONSE(settings, type, __VA_ARGS__)

BUILD_ASSERT(CONFIG_ZMK_COMBO_RUNTIME_MAX_KEYS <=
                 ARRAY_SIZE(((zmk_settings_Combo *)0)->key_positions),
             "The combo message has no room for this many keys");

static bool encode_combo_slots(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    const zmk_settings_ReadSlotsRequest *read_req = *arg;

    for (uint32_t slot = read_req->start; slot < read_req->start + read_req->count; slot++) {
        struct zmk_combo_config config;
        if (zmk_combo_get(slot, &config) < 0) {
            continue;
        }

        zmk_settings_Slot message = {
            .slot = slot,
            .which_record = zmk_settings_Slot_combo_tag,
            .record.combo =
                {
                    .key_positions_count = config.key_count,
                    .has_binding = true,
                    // Report what is stored for a behavior that this firmware lacks
                    .binding = {.behavior_id = config.behavior_dev
                                                   ? zmk_behavior_get_local_id(config.behavior_dev)
                                                   : config.unresolved_id,
                                .param1 = config.param1,
                                .param2 = config.param2},
                    .layer_mask = config.layer_mask,
                    .window_ms = config.window_ms,
                    .idle_ms = config.idle_ms,
                    .release_on_last_key = config.release_on_last_key,
                    .enabled = config.enabled,
                },
        };

        for (int i = 0; i < config.key_count; i++) {
            message.record.combo.key_positions[i] = config.key_positions[i];
        }

        if (!pb_encode_tag_for_field(stream, field) ||
            !pb_encode_submessage(stream, &zmk_settings_Slot_msg, &message)) {
            return false;
        }
    }

    return true;
}

zmk_studio_Response read_slots(const zmk_studio_Request *req) {
    // The response is encoded after this function returned, while the request still exists
    const zmk_settings_ReadSlotsRequest *read_req =
        &req->subsystem.settings.request_type.read_slots;

    zmk_settings_ReadSlotsResponse resp = zmk_settings_ReadSlotsResponse_init_zero;

    if (read_req->feature != zmk_settings_FeatureId_FEATURE_COMBOS) {
        resp.status = zmk_settings_ReadSlotsStatus_READ_ERR_INVALID_FEATURE;
    } else if (read_req->start > CONFIG_ZMK_COMBO_RUNTIME_SLOTS ||
               read_req->count > CONFIG_ZMK_COMBO_RUNTIME_SLOTS - read_req->start) {
        resp.status = zmk_settings_ReadSlotsStatus_READ_ERR_INVALID_RANGE;
    } else {
        resp.slots.funcs.encode = encode_combo_slots;
        resp.slots.arg = (void *)read_req;
    }

    return SETTINGS_RESPONSE(read_slots, resp);
}

struct combo_change {
    uint16_t slot;
    struct zmk_combo_config config;
};

static int set_combo_cb(void *arg) {
    const struct combo_change *change = arg;

    return zmk_combo_set(change->slot, &change->config);
}

static zmk_settings_WriteSlotResponse write_combo(uint32_t slot, const zmk_settings_Combo *combo) {
    if (slot >= CONFIG_ZMK_COMBO_RUNTIME_SLOTS) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_SLOT;
    }

    // Check the ranges before the values are narrowed
    if (combo->key_positions_count > CONFIG_ZMK_COMBO_RUNTIME_MAX_KEYS) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_KEYS;
    }

    struct combo_change change = {
        .slot = slot,
        .config =
            {
                .key_count = combo->key_positions_count,
                .enabled = combo->enabled,
                .release_on_last_key = combo->release_on_last_key,
                .window_ms = MIN(combo->window_ms, UINT16_MAX),
                .idle_ms = MIN(combo->idle_ms, UINT16_MAX),
                .layer_mask = combo->layer_mask,
                .param1 = combo->binding.param1,
                .param2 = combo->binding.param2,
            },
    };

    for (int i = 0; i < combo->key_positions_count; i++) {
        change.config.key_positions[i] = MIN(combo->key_positions[i], UINT16_MAX);
    }

    uint32_t invalid = zmk_combo_check(&change.config);
    if (invalid & ZMK_COMBO_INVALID_KEYS) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_KEYS;
    }

    if (!IN_RANGE(combo->binding.behavior_id, 0, UINT16_MAX)) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_BEHAVIOR;
    }

    change.config.behavior_dev =
        zmk_behavior_find_behavior_name_from_local_id(combo->binding.behavior_id);

    if (change.config.behavior_dev) {
        struct zmk_behavior_binding binding = {
            .behavior_dev = change.config.behavior_dev,
            .param1 = change.config.param1,
            .param2 = change.config.param2,
        };

        if (zmk_behavior_validate_binding(&binding) < 0) {
            return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_PARAMETERS;
        }
    } else {
        // Take back the output the slot had since the last load, so the app can undo a change of a
        // combo whose behavior this firmware lacks
        change.config.unresolved_id = combo->binding.behavior_id;
        if (!zmk_combo_is_remembered_output(slot, change.config.unresolved_id, change.config.param1,
                                            change.config.param2)) {
            return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_BEHAVIOR;
        }
    }

    if (invalid & ZMK_COMBO_INVALID_LAYERS) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_LAYERS;
    }

    if (invalid & ZMK_COMBO_INVALID_TIMING) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_TIMING;
    }

    int err = zmk_settings_apply(set_combo_cb, &change);
    if (err < 0) {
        LOG_WRN("Failed to set combo %d (%d)", slot, err);
        return zmk_settings_WriteSlotResponse_WRITE_ERR_GENERIC;
    }

    return zmk_settings_WriteSlotResponse_WRITE_OK;
}

zmk_studio_Response write_slot(const zmk_studio_Request *req) {
    const zmk_settings_WriteSlotRequest *write_req =
        &req->subsystem.settings.request_type.write_slot;

    if (write_req->feature != zmk_settings_FeatureId_FEATURE_COMBOS) {
        return SETTINGS_RESPONSE(write_slot,
                                 zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_FEATURE);
    }

    if (write_req->which_record != zmk_settings_WriteSlotRequest_combo_tag) {
        return SETTINGS_RESPONSE(write_slot, zmk_settings_WriteSlotResponse_WRITE_ERR_GENERIC);
    }

    zmk_settings_WriteSlotResponse status = write_combo(write_req->slot, &write_req->record.combo);
    if (status == zmk_settings_WriteSlotResponse_WRITE_OK) {
        zmk_settings_store_notify_unsaved();
    }

    return SETTINGS_RESPONSE(write_slot, status);
}

static int clear_combo_cb(void *arg) { return zmk_combo_clear(*(const uint16_t *)arg); }

zmk_studio_Response clear_slot(const zmk_studio_Request *req) {
    const zmk_settings_ClearSlotRequest *clear_req =
        &req->subsystem.settings.request_type.clear_slot;

    if (clear_req->feature != zmk_settings_FeatureId_FEATURE_COMBOS) {
        return SETTINGS_RESPONSE(clear_slot,
                                 zmk_settings_ClearSlotResponse_CLEAR_ERR_INVALID_FEATURE);
    }

    if (clear_req->slot >= CONFIG_ZMK_COMBO_RUNTIME_SLOTS) {
        return SETTINGS_RESPONSE(clear_slot, zmk_settings_ClearSlotResponse_CLEAR_ERR_INVALID_SLOT);
    }

    uint16_t slot = clear_req->slot;
    int err = zmk_settings_apply(clear_combo_cb, &slot);
    if (err < 0) {
        LOG_WRN("Failed to clear combo %d (%d)", slot, err);
        return SETTINGS_RESPONSE(clear_slot, zmk_settings_ClearSlotResponse_CLEAR_ERR_GENERIC);
    }

    zmk_settings_store_notify_unsaved();

    return SETTINGS_RESPONSE(clear_slot, zmk_settings_ClearSlotResponse_CLEAR_OK);
}

ZMK_RPC_SUBSYSTEM_HANDLER(settings, read_slots, ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(settings, write_slot, ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(settings, clear_slot, ZMK_STUDIO_RPC_HANDLER_SECURED);
