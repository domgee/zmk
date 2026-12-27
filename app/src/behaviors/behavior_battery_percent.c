/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_battery_percent

#include <zephyr/device.h>
#include <zephyr/logging/log.h>

#include <drivers/behavior.h>

#include <dt-bindings/zmk/battery_percent.h>

#include <zmk/behavior.h>
#include <zmk/led_display.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

// Name the halves as the board does, as far as it tells
#ifdef CONFIG_ZMK_STUDIO_HALF_NAME_CENTRAL
#define CENTRAL_NAME CONFIG_ZMK_STUDIO_HALF_NAME_CENTRAL
#define PERIPHERAL_NAME CONFIG_ZMK_STUDIO_HALF_NAME_PERIPHERAL
#else
#define CENTRAL_NAME "Central"
#define PERIPHERAL_NAME "Peripheral"
#endif // CONFIG_ZMK_STUDIO_HALF_NAME_CENTRAL

static const struct behavior_parameter_value_metadata half_values[] = {
    {
        .value = BATT_PCT_CENTRAL,
        .display_name = CENTRAL_NAME,
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
    },
    {
        .value = BATT_PCT_PERIPHERAL,
        .display_name = PERIPHERAL_NAME,
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
    },
};

static const struct behavior_parameter_metadata_set half_set = {
    .param1_values = half_values,
    .param1_values_len = ARRAY_SIZE(half_values),
};

static const struct behavior_parameter_metadata metadata = {
    .sets_len = 1,
    .sets = &half_set,
};

#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

// The position and the time stamp are those of the key press, also when a combo or a hold-tap runs
// this later. The LEDs tell by them which presses were this key.
static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    zmk_led_display_battery_key_pressed(binding->param1, event.position, event.timestamp);

    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    zmk_led_display_battery_key_released(event.position);

    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_battery_percent_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
    .locality = BEHAVIOR_LOCALITY_CENTRAL,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .parameter_metadata = &metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &behavior_battery_percent_driver_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
