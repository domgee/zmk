/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_ext_power_generic

#include <stdio.h>
#include <zephyr/device.h>
#include <zephyr/pm/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/drivers/gpio.h>

#include <drivers/ext_power.h>

#include <zmk/ext_power_generic.h>
#include <zmk/rgb_underglow.h>

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

struct ext_power_generic_config {
    const struct gpio_dt_spec *control;
    const size_t control_gpios_count;
    const uint16_t init_delay_ms;
};

struct ext_power_generic_data {
    // Requested state, the one that is saved
    bool status;
    // Real state of the pins, which zmk_ext_power_generic_set_unsaved changes too
    bool is_on;
    // Uptime of the last change from off to on
    int64_t on_since;
    // Keep the pins, is_on and on_since in step when two threads switch the power
    struct k_mutex lock;
#if IS_ENABLED(CONFIG_SETTINGS)
    bool settings_init;
#endif
};

#if IS_ENABLED(CONFIG_SETTINGS)
static void ext_power_save_state_work(struct k_work *work) {
    char setting_path[40];
    const struct device *ext_power = DEVICE_DT_GET(DT_DRV_INST(0));
    struct ext_power_generic_data *data = ext_power->data;

    snprintf(setting_path, sizeof(setting_path), "ext_power/state/%s", ext_power->name);
    LOG_DBG("Save external power as %s", data->status ? "on" : "off");
    settings_save_one(setting_path, &data->status, sizeof(data->status));
}

static struct k_work_delayable ext_power_save_work;
#endif

int ext_power_save_state(void) {
#if IS_ENABLED(CONFIG_SETTINGS)
    int ret = k_work_reschedule(&ext_power_save_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE));
    return MIN(ret, 0);
#else
    return 0;
#endif
}

static int set_pins(const struct device *dev, bool on) {
    struct ext_power_generic_data *data = dev->data;
    const struct ext_power_generic_config *config = dev->config;
    int err = 0;

    k_mutex_lock(&data->lock, K_FOREVER);

    for (int i = 0; i < config->control_gpios_count; i++) {
        const struct gpio_dt_spec *gpio = &config->control[i];
        if (gpio_pin_set_dt(gpio, on)) {
            LOG_WRN("Failed to %s ext-power control pin %d", on ? "set" : "clear", i);
            err = -EIO;
            break;
        }
    }

    if (err == 0) {
        if (on && !data->is_on) {
            data->on_since = k_uptime_get();
        }

        data->is_on = on;
        LOG_DBG("External power is %s", on ? "on" : "off");
    }

    k_mutex_unlock(&data->lock);

    return err;
}

static int save_request(const struct device *dev, bool on) {
    struct ext_power_generic_data *data = dev->data;

    data->status = on;

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    // The LEDs can need the power in the other state
    zmk_rgb_underglow_power_changed();
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

    return ext_power_save_state();
}

static int ext_power_generic_enable(const struct device *dev) {
    int err = set_pins(dev, true);
    if (err) {
        return err;
    }

    return save_request(dev, true);
}

static int ext_power_generic_disable(const struct device *dev) {
    int err = set_pins(dev, false);
    if (err) {
        return err;
    }

    return save_request(dev, false);
}

int zmk_ext_power_generic_set_unsaved(const struct device *dev, bool on) {
    return set_pins(dev, on);
}

bool zmk_ext_power_generic_is_on(const struct device *dev) {
    const struct ext_power_generic_data *data = dev->data;
    return data->is_on;
}

int64_t zmk_ext_power_generic_on_since(const struct device *dev) {
    struct ext_power_generic_data *data = dev->data;

    k_mutex_lock(&data->lock, K_FOREVER);
    int64_t on_since = data->on_since;
    k_mutex_unlock(&data->lock);

    return on_since;
}

static int ext_power_generic_get(const struct device *dev) {
    struct ext_power_generic_data *data = dev->data;
    return data->status;
}

