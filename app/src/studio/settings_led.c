/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

#include <zmk/keymap.h>
#include <zmk/led_colors.h>
#include <zmk/led_display.h>
#include <zmk/matrix.h>
#include <zmk/settings_store.h>
#include <zmk/studio/rpc.h>

#include "settings_slots.h"

#define SETTINGS_RESPONSE(type, ...) ZMK_RPC_RESPONSE(settings, type, __VA_ARGS__)

BUILD_ASSERT((int)ZMK_SETTINGS_FEATURE_LED_COLORS ==
             (int)zmk_settings_FeatureId_FEATURE_LED_COLORS);
BUILD_ASSERT((int)ZMK_SETTINGS_FEATURE_LED_PALETTE ==
             (int)zmk_settings_FeatureId_FEATURE_LED_PALETTE);
BUILD_ASSERT((int)ZMK_SETTINGS_FEATURE_LED_OPTIONS ==
             (int)zmk_settings_FeatureId_FEATURE_LED_OPTIONS);
BUILD_ASSERT(ZMK_KEYMAP_LEN <= sizeof(((zmk_settings_LedLayerColors *)0)->colors.bytes),
             "The message for the colors of a layer has no room for this many keys");
BUILD_ASSERT(sizeof(((zmk_settings_LedPalette *)0)->rgb.bytes) == 3 * ZMK_LED_PALETTE_COLORS,
             "The palette message has another number of colors");
BUILD_ASSERT(ARRAY_SIZE(((zmk_settings_LedOptions *)0)->digit_positions) == ZMK_LED_DIGIT_COUNT,
             "The options message has another number of digit keys");

// A layer that is not in the order has no slot to read. One without colors reports that for every
// key, so the app can tell it from a layer that it could not read.
static bool read_layer(uint16_t layer_id, zmk_settings_Slot *message) {
    if (!zmk_keymap_layer_in_order(layer_id)) {
        return false;
    }

    message->which_record = zmk_settings_Slot_led_layer_colors_tag;
    message->record.led_layer_colors.colors.size = ZMK_KEYMAP_LEN;
    memcpy(message->record.led_layer_colors.colors.bytes, zmk_led_colors_get_layer(layer_id),
           ZMK_KEYMAP_LEN);

    return true;
}

struct layer_change {
    zmk_keymap_layer_id_t layer_id;
    const uint8_t *colors;
};

static int set_layer_cb(void *arg) {
    const struct layer_change *change = arg;

    return zmk_led_colors_set_layer(change->layer_id, change->colors);
}

static zmk_settings_WriteSlotResponse write_layer(uint16_t layer_id,
                                                  const zmk_settings_WriteSlotRequest *request) {
    const zmk_settings_LedLayerColors *record = &request->record.led_layer_colors;

    if (record->colors.size != ZMK_KEYMAP_LEN) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_KEYS;
    }

    if (!zmk_led_colors_check_layer(record->colors.bytes, record->colors.size)) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_PARAMETERS;
    }

    struct layer_change change = {.layer_id = layer_id, .colors = record->colors.bytes};
    int err = zmk_settings_apply(set_layer_cb, &change);
    if (err == -ENOENT) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_LAYERS;
    }

    if (err < 0) {
        LOG_WRN("Failed to set the LED colors of layer %d (%d)", layer_id, err);
        return zmk_settings_WriteSlotResponse_WRITE_ERR_GENERIC;
    }

    return zmk_settings_WriteSlotResponse_WRITE_OK;
}

static int clear_layer(uint16_t layer_id) { return zmk_led_colors_clear_layer(layer_id); }

const struct settings_slots settings_led_colors_slots = {
    .feature = zmk_settings_FeatureId_FEATURE_LED_COLORS,
    .slot_count = ZMK_KEYMAP_LAYERS_LEN,
    .write_tag = zmk_settings_WriteSlotRequest_led_layer_colors_tag,
    .read = read_layer,
    .write = write_layer,
    .clear = clear_layer,
};

