/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/kernel.h>

#include <zmk/settings_store.h>

static struct {
    int (*fn)(void *arg);
    void *arg;
    int result;
} change;

static K_SEM_DEFINE(change_done, 0, 1);

static void apply_change_cb(struct k_work *work) {
    change.result = change.fn(change.arg);
    k_sem_give(&change_done);
}

static K_WORK_DEFINE(apply_change_work, apply_change_cb);

bool zmk_settings_is_key_thread(void) {
    return k_current_get() == k_work_queue_thread_get(&k_sys_work_q);
}

int zmk_settings_apply(int (*fn)(void *arg), void *arg) {
    if (zmk_settings_is_key_thread()) {
        return fn(arg);
    }

    // The store lock allows one caller at a time
    change.fn = fn;
    change.arg = arg;
    k_work_submit(&apply_change_work);
    k_sem_take(&change_done, K_FOREVER);

    return change.result;
}
