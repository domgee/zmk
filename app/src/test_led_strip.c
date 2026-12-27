/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_test_led_strip

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/poweroff.h>

#include <zmk/hid_indicators.h>
#include <zmk/rgb_underglow.h>
#include <zmk/split/transport/central.h>
#include <zmk/usb.h>

#include "test_leds.h"

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
#include <zmk/led_display.h>
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define BUS_NODE DT_INST_BUS(0)
#define CHAIN_LENGTH DT_INST_PROP(0, chain_length)

static const struct gpio_dt_spec power = GPIO_DT_SPEC_INST_GET(0, power_gpios);

static struct led_rgb last_frame[CHAIN_LENGTH];
static bool has_last_frame;
static uint32_t repeats;

static bool is_power_on(void) { return gpio_emul_output_get(power.port, power.pin) > 0; }

static bool is_bus_active(void) {
    enum pm_device_state state = PM_DEVICE_STATE_ACTIVE;
#if IS_ENABLED(CONFIG_PM_DEVICE)
    pm_device_state_get(DEVICE_DT_GET(BUS_NODE), &state);
#endif // IS_ENABLED(CONFIG_PM_DEVICE)

    return state == PM_DEVICE_STATE_ACTIVE;
}

static void log_repeats(void) {
    if (repeats > 0) {
        LOG_INF("led_test: same frame %d more times", repeats);
        repeats = 0;
    }
}

static void log_frame(void) {
    // The console cuts lines at 255 characters
    char text[220] = "";
    size_t len = 0;

    for (int start = 0; start < CHAIN_LENGTH;) {
        const struct led_rgb *color = &last_frame[start];
        int end = start + 1;
        while (end < CHAIN_LENGTH && last_frame[end].r == color->r &&
               last_frame[end].g == color->g && last_frame[end].b == color->b) {
            end++;
        }

        len += snprintf(&text[len], sizeof(text) - len, " %dx%d,%d,%d", end - start, color->r,
                        color->g, color->b);
        __ASSERT(len < sizeof(text), "The frame is too long for the log");
        start = end;
    }

    LOG_INF("led_test: frame%s", text);
}

static int test_strip_update_rgb(const struct device *dev, struct led_rgb *pixels,
                                 size_t num_pixels) {
    __ASSERT(num_pixels == CHAIN_LENGTH, "The frame has another length than the strip");

    if (!is_power_on() || !is_bus_active()) {
        log_repeats();
        LOG_INF("led_test: frame lost, power %s, bus %s", is_power_on() ? "on" : "off",
                is_bus_active() ? "on" : "off");
        has_last_frame = false;
        return 0;
    }

    bool is_same = has_last_frame;
    for (int i = 0; i < CHAIN_LENGTH; i++) {
        is_same = is_same && pixels[i].r == last_frame[i].r && pixels[i].g == last_frame[i].g &&
                  pixels[i].b == last_frame[i].b;
        last_frame[i] = pixels[i];
    }
    has_last_frame = true;

    if (is_same) {
        repeats++;
        return 0;
    }

    log_repeats();
    log_frame();
    return 0;
}

static int test_strip_update_channels(const struct device *dev, uint8_t *channels,
                                      size_t num_channels) {
    return -ENOTSUP;
}

static const struct led_strip_driver_api test_strip_api = {
    .update_rgb = test_strip_update_rgb,
    .update_channels = test_strip_update_channels,
};

static bool is_sleep_blocked;

void zmk_test_leds_block_sleep(bool blocked) {
    LOG_INF("led_test: sleep %s", blocked ? "blocked" : "allowed");
    is_sleep_blocked = blocked;
}

static int test_strip_pm_action(const struct device *dev, enum pm_device_action action) {
    if (action == PM_DEVICE_ACTION_SUSPEND && is_sleep_blocked) {
        LOG_INF("led_test: sleep aborted");
        return -EBUSY;
    }

    return 0;
}

PM_DEVICE_DT_INST_DEFINE(0, test_strip_pm_action);
DEVICE_DT_INST_DEFINE(0, NULL, PM_DEVICE_DT_INST_GET(0), NULL, NULL, POST_KERNEL,
                      CONFIG_LED_STRIP_INIT_PRIORITY, &test_strip_api);

static uint32_t bus_failures;

void zmk_test_leds_fail_bus(uint32_t count) { bus_failures = count; }