static bool read_palette(uint16_t slot, zmk_settings_Slot *message) {
    const struct zmk_led_rgb *palette = zmk_led_colors_get_palette();

    message->which_record = zmk_settings_Slot_led_palette_tag;
    message->record.led_palette.rgb.size = 3 * ZMK_LED_PALETTE_COLORS;

    for (int i = 0; i < ZMK_LED_PALETTE_COLORS; i++) {
        uint8_t *out = &message->record.led_palette.rgb.bytes[3 * i];
        out[0] = palette[i].r;
        out[1] = palette[i].g;
        out[2] = palette[i].b;
    }

    return true;
}

static int set_palette_cb(void *palette) { return zmk_led_colors_set_palette(palette); }

static zmk_settings_WriteSlotResponse write_palette(uint16_t slot,
                                                    const zmk_settings_WriteSlotRequest *request) {
    const zmk_settings_LedPalette *record = &request->record.led_palette;

    if (record->rgb.size != 3 * ZMK_LED_PALETTE_COLORS) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_PARAMETERS;
    }

    struct zmk_led_rgb palette[ZMK_LED_PALETTE_COLORS];
    for (int i = 0; i < ZMK_LED_PALETTE_COLORS; i++) {
        const uint8_t *in = &record->rgb.bytes[3 * i];
        palette[i] = (struct zmk_led_rgb){.r = in[0], .g = in[1], .b = in[2]};
    }

    int err = zmk_settings_apply(set_palette_cb, palette);
    if (err < 0) {
        LOG_WRN("Failed to set the LED palette (%d)", err);
        return zmk_settings_WriteSlotResponse_WRITE_ERR_GENERIC;
    }

    return zmk_settings_WriteSlotResponse_WRITE_OK;
}

static int clear_palette(uint16_t slot) { return zmk_led_colors_reset_palette(); }

const struct settings_slots settings_led_palette_slots = {
    .feature = zmk_settings_FeatureId_FEATURE_LED_PALETTE,
    .slot_count = 1,
    .write_tag = zmk_settings_WriteSlotRequest_led_palette_tag,
    .read = read_palette,
    .write = write_palette,
    .clear = clear_palette,
};

static bool read_options(uint16_t slot, zmk_settings_Slot *message) {
    const struct zmk_led_options *options = zmk_led_colors_get_options();

    message->which_record = zmk_settings_Slot_led_options_tag;
    message->record.led_options = (zmk_settings_LedOptions){
        .timeout_s = options->timeout_s,
        .digit_positions_count = ZMK_LED_DIGIT_COUNT,
        .tens_color = options->tens_color,
        .ones_color = options->ones_color,
        .both_color = options->both_color,
        .background_color = options->background_color,
    };

    for (int i = 0; i < ZMK_LED_DIGIT_COUNT; i++) {
        message->record.led_options.digit_positions[i] = options->digit_positions[i];
    }

    return true;
}

static int set_options_cb(void *options) { return zmk_led_colors_set_options(options); }

static zmk_settings_WriteSlotResponse write_options(uint16_t slot,
                                                    const zmk_settings_WriteSlotRequest *request) {
    const zmk_settings_LedOptions *record = &request->record.led_options;

    if (record->digit_positions_count != ZMK_LED_DIGIT_COUNT) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_KEYS;
    }

    // Keep a value that does not fit out of range instead of cutting it to one that is in range
    struct zmk_led_options options = {
        .timeout_s = MIN(record->timeout_s, UINT16_MAX),
        .tens_color = MIN(record->tens_color, UINT8_MAX - 1),
        .ones_color = MIN(record->ones_color, UINT8_MAX - 1),
        .both_color = MIN(record->both_color, UINT8_MAX - 1),
        .background_color =
            record->background_color > UINT8_MAX ? UINT8_MAX - 1 : record->background_color,
    };

    for (int i = 0; i < ZMK_LED_DIGIT_COUNT; i++) {
        options.digit_positions[i] = MIN(record->digit_positions[i], UINT16_MAX);
    }

    uint32_t invalid = zmk_led_colors_check_options(&options);
    if (invalid & ZMK_LED_INVALID_TIMING) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_TIMING;
    }

    if (invalid & ZMK_LED_INVALID_KEYS) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_KEYS;
    }

    if (invalid & ZMK_LED_INVALID_PARAMETERS) {
        return zmk_settings_WriteSlotResponse_WRITE_ERR_INVALID_PARAMETERS;
    }

    int err = zmk_settings_apply(set_options_cb, &options);
    if (err < 0) {
        LOG_WRN("Failed to set the LED options (%d)", err);
        return zmk_settings_WriteSlotResponse_WRITE_ERR_GENERIC;
    }

    return zmk_settings_WriteSlotResponse_WRITE_OK;
}

