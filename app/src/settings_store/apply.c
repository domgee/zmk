/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/kernel.h>

#include <zmk/settings_store.h>

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
#include <zmk/led_display.h>
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)

static struct {
    int (*fn)(void *arg);
    void *arg;
    int result;
} change;

static K_SEM_DEFINE(change_done, 0, 1);

// The LEDs show keys, layers, colors and options, and any of them can have changed
static void request_led_display(void) {
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
    zmk_led_display_request();
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
}

static void apply_change_cb(struct k_work *work) {
    change.result = change.fn(change.arg);
    request_led_display();
    k_sem_give(&change_done);
}

static K_WORK_DEFINE(apply_change_work, apply_change_cb);

bool zmk_settings_is_key_thread(void) {
    return k_current_get() == k_work_queue_thread_get(&k_sys_work_q);
}

int zmk_settings_apply(int (*fn)(void *arg), void *arg) {
    if (zmk_settings_is_key_thread()) {
        int result = fn(arg);
        request_led_display();

        return result;
    }

    // The store lock allows one caller at a time
    change.fn = fn;
    change.arg = arg;
    k_work_submit(&apply_change_work);
    k_sem_take(&change_done, K_FOREVER);

    return change.result;
}