static int test_bus_pm_action(const struct device *dev, enum pm_device_action action) {
    switch (action) {
    case PM_DEVICE_ACTION_RESUME:
        if (bus_failures > 0) {
            bus_failures--;
            LOG_INF("led_test: bus fails");
            return -EIO;
        }

        LOG_INF("led_test: bus on");
        return 0;
    case PM_DEVICE_ACTION_SUSPEND:
        log_repeats();
        LOG_INF("led_test: bus off");
        // The LEDs lose their colours with the power, so log the next frame in full
        has_last_frame = false;
        return 0;
    default:
        return -ENOTSUP;
    }
}

PM_DEVICE_DT_DEFINE(BUS_NODE, test_bus_pm_action);
DEVICE_DT_DEFINE(BUS_NODE, NULL, PM_DEVICE_DT_GET(BUS_NODE), NULL, NULL, POST_KERNEL,
                 CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);

void zmk_test_leds_log(void) {
    log_repeats();

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
    LOG_INF("led_test: power %s, bus %s, timer %s, tick %s, timeout %s",
            is_power_on() ? "on" : "off", is_bus_active() ? "on" : "off",
            zmk_rgb_underglow_test_is_timer_running() ? "running" : "stopped",
            zmk_rgb_underglow_test_is_tick_pending() ? "pending" : "none",
            zmk_led_display_test_is_timeout_pending() ? "pending" : "none");
#else
    LOG_INF("led_test: power %s, bus %s, timer %s, tick %s", is_power_on() ? "on" : "off",
            is_bus_active() ? "on" : "off",
            zmk_rgb_underglow_test_is_timer_running() ? "running" : "stopped",
            zmk_rgb_underglow_test_is_tick_pending() ? "pending" : "none");
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
}

static int test_strip_delay_init(void) {
    k_msleep(DT_INST_PROP(0, init_delay_ms));
    return 0;
}

SYS_INIT(test_strip_delay_init, APPLICATION, 99);

void zmk_test_leds_put_state(const uint32_t *args) {
    // The layout that every firmware for this keyboard shares
    const struct {
        uint16_t hue;
        uint8_t saturation;
        uint8_t brightness;
        uint8_t speed;
        uint8_t effect;
        uint16_t animation_step;
        uint8_t on;
        uint8_t reserved[3];
    } state = {
        .hue = 120,
        .saturation = 100,
        .brightness = args[2],
        .speed = 3,
        .effect = args[1],
        .animation_step = 1000,
        .on = args[0],
    };
    BUILD_ASSERT(sizeof(state) == 12, "The saved underglow has another size");

    int err = settings_save_one("rgb/underglow/state", &state, sizeof(state));

    if (err == 0 && args[3] > 0) {
        const uint8_t mode[] = {args[3], args[4]};
        err = settings_save_one("rgb/underglow/mode", mode, sizeof(mode));
    }

    LOG_INF("led_test: put state: %d", err);
}

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)

void zmk_test_leds_set_display(const uint32_t *args) {
    // Repeated along the strip. 0xFF stands for no color.
    static const uint8_t patterns[][4] = {
        {1, 2, 3, 0xFF}, {1, 1, 1, 1}, {0xFF, 0, 0xFF, 0}, {4, 4, 4, 4}};
    static const struct zmk_led_rgb palettes[][ZMK_LED_PALETTE_COLORS] = {
        {{0, 0, 0}, {255, 255, 255}, {255, 0, 0}, {0, 200, 50}, {30, 30, 30}},
        {{0, 0, 0}, {0, 0, 255}, {255, 0, 0}, {0, 200, 50}, {30, 30, 30}},
    };
    static const struct zmk_led_effect effects[] = {
        {.color = {.h = 0, .s = 100, .b = 100}, .effect = 1, .speed = 3},
        {.color = {.h = 120, .s = 100, .b = 100}, .effect = 1, .speed = 3},
        {.color = {.h = 240, .s = 100, .b = 50}, .effect = 0, .speed = 3},
        {.color = {.h = 240, .s = 100, .b = 50}, .effect = 4, .speed = 3},
        {.color = {.h = 0, .s = 100, .b = 100}, .effect = 2, .speed = 3},
    };

    __ASSERT(args[2] <= ARRAY_SIZE(patterns) && args[3] <= ARRAY_SIZE(palettes) &&
                 args[4] <= ARRAY_SIZE(effects),
             "The test has no such display");

    uint8_t picture[CHAIN_LENGTH];
    if (args[2] > 0) {
        for (int i = 0; i < CHAIN_LENGTH; i++) {
            picture[i] = patterns[args[2] - 1][i % 4];
        }
    }

    int err = zmk_rgb_underglow_set_display(&(struct zmk_led_display){
        .show = args[0],
        .forced = args[1] != 0,
        .picture = args[2] > 0 ? picture : NULL,
        .palette = args[3] > 0 ? palettes[args[3] - 1] : NULL,
        .effect = args[4] > 0 ? &effects[args[4] - 1] : NULL,
    });
    LOG_INF("led_test: display %d %d %d %d %d: %d", args[0], args[1], args[2], args[3], args[4],
            err);
}

