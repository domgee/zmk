/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <stddef.h>

#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include <zmk/firmware_identity.h>

#if defined(ZMK_FIRMWARE_IDENTITY_FILE)
#include ZMK_FIRMWARE_IDENTITY_FILE
#elif defined(CONFIG_ARCH_POSIX)
// Keep the values of the host tests fixed
#define ZMK_FIRMWARE_IDENTITY_BUILD_ID "test.build"
#define ZMK_FIRMWARE_IDENTITY_BUILT_AT 1700000000
#define ZMK_FIRMWARE_IDENTITY_VARIANT "studio"
#define ZMK_FIRMWARE_IDENTITY_BOARD "test"
#define ZMK_FIRMWARE_IDENTITY_HALF 0
#else
#error "Set ZMK_FIRMWARE_IDENTITY_FILE to a header with the identity of this build"
#endif

BUILD_ASSERT(sizeof(struct zmk_firmware_identity) == 96);
BUILD_ASSERT(offsetof(struct zmk_firmware_identity, built_at) == 20);
BUILD_ASSERT(offsetof(struct zmk_firmware_identity, board) == 24);
BUILD_ASSERT(offsetof(struct zmk_firmware_identity, variant) == 40);
BUILD_ASSERT(offsetof(struct zmk_firmware_identity, build_id) == 56);

#define ASSERT_FITS(value, field)                                                                  \
    BUILD_ASSERT(sizeof(value) <= sizeof(((struct zmk_firmware_identity *)0)->field),              \
                 "The " #field " is too long for the marker")

ASSERT_FITS(ZMK_FIRMWARE_IDENTITY_BOARD, board);
ASSERT_FITS(ZMK_FIRMWARE_IDENTITY_VARIANT, variant);
ASSERT_FITS(ZMK_FIRMWARE_IDENTITY_BUILD_ID, build_id);

static const struct zmk_firmware_identity identity __used __aligned(4)
    __attribute__((section(".zmk_firmware_identity"))) = {
        .magic = {0x5A, 0x4D, 0x4B, 0x2D, 0x46, 0x57, 0x49, 0x44, 0x9E, 0x31, 0xC4, 0x7A, 0x52,
                  0xD8, 0x0B, 0xE6},
        .layout = 1,
        .half = ZMK_FIRMWARE_IDENTITY_HALF,
        .built_at = sys_cpu_to_le32(ZMK_FIRMWARE_IDENTITY_BUILT_AT),
        .board = ZMK_FIRMWARE_IDENTITY_BOARD,
        .variant = ZMK_FIRMWARE_IDENTITY_VARIANT,
        .build_id = ZMK_FIRMWARE_IDENTITY_BUILD_ID,
};

const struct zmk_firmware_identity *zmk_firmware_identity_get(void) { return &identity; }
