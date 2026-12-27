/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/reboot.h>

LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

#include <drivers/behavior.h>

#include <dt-bindings/zmk/reset.h>

#include <zmk/behavior.h>
#include <zmk/keymap.h>
#include <zmk/matrix.h>
#include <zmk/physical_layouts.h>
#include <zmk/settings_store.h>
#include <zmk/studio/rpc.h>

#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
#include <zmk/combo_runtime.h>
#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

#if IS_ENABLED(CONFIG_ZMK_FIRMWARE_IDENTITY)
#include <zmk/firmware_identity.h>
#endif // IS_ENABLED(CONFIG_ZMK_FIRMWARE_IDENTITY)

#if IS_ENABLED(CONFIG_ZMK_USB)
#include <zmk/usb.h>
#endif // IS_ENABLED(CONFIG_ZMK_USB)

#if IS_ENABLED(CONFIG_ZMK_SPLIT)
#include <zmk/split/central.h>
#define PERIPHERAL_COUNT ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT
#else
#define PERIPHERAL_COUNT 0
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT)

#include <pb_encode.h>

#include "settings_slots.h"

ZMK_RPC_SUBSYSTEM(settings)

#define SETTINGS_RESPONSE(type, ...) ZMK_RPC_RESPONSE(settings, type, __VA_ARGS__)

#define PROTOCOL_VERSION 1

// The half that answers. A peripheral has the number of its source plus one.
#define CENTRAL_HALF_ID 0

#define HALF_NAME_SIZE sizeof(((zmk_settings_Half *)0)->name)

BUILD_ASSERT(sizeof(CONFIG_ZMK_STUDIO_HALF_NAME_CENTRAL) <= HALF_NAME_SIZE &&
                 sizeof(CONFIG_ZMK_STUDIO_HALF_NAME_PERIPHERAL) <= HALF_NAME_SIZE,
             "The name of a half is too long");

static bool encode_message(pb_ostream_t *stream, const pb_field_t *field,
                           const pb_msgdesc_t *descriptor, const void *message) {
    return pb_encode_tag_for_field(stream, field) &&
           pb_encode_submessage(stream, descriptor, message);
}

#if IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

// The store numbers its features and states like the messages
BUILD_ASSERT((int)ZMK_SETTINGS_FEATURE_KEYMAP == (int)zmk_settings_FeatureId_FEATURE_KEYMAP);
BUILD_ASSERT((int)ZMK_SETTINGS_FEATURE_COMBOS == (int)zmk_settings_FeatureId_FEATURE_COMBOS);
BUILD_ASSERT((int)ZMK_SETTINGS_STORE_READY == (int)zmk_settings_StorageState_STORAGE_READY);
BUILD_ASSERT((int)ZMK_SETTINGS_STORE_MOUNT_FAILED ==
             (int)zmk_settings_StorageState_STORAGE_MOUNT_FAILED);
BUILD_ASSERT((int)ZMK_SETTINGS_STORE_NEWER_FORMAT ==
             (int)zmk_settings_StorageState_STORAGE_NEWER_FORMAT);
BUILD_ASSERT((int)ZMK_SETTINGS_STORE_CORRUPT == (int)zmk_settings_StorageState_STORAGE_CORRUPT);
BUILD_ASSERT((int)ZMK_SETTINGS_STORE_MARKER_UNREADABLE ==
             (int)zmk_settings_StorageState_STORAGE_MARKER_UNREADABLE);