// Write the palette indexes of a picture as runs, with - for an LED without a color
static void print_picture(const uint8_t *picture, size_t led_count, char *text, size_t size) {
    size_t len = 0;

    text[0] = '\0';
    for (size_t start = 0; start < led_count;) {
        size_t end = start + 1;
        while (end < led_count && picture[end] == picture[start]) {
            end++;
        }

        if (picture[start] < ZMK_LED_PALETTE_COLORS) {
            len += snprintf(&text[len], size - len, " %dx%d", (int)(end - start), picture[start]);
        } else {
            len += snprintf(&text[len], size - len, " %dx-", (int)(end - start));
        }

        __ASSERT(len < size, "The picture is too long for the log");
        start = end;
    }
}

void zmk_test_leds_log_peripheral(const struct zmk_led_display *display, size_t led_count) {
    static struct zmk_led_rgb last_palette[ZMK_LED_PALETTE_COLORS];
    // The console cuts lines at 255 characters
    char text[220];
    static struct zmk_led_effect last_effect;
    const struct zmk_led_effect *effect = display->effect;

    // The peripheral follows these values, whatever it shows
    if (memcmp(&last_effect, effect, sizeof(last_effect)) != 0) {
        last_effect = *effect;
        LOG_INF("led_test: right state: effect %d, color %d %d %d, speed %d", effect->effect,
                effect->color.h, effect->color.s, effect->color.b, effect->speed);
    }

    switch (display->show) {
    case ZMK_LED_SHOW_DARK:
        LOG_INF("led_test: right dark");
        return;
    case ZMK_LED_SHOW_EFFECT:
        LOG_INF("led_test: right effect");
        return;
    case ZMK_LED_SHOW_PICTURE:
        break;
    default:
        LOG_INF("led_test: right show %d", display->show);
        return;
    }

    if (memcmp(last_palette, display->palette, sizeof(last_palette)) != 0) {
        size_t len = 0;

        memcpy(last_palette, display->palette, sizeof(last_palette));
        for (int i = 0; i < ZMK_LED_PALETTE_COLORS; i++) {
            len += snprintf(&text[len], sizeof(text) - len, " %d,%d,%d", last_palette[i].r,
                            last_palette[i].g, last_palette[i].b);
            __ASSERT(len < sizeof(text), "The palette is too long for the log");
        }

        LOG_INF("led_test: right palette%s", text);
    }

    print_picture(display->picture, led_count, text, sizeof(text));
    LOG_INF("led_test: right picture%s%s", text, display->forced ? ", forced" : "");
}

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

#if IS_ENABLED(CONFIG_ZMK_TEST_SPLIT_FALLBACK_TRANSPORT)

// Stand in for Bluetooth, the transport that is left when the cable is out
static int test_transport_send_command(uint8_t source,
                                       struct zmk_split_transport_central_command cmd) {
    return 0;
}

static int test_transport_get_source_ids(uint8_t *sources) { return 0; }

static const struct zmk_split_transport_central_api test_transport_api = {
    .send_command = test_transport_send_command,
    .get_available_source_ids = test_transport_get_source_ids,
};

ZMK_SPLIT_TRANSPORT_CENTRAL_REGISTER(test_transport, &test_transport_api, 99);

#endif // IS_ENABLED(CONFIG_ZMK_TEST_SPLIT_FALLBACK_TRANSPORT)

#if IS_ENABLED(CONFIG_POWEROFF)

FUNC_NORETURN void z_sys_poweroff(void) {
    zmk_test_leds_log();
    LOG_INF("led_test: asleep");
    exit(0);
}

#endif // IS_ENABLED(CONFIG_POWEROFF)

#if !IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)

// The real one keeps the indicators per endpoint, and a build without USB and Bluetooth has none.
// Caps Lock is on.
zmk_hid_indicators_t zmk_hid_indicators_get_current_profile(void) { return BIT(1); }

#endif // !IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)

#if !IS_ENABLED(CONFIG_USB_DEVICE_STACK)

// The status asks for the state of the USB connection also in a build without USB
enum zmk_usb_conn_state zmk_usb_get_conn_state(void) { return ZMK_USB_CONN_NONE; }

#endif // !IS_ENABLED(CONFIG_USB_DEVICE_STACK)
