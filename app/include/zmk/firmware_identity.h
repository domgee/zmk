/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdint.h>

#include <zephyr/toolchain.h>

/**
 * @brief Marker in the first 4,096 bytes of the image. Tools find it by its magic in a firmware
 *        file, so a changed layout needs a new layout number. Strings are padded with zeros and
 *        end with at least one.
 */
struct zmk_firmware_identity {
    uint8_t magic[16];
    uint8_t layout;
    /** 0 is the half that runs the keymap, n is peripheral n */
    uint8_t half;
    uint16_t reserved;
    /** Seconds since 1970 in UTC */
    uint32_t built_at;
    char board[16];
    char variant[16];
    char build_id[40];
} __packed;

/**
 * @brief Get the identity of the running firmware.
 */
const struct zmk_firmware_identity *zmk_firmware_identity_get(void);