static int clear_options(uint16_t slot) { return zmk_led_colors_reset_options(); }

const struct settings_slots settings_led_options_slots = {
    .feature = zmk_settings_FeatureId_FEATURE_LED_OPTIONS,
    .slot_count = 1,
    .write_tag = zmk_settings_WriteSlotRequest_led_options_tag,
    .read = read_options,
    .write = write_options,
    .clear = clear_options,
};

void settings_add_led_info(zmk_settings_Info *info) {
    info->limits.led_key_count = ZMK_KEYMAP_LEN;
    info->limits.led_palette_size = ZMK_LED_PALETTE_COLORS;
    info->limits.led_timeout_min_s = ZMK_LED_TIMEOUT_MIN_S;
    info->limits.led_timeout_max_s = ZMK_LED_TIMEOUT_MAX_S;
}

struct preview_change {
    bool active;
    zmk_keymap_layer_id_t layer_id;
    enum zmk_transport transport;
    uint32_t client;
};

static int set_preview_cb(void *arg) {
    const struct preview_change *change = arg;

    return zmk_led_display_set_preview(change->active, change->layer_id, change->transport,
                                       change->client);
}

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

static uint32_t test_preview_delay_ms;

void zmk_studio_test_delay_led_preview(uint32_t ms) { test_preview_delay_ms = ms; }

#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

zmk_studio_Response led_preview(const zmk_studio_Request *req) {
    const zmk_settings_LedPreviewRequest *preview_req =
        &req->subsystem.settings.request_type.led_preview;

    if (preview_req->active && preview_req->layer_id >= ZMK_KEYMAP_LAYERS_LEN) {
        return SETTINGS_RESPONSE(led_preview,
                                 zmk_settings_LedPreviewResponse_LED_PREVIEW_ERR_INVALID_LAYER);
    }

    // The preview ends with the client that asked for it
    struct preview_change change = {
        .active = preview_req->active,
        .layer_id = preview_req->active ? preview_req->layer_id : 0,
    };
    change.client = zmk_rpc_get_request_client(&change.transport);

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
    // Let a test change the client while the request waits for the key thread
    k_msleep(test_preview_delay_ms);
    test_preview_delay_ms = 0;
#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

    int err = zmk_settings_apply(set_preview_cb, &change);
    if (err == -ENOENT) {
        return SETTINGS_RESPONSE(led_preview,
                                 zmk_settings_LedPreviewResponse_LED_PREVIEW_ERR_INVALID_LAYER);
    }

    if (err < 0) {
        LOG_WRN("Failed to change the LED preview (%d)", err);
        return SETTINGS_RESPONSE(led_preview,
                                 zmk_settings_LedPreviewResponse_LED_PREVIEW_ERR_GENERIC);
    }

    return SETTINGS_RESPONSE(led_preview, zmk_settings_LedPreviewResponse_LED_PREVIEW_OK);
}

ZMK_RPC_SUBSYSTEM_HANDLER(settings, led_preview, ZMK_STUDIO_RPC_HANDLER_SECURED);
