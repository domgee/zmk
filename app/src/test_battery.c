/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_test_battery

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/logging/log.h>

#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>

#include "test_leds.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

static uint8_t battery_level = DT_INST_PROP(0, level);

void zmk_test_battery_set_level(uint8_t level) {
    LOG_INF("led_test: battery level %d", level);
    battery_level = level;
}

static int test_battery_fetch(const struct device *dev, enum sensor_channel chan) {
    return battery_level == ZMK_TEST_BATTERY_NO_LEVEL ? -EIO : 0;
}

static int test_battery_get(const struct device *dev, enum sensor_channel chan,
                            struct sensor_value *val) {
    if (chan != SENSOR_CHAN_GAUGE_STATE_OF_CHARGE) {
        return -ENOTSUP;
    }

    *val = (struct sensor_value){.val1 = battery_level};
    return 0;
}

static const struct sensor_driver_api test_battery_api = {
    .sample_fetch = test_battery_fetch,
    .channel_get = test_battery_get,
};

DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY,
                      &test_battery_api);

static int test_battery_listener(const zmk_event_t *eh) {
    LOG_INF("led_test: battery event %d", as_zmk_battery_state_changed(eh)->state_of_charge);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(test_battery, test_battery_listener);
ZMK_SUBSCRIPTION(test_battery, zmk_battery_state_changed);
