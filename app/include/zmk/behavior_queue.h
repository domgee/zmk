/*
 * Copyright (c) 2022 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zephyr/kernel.h>
#include <stdint.h>
#include <zmk/behavior.h>

int zmk_behavior_queue_add(const struct zmk_behavior_binding_event *event,
                           const struct zmk_behavior_binding behavior, bool press, uint32_t wait);

/**
 * @brief Whether a queued behavior waits for its turn or is being invoked, such as the steps of a
 *        macro. Runs on the key thread.
 */
bool zmk_behavior_queue_is_busy(void);
