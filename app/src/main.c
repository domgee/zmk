/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/settings/settings.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(zmk, CONFIG_ZMK_LOG_LEVEL);

#include <zmk/rgb_underglow.h>

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
#include <zmk/led_display.h>
#endif
#include <zmk/settings_store.h>

#if IS_ENABLED(CONFIG_ZMK_DISPLAY)

#include <zmk/display.h>
#include <lvgl.h>

#endif

int main(void) {
    LOG_INF("Welcome to ZMK!\n");

#if IS_ENABLED(CONFIG_SETTINGS)
    settings_subsys_init();
    settings_load();
#endif

#if IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)
    zmk_settings_store_boot();
#endif

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
    // Decide what the LEDs show now that everything is loaded, before the first frame
    zmk_led_display_request();
#endif

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    zmk_rgb_underglow_start();
#endif

#ifdef CONFIG_ZMK_DISPLAY
    zmk_display_init();

#if IS_ENABLED(CONFIG_ARCH_POSIX)
    // Workaround for an SDL display issue:
    // https://github.com/zephyrproject-rtos/zephyr/issues/71410
    while (1) {
        lv_task_handler();
        k_sleep(K_MSEC(10));
    }
#endif

#endif /* CONFIG_ZMK_DISPLAY */

    return 0;
}