#define ASSERT_RESTORE_STATUS(store_status, message_status)                                        \
    BUILD_ASSERT((int)ZMK_SETTINGS_RESTORE_##store_status ==                                       \
                 (int)zmk_settings_RestoreStatus_RESTORE_##message_status)

ASSERT_RESTORE_STATUS(OK, OK);
ASSERT_RESTORE_STATUS(NO_SESSION, ERR_NO_SESSION);
ASSERT_RESTORE_STATUS(STORAGE, ERR_STORAGE);
ASSERT_RESTORE_STATUS(INVALID_FEATURE, ERR_INVALID_FEATURE);
ASSERT_RESTORE_STATUS(INVALID_SLOT, ERR_INVALID_SLOT);
ASSERT_RESTORE_STATUS(INVALID_OFFSET, ERR_INVALID_OFFSET);
ASSERT_RESTORE_STATUS(INVALID_RECORD, ERR_INVALID_RECORD);
ASSERT_RESTORE_STATUS(INVALID_ORDER, ERR_INVALID_ORDER);
ASSERT_RESTORE_STATUS(NO_UNLOCK_KEY, ERR_NO_UNLOCK_KEY);
ASSERT_RESTORE_STATUS(BUSY, ERR_BUSY);
ASSERT_RESTORE_STATUS(SAVE_FAILED, ERR_SAVE_FAILED);
ASSERT_RESTORE_STATUS(NO_SPACE, ERR_NO_SPACE);
ASSERT_RESTORE_STATUS(NOT_SAVED, ERR_NOT_SAVED);
ASSERT_RESTORE_STATUS(SAVE_UNKNOWN, ERR_SAVE_UNKNOWN);

#define RECORD_CHUNK_SIZE sizeof(((zmk_settings_RestoreWriteRequest *)0)->data.bytes)

BUILD_ASSERT(sizeof(((zmk_settings_BackupReadResponse *)0)->data.bytes) == RECORD_CHUNK_SIZE,
             "The app takes one chunk size for a backup and a restore");

static bool encode_features(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    STRUCT_SECTION_FOREACH(zmk_settings_feature, feature) {
        zmk_settings_Feature message = {
            .id = feature->id,
            .format_version = feature->format_version,
            .slot_count = feature->slot_count,
        };

        if (!encode_message(stream, field, &zmk_settings_Feature_msg, &message)) {
            return false;
        }
    }

    return true;
}

static void add_storage_info(zmk_settings_Info *info) {
    info->unsaved = zmk_settings_store_unsaved();
    info->storage_state = (zmk_settings_StorageState)zmk_settings_store_state();
    info->last_save_interrupted = zmk_settings_store_save_interrupted();
    info->unreadable_records = zmk_settings_store_unreadable_records();
    info->last_apply_us = zmk_settings_store_last_apply_us();
    settings_add_dual_function_info(info);
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
    settings_add_led_info(info);
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
}

#else

static bool encode_features(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    zmk_settings_Feature message = {
        .id = zmk_settings_FeatureId_FEATURE_KEYMAP,
        .format_version = 1,
        .slot_count = ZMK_KEYMAP_LAYERS_LEN,
    };

    return encode_message(stream, field, &zmk_settings_Feature_msg, &message);
}

// The keymap lives in the stock settings, which report no state
static void add_storage_info(zmk_settings_Info *info) {
    info->unsaved = zmk_keymap_check_unsaved_changes() > 0 ||
                    zmk_physical_layouts_check_unsaved_selection() > 0;
    info->storage_state = zmk_settings_StorageState_STORAGE_READY;
}

#endif // IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

static zmk_settings_UsbState get_usb_state(void) {
#if IS_ENABLED(CONFIG_ZMK_USB)
    switch (zmk_usb_get_conn_state()) {
    case ZMK_USB_CONN_NONE:
        return zmk_settings_UsbState_USB_NOT_CONNECTED;
    case ZMK_USB_CONN_POWERED:
        return zmk_settings_UsbState_USB_POWER_ONLY;
    case ZMK_USB_CONN_HID:
        return zmk_settings_UsbState_USB_HOST;
    }
#endif // IS_ENABLED(CONFIG_ZMK_USB)

    return zmk_settings_UsbState_USB_UNKNOWN;
}

// The peripherals run the same behaviors, so take the name from the devicetree of this half
#define BOOTLOADER_NODE DT_NODELABEL(bootloader)
#define HAS_BOOTLOADER_BEHAVIOR DT_NODE_HAS_STATUS(BOOTLOADER_NODE, okay)

// Read the state once for each request. The encoder runs once for the size and once while the
// response is sent, and a change in between would break the response.
static zmk_settings_Half halves[PERIPHERAL_COUNT + 1];

static void read_halves(void) {
    halves[0] = (zmk_settings_Half){
        .id = CENTRAL_HALF_ID,
        .name = CONFIG_ZMK_STUDIO_HALF_NAME_CENTRAL,
        .connected = true,
        .can_restart = true,
        .usb = get_usb_state(),
    };

#if PERIPHERAL_COUNT > 0
    for (int source = 0; source < PERIPHERAL_COUNT; source++) {
        zmk_settings_Half *peripheral = &halves[source + 1];

        *peripheral = (zmk_settings_Half){
            .id = source + 1,
            .name = CONFIG_ZMK_STUDIO_HALF_NAME_PERIPHERAL,
            .connected = zmk_split_central_peripheral_connected(source),
            .can_restart = HAS_BOOTLOADER_BEHAVIOR,
            .usb = zmk_settings_UsbState_USB_UNKNOWN,
        };

        if (PERIPHERAL_COUNT > 1) {
            snprintf(peripheral->name, sizeof(peripheral->name), "%.12s %d",
                     CONFIG_ZMK_STUDIO_HALF_NAME_PERIPHERAL, source + 1);
        }
    }
#endif // PERIPHERAL_COUNT > 0
}

static bool encode_halves(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    for (int i = 0; i < ARRAY_SIZE(halves); i++) {
        if (!encode_message(stream, field, &zmk_settings_Half_msg, &halves[i])) {
            return false;
        }
    }

    return true;
}

#if IS_ENABLED(CONFIG_ZMK_FIRMWARE_IDENTITY)

#define ASSERT_SAME_SIZE(field)                                                                    \
    BUILD_ASSERT(sizeof(((zmk_settings_FirmwareIdentity *)0)->field) ==                            \
                 sizeof(((struct zmk_firmware_identity *)0)->field))

ASSERT_SAME_SIZE(build_id);
ASSERT_SAME_SIZE(variant);
ASSERT_SAME_SIZE(board);

static void add_firmware_identity(zmk_settings_Info *info) {
    const struct zmk_firmware_identity *identity = zmk_firmware_identity_get();

    info->has_firmware = true;
    info->firmware.built_at = identity->built_at;
    memcpy(info->firmware.build_id, identity->build_id, sizeof(info->firmware.build_id));
    memcpy(info->firmware.variant, identity->variant, sizeof(info->firmware.variant));
    memcpy(info->firmware.board, identity->board, sizeof(info->firmware.board));
}

#else

static void add_firmware_identity(zmk_settings_Info *info) {}

#endif // IS_ENABLED(CONFIG_ZMK_FIRMWARE_IDENTITY)

zmk_studio_Response get_info(const zmk_studio_Request *req) {
    zmk_settings_Info info = {
        .protocol_version = PROTOCOL_VERSION,
        .features.funcs.encode = encode_features,
        .has_limits = true,
        .limits =
            {
                .max_request_bytes = zmk_studio_Request_size,
                .layer_count = ZMK_KEYMAP_LAYERS_LEN,
#if IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)
                .record_chunk_bytes = RECORD_CHUNK_SIZE,
#endif // IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)
#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
                .combo_max_keys = CONFIG_ZMK_COMBO_RUNTIME_MAX_KEYS,
                .combo_window_min_ms = ZMK_COMBO_WINDOW_MIN_MS,
                .combo_window_max_ms = ZMK_COMBO_WINDOW_MAX_MS,
                .combo_idle_max_ms = ZMK_COMBO_IDLE_MAX_MS,
#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
            },
        .halves.funcs.encode = encode_halves,
    };

    add_storage_info(&info);
    add_firmware_identity(&info);
    read_halves();

    return SETTINGS_RESPONSE(get_info, info);
}

// Give the USB driver time to hand the last bytes of the response to the host
#define RESTART_DELAY K_MSEC(100)

static void restart_work_cb(struct k_work *work) { sys_reboot(RST_UF2); }

static K_WORK_DELAYABLE_DEFINE(restart_work, restart_work_cb);

static void restart_after_response(bool sent) {
    // Restart also when the response failed, since the user asked for it and the app may be gone
    LOG_INF("Restarting to the bootloader, response %s", sent ? "sent" : "failed");
    k_work_schedule(&restart_work, RESTART_DELAY);
}

#if PERIPHERAL_COUNT > 0 && HAS_BOOTLOADER_BEHAVIOR

static struct {
    uint8_t source;
    int err;
} peripheral_restart;

static void restart_peripheral_cb(struct k_work *work) {
    struct zmk_behavior_binding binding = {.behavior_dev = DEVICE_DT_NAME(BOOTLOADER_NODE)};
    struct zmk_behavior_binding_event event = {
        .timestamp = k_uptime_get(),
        .source = peripheral_restart.source,
    };

    peripheral_restart.err =
        zmk_split_central_invoke_behavior(peripheral_restart.source, &binding, event, true);

    if (peripheral_restart.err >= 0) {
        zmk_split_central_peripheral_restarting(peripheral_restart.source);
    }
}

static K_WORK_DEFINE(restart_peripheral_work, restart_peripheral_cb);

static zmk_settings_RestartResponse restart_peripheral(uint8_t source) {
    if (!zmk_split_central_peripheral_connected(source)) {
        return zmk_settings_RestartResponse_RESTART_ERR_NOT_CONNECTED;
    }

    // Send it on the key thread, the only one that may write to the buffer of the wired split
    struct k_work_sync sync;
    peripheral_restart.source = source;
    k_work_submit(&restart_peripheral_work);
    k_work_flush(&restart_peripheral_work, &sync);

    if (peripheral_restart.err < 0) {
        LOG_WRN("Failed to restart peripheral %d (%d)", source, peripheral_restart.err);
        return zmk_settings_RestartResponse_RESTART_ERR_GENERIC;
    }

    return zmk_settings_RestartResponse_RESTART_SENT;
}

#else

static zmk_settings_RestartResponse restart_peripheral(uint8_t source) {
    return zmk_settings_RestartResponse_RESTART_ERR_GENERIC;
}

#endif // PERIPHERAL_COUNT > 0 && HAS_BOOTLOADER_BEHAVIOR

zmk_studio_Response restart(const zmk_studio_Request *req) {
    uint32_t half = req->subsystem.settings.request_type.restart.half;

    if (half == CENTRAL_HALF_ID) {
        zmk_rpc_after_response(restart_after_response);
        return SETTINGS_RESPONSE(restart, zmk_settings_RestartResponse_RESTART_SENT);
    }

    if (half > PERIPHERAL_COUNT) {
        return SETTINGS_RESPONSE(restart, zmk_settings_RestartResponse_RESTART_ERR_INVALID_HALF);
    }

    return SETTINGS_RESPONSE(restart, restart_peripheral(half - 1));
}

ZMK_RPC_SUBSYSTEM_HANDLER(settings, get_info, ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(settings, restart, ZMK_STUDIO_RPC_HANDLER_SECURED);

#if IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

BUILD_ASSERT(CONFIG_ZMK_COMBO_RUNTIME_MAX_KEYS <=
                 ARRAY_SIZE(((zmk_settings_Combo *)0)->key_positions),
             "The combo message has no room for this many keys");

static bool read_combo(uint16_t slot, zmk_settings_Slot *message) {
    struct zmk_combo_config config;
    if (zmk_combo_get(slot, &config) < 0) {
        return false;
    }

    message->which_record = zmk_settings_Slot_combo_tag;
    message->record.combo = (zmk_settings_Combo){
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
    };

    for (int i = 0; i < config.key_count; i++) {
        message->record.combo.key_positions[i] = config.key_positions[i];
    }

    return true;
}

struct combo_change {
    uint16_t slot;
    struct zmk_combo_config config;
};

static int set_combo_cb(void *arg) {
    const struct combo_change *change = arg;

    return zmk_combo_set(change->slot, &change->config);
}

static zmk_settings_WriteSlotResponse write_combo(uint16_t slot,
                                                  const zmk_settings_WriteSlotRequest *request) {
    const zmk_settings_Combo *combo = &request->record.combo;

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

static const struct settings_slots combo_slots = {
    .feature = zmk_settings_FeatureId_FEATURE_COMBOS,
    .slot_count = CONFIG_ZMK_COMBO_RUNTIME_SLOTS,
    .write_tag = zmk_settings_WriteSlotRequest_combo_tag,
    .read = read_combo,
    .write = write_combo,
    .clear = zmk_combo_clear,
};

#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

/**
 * @brief Get how to handle the slots of a feature, or NULL for one that this firmware lacks or that
 *        has no slots here.
 */
static const struct settings_slots *find_slots(uint32_t feature) {
    static const struct settings_slots *const all_slots[] = {
#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
        &combo_slots,
#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
        &settings_key_actions_slots,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)
        &settings_hold_tap_global_slots,
        &settings_hold_tap_position_slots,
#endif // IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
        &settings_led_colors_slots,
        &settings_led_palette_slots,
        &settings_led_options_slots,
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
    };

    for (size_t i = 0; i < ARRAY_SIZE(all_slots); i++) {
        if (all_slots[i]->feature == feature) {
            return all_slots[i];
        }
    }

    return NULL;
}

// Bits of the range in the argument of the encoder
#define RANGE_FEATURE_SHIFT 24
#define RANGE_START_SHIFT 12
#define RANGE_MASK BIT_MASK(12)

BUILD_ASSERT(sizeof(uintptr_t) >= sizeof(uint32_t), "The range needs 32 bits");
BUILD_ASSERT(ZMK_KEYMAP_LEN <= RANGE_MASK, "The range has no room for this many key positions");
#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
BUILD_ASSERT(CONFIG_ZMK_COMBO_RUNTIME_SLOTS <= RANGE_MASK);
#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
BUILD_ASSERT(CONFIG_ZMK_KEY_ACTIONS_SLOTS <= RANGE_MASK);
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)

static bool encode_slots(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    // The range is in the argument itself, since the request is gone when the response is encoded
    uint32_t range = (uintptr_t)*arg;
    const struct settings_slots *slots = find_slots(range >> RANGE_FEATURE_SHIFT);
    uint32_t start = (range >> RANGE_START_SHIFT) & RANGE_MASK;
    uint32_t count = range & RANGE_MASK;

    for (uint32_t slot = start; slot < start + count; slot++) {
        zmk_settings_Slot message = {.slot = slot};
        if (!slots->read(slot, &message)) {
            continue;
        }

        if (!encode_message(stream, field, &zmk_settings_Slot_msg, &message)) {
            return false;
        }
    }

    return true;
}

zmk_studio_Response read_slots(const zmk_studio_Request *req) {
    const zmk_settings_ReadSlotsRequest *read_req =
        &req->subsystem.settings.request_type.read_slots;
    const struct settings_slots *slots = find_slots(read_req->feature);

    zmk_settings_ReadSlotsResponse resp = zmk_settings_ReadSlotsResponse_init_zero;

    if (!slots) {
        resp.status = zmk_settings_ReadSlotsStatus_READ_ERR_INVALID_FEATURE;
    } else if (read_req->start > slots->slot_count ||
               read_req->count > slots->slot_count - read_req->start) {
        resp.status = zmk_settings_ReadSlotsStatus_READ_ERR_INVALID_RANGE;
    } else {
        uint32_t range = (uint32_t)slots->feature << RANGE_FEATURE_SHIFT |
                         read_req->start << RANGE_START_SHIFT | read_req->count;
        resp.slots.funcs.encode = encode_slots;
        resp.slots.arg = (void *)(uintptr_t)range;
    }

    return SETTINGS_RESPONSE(read_slots, resp);
}

zmk_studio_Response write_slot(const zmk_studio_Request *req) {
    const zmk_settings_WriteSlotRequest *write_req =
        &req->subsystem.settings.request_type.write_slot;
    const struct settings_slots *slots = find_slots(write_req->feature);

    if (!slots) {
        return SETTINGS_RESPONSE(write_slot,
                                 zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_FEATURE);
    }

    if (write_req->which_record != slots->write_tag) {
        return SETTINGS_RESPONSE(write_slot, zmk_settings_WriteSlotResponse_WRITE_ERR_GENERIC);
    }

    if (write_req->slot >= slots->slot_count) {
        return SETTINGS_RESPONSE(write_slot, zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_SLOT);
    }

    zmk_settings_WriteSlotResponse status = slots->write(write_req->slot, write_req);
    if (status == zmk_settings_WriteSlotResponse_WRITE_OK) {
        zmk_settings_store_notify_unsaved();
    }

    return SETTINGS_RESPONSE(write_slot, status);
}

struct slot_clear {
    const struct settings_slots *slots;
    uint16_t slot;
};

static int clear_slot_cb(void *arg) {
    const struct slot_clear *clear = arg;

    return clear->slots->clear(clear->slot);
}

zmk_studio_Response clear_slot(const zmk_studio_Request *req) {
    const zmk_settings_ClearSlotRequest *clear_req =
        &req->subsystem.settings.request_type.clear_slot;
    struct slot_clear clear = {.slots = find_slots(clear_req->feature), .slot = clear_req->slot};

    if (!clear.slots) {
        return SETTINGS_RESPONSE(clear_slot,
                                 zmk_settings_ClearSlotResponse_CLEAR_ERR_INVALID_FEATURE);
    }

    if (clear_req->slot >= clear.slots->slot_count) {
        return SETTINGS_RESPONSE(clear_slot, zmk_settings_ClearSlotResponse_CLEAR_ERR_INVALID_SLOT);
    }

    int err = zmk_settings_apply(clear_slot_cb, &clear);
    if (err < 0) {
        LOG_WRN("Failed to clear slot %d of feature %d (%d)", clear.slot, clear.slots->feature,
                err);
        return SETTINGS_RESPONSE(clear_slot, zmk_settings_ClearSlotResponse_CLEAR_ERR_GENERIC);
    }

    zmk_settings_store_notify_unsaved();

    return SETTINGS_RESPONSE(clear_slot, zmk_settings_ClearSlotResponse_CLEAR_OK);
}

ZMK_RPC_SUBSYSTEM_HANDLER(settings, read_slots, ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(settings, write_slot, ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(settings, clear_slot, ZMK_STUDIO_RPC_HANDLER_SECURED);

zmk_studio_Response backup_read(const zmk_studio_Request *req) {
    const zmk_settings_BackupReadRequest *read_req =
        &req->subsystem.settings.request_type.backup_read;

    zmk_settings_BackupReadResponse resp = zmk_settings_BackupReadResponse_init_zero;
    const uint8_t *record;
    int len = zmk_settings_store_backup_read(read_req->feature, read_req->slot, &record);

    if (len < 0) {
        resp.status = len == -ENOENT ? zmk_settings_BackupReadStatus_BACKUP_READ_ERR_INVALID_FEATURE
                                     : zmk_settings_BackupReadStatus_BACKUP_READ_ERR_INVALID_SLOT;
    } else if (read_req->offset > len) {
        resp.status = zmk_settings_BackupReadStatus_BACKUP_READ_ERR_INVALID_OFFSET;
    } else {
        resp.total_size = len;
        resp.data.size = MIN(len - read_req->offset, sizeof(resp.data.bytes));
        memcpy(resp.data.bytes, &record[read_req->offset], resp.data.size);
    }

    return SETTINGS_RESPONSE(backup_read, resp);
}

zmk_studio_Response backup_read_order(const zmk_studio_Request *req) {
    zmk_settings_LayerOrder resp = zmk_settings_LayerOrder_init_zero;
    BUILD_ASSERT(sizeof(resp.layer_order.bytes) == ZMK_KEYMAP_STORED_ORDER_LEN);

    // Leave out the layers that only a larger firmware has
    zmk_keymap_get_stored_order(resp.layer_order.bytes, NULL);
    resp.layer_order.size = ZMK_KEYMAP_STORED_ORDER_LEN;

    return SETTINGS_RESPONSE(backup_read_order, resp);
}

zmk_studio_Response restore_begin(const zmk_studio_Request *req) {
    return SETTINGS_RESPONSE(restore_begin,
                             (zmk_settings_RestoreStatus)zmk_settings_store_restore_begin());
}

zmk_studio_Response restore_write(const zmk_studio_Request *req) {
    const zmk_settings_RestoreWriteRequest *write_req =
        &req->subsystem.settings.request_type.restore_write;

    enum zmk_settings_restore_status status =
        zmk_settings_store_restore_write(write_req->feature, write_req->slot, write_req->offset,
                                         write_req->data.bytes, write_req->data.size);

    return SETTINGS_RESPONSE(restore_write, (zmk_settings_RestoreStatus)status);
}

/**
 * @brief Get the behavior that a restore must leave on a key, or -1. Without it the app could never
 *        change or restore anything again.
 */
static int32_t get_unlock_behavior_id(void) {
#if IS_ENABLED(CONFIG_ZMK_STUDIO_LOCKING) && DT_HAS_COMPAT_STATUS_OKAY(zmk_behavior_studio_unlock)
    return zmk_behavior_get_local_id(DEVICE_DT_NAME(DT_INST(0, zmk_behavior_studio_unlock)));
#else
    return -1;
#endif
}

zmk_studio_Response restore_commit(const zmk_studio_Request *req) {
    const zmk_settings_RestoreCommitRequest *commit_req =
        &req->subsystem.settings.request_type.restore_commit;

    struct zmk_settings_restore_result result = zmk_settings_store_restore_commit(
        commit_req->layer_order.bytes, commit_req->layer_order.size, get_unlock_behavior_id());
    zmk_settings_store_notify_unsaved();

    zmk_settings_RestoreCommitResponse resp = {
        .status = (zmk_settings_RestoreStatus)result.status,
        .feature = result.feature,
        .slot = result.slot,
    };

    return SETTINGS_RESPONSE(restore_commit, resp);
}

ZMK_RPC_SUBSYSTEM_HANDLER(settings, backup_read, ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(settings, backup_read_order, ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(settings, restore_begin, ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(settings, restore_write, ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(settings, restore_commit, ZMK_STUDIO_RPC_HANDLER_SECURED);

#endif // IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)