#if IS_ENABLED(CONFIG_SETTINGS)
static int ext_power_settings_set_status(const struct device *dev, size_t len,
                                         settings_read_cb read_cb, void *cb_arg) {
    struct ext_power_generic_data *data = dev->data;

    if (len != sizeof(data->status)) {
        return -EINVAL;
    }

    int rc = read_cb(cb_arg, &data->status, sizeof(data->status));
    if (rc >= 0) {
        data->settings_init = true;

        if (data->status) {
            ext_power_generic_enable(dev);
        } else {
            ext_power_generic_disable(dev);
        }

        return 0;
    }
    return rc;
}

static int ext_power_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                                  void *cb_arg) {
    const struct device *ext_power = DEVICE_DT_GET(DT_DRV_INST(0));

    const char *next;
    if (settings_name_steq(name, ext_power->name, &next) && !next) {
        return ext_power_settings_set_status(ext_power, len, read_cb, cb_arg);
    }

    return -ENOENT;
}

static int ext_power_settings_commit() {
    const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
    struct ext_power_generic_data *data = dev->data;

    if (!data->settings_init) {

        data->status = true;
        k_work_schedule(&ext_power_save_work, K_NO_WAIT);

        if (IS_ENABLED(CONFIG_ZMK_EXT_POWER_START)) {
            ext_power_enable(dev);
        } else {
            ext_power_disable(dev);
        }
    }

    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(ext_power, "ext_power/state", NULL, ext_power_settings_set,
                               ext_power_settings_commit, NULL);

#endif

static int ext_power_generic_init(const struct device *dev) {
    const struct ext_power_generic_config *config = dev->config;
    struct ext_power_generic_data *data = dev->data;

    k_mutex_init(&data->lock);

    for (int i = 0; i < config->control_gpios_count; i++) {
        const struct gpio_dt_spec *gpio = &config->control[i];
        if (gpio_pin_configure_dt(gpio, GPIO_OUTPUT_INACTIVE)) {
            LOG_ERR("Failed to configure ext-power control pin %d", i);
            return -EIO;
        }
    }

#if IS_ENABLED(CONFIG_SETTINGS)
    k_work_init_delayable(&ext_power_save_work, ext_power_save_state_work);
#endif

    // Set to default state by default. This may change again once settings load.
    if (IS_ENABLED(CONFIG_ZMK_EXT_POWER_START)) {
        ext_power_enable(dev);
    } else {
        ext_power_disable(dev);
    }

    if (config->init_delay_ms) {
        k_msleep(config->init_delay_ms);
    }

    return 0;
}

#ifdef CONFIG_PM_DEVICE
static int ext_power_generic_pm_action(const struct device *dev, enum pm_device_action action) {
    switch (action) {
    case PM_DEVICE_ACTION_RESUME:
        ext_power_generic_enable(dev);
        return 0;
    case PM_DEVICE_ACTION_SUSPEND:
        ext_power_generic_disable(dev);
        return 0;
    default:
        return -ENOTSUP;
    }
}
#endif /* CONFIG_PM_DEVICE */

static const struct gpio_dt_spec ext_power_control_gpios[DT_INST_PROP_LEN(0, control_gpios)] = {
    DT_INST_FOREACH_PROP_ELEM_SEP(0, control_gpios, GPIO_DT_SPEC_GET_BY_IDX, (, ))};

static const struct ext_power_generic_config config = {
    .control = ext_power_control_gpios,
    .control_gpios_count = DT_INST_PROP_LEN(0, control_gpios),
    .init_delay_ms = DT_INST_PROP_OR(0, init_delay_ms, 0)};

static struct ext_power_generic_data data = {
    .status = false,
#if IS_ENABLED(CONFIG_SETTINGS)
    .settings_init = false,
#endif
};

static const struct ext_power_api api = {.enable = ext_power_generic_enable,
                                         .disable = ext_power_generic_disable,
                                         .get = ext_power_generic_get};

#define ZMK_EXT_POWER_INIT_PRIORITY 81

PM_DEVICE_DT_INST_DEFINE(0, ext_power_generic_pm_action);
DEVICE_DT_INST_DEFINE(0, ext_power_generic_init, PM_DEVICE_DT_INST_GET(0), &data, &config,
                      POST_KERNEL, ZMK_EXT_POWER_INIT_PRIORITY, &api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
