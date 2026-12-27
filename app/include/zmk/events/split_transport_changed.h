/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zephyr/kernel.h>
#include <zmk/event_manager.h>

/**
 * @brief The halves use another transport from now on.
 *
 * The first one is raised while the system starts, when it selects a transport.
 */
struct zmk_split_transport_changed {
    bool wired;
};

ZMK_EVENT_DECLARE(zmk_split_transport_changed);
