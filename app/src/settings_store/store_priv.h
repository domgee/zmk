/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/fs/nvs.h>

#include <zmk/settings_store.h>

/*
 * Ids in the settings partition. The feature takes bits 10 to 15, the copy bit 9 and the slot the
 * rest. Feature 63 is never used, since NVS keeps 0xFFFF for itself.
 */
#define STORE_ID_HEADER 0x0001
#define STORE_ID_COMMIT 0x0002
#define STORE_ID_INTENT 0x0003
#define STORE_ID_RECORD(_feature, _copy, _slot) ((_feature) << 10 | (_copy) << 9 | (_slot))
#define STORE_MAX_SLOTS 512

// The settings backend uses only ids from 0x8000, so this one stays clear of it
#define MARKER_ID 0x5A53

#define HEADER_SIZE 16
#define HEADER_MAGIC 0x3153535A
#define HEADER_VERSION 1

#define MARKER_SIZE 16
#define MARKER_MAGIC 0x4D53535A
#define MARKER_VERSION 1

#define INTENT_SIZE 12
#define INTENT_MAGIC 0x49535A5A

#define STORE_PARTITION DT_CHOSEN(zmk_settings_partition)
#define STORE_FLASH_NODE DT_MTD_FROM_FIXED_PARTITION(STORE_PARTITION)

/**
 * @brief Delete the keymap entries and behavior ids that older firmware kept in the stock settings.
 */
void zmk_settings_store_delete_legacy_entries(void);

enum store_op {
    STORE_OP_READ,
    STORE_OP_WRITE,
    STORE_OP_DELETE,
    STORE_OP_MARKER_READ,
    STORE_OP_MARKER_WRITE,
    STORE_OP_MARKER_DELETE,
    STORE_OP_BLANK_CHECK,
    STORE_OP_COUNT,
};

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

/**
 * @brief Get the error a test wants from this call, or 0.
 */
int zmk_settings_store_test_fault(enum store_op op);

/**
 * @brief Run the whole boot sequence again. Needs the store lock.
 */
void zmk_settings_store_test_reload(void);

struct nvs_fs *zmk_settings_store_test_get_fs(void);

/**
 * @brief Get a flash device that passes everything on to the real one, until a cut.
 */
const struct device *zmk_settings_store_test_get_flash(void);

enum store_cut {
    STORE_CUT_NONE,
    STORE_CUT_WRITE,
    STORE_CUT_ERASE,
};

/**
 * @brief Cut the power of the settings partition after a number of writes or erases.
 *
 * @param calls Number of calls of that kind that still reach the flash.
 * @param half Whether half of the next one reaches the flash too.
 */
void zmk_settings_store_test_cut_flash(enum store_cut kind, uint32_t calls, bool half);

/**
 * @brief Whether the power is off.
 */
bool zmk_settings_store_test_is_cut(void);

/**
 * @brief Let writes and erases through again.
 *
 * @retval true if the power was off.
 */
bool zmk_settings_store_test_clear_cut(void);

#else

static inline int zmk_settings_store_test_fault(enum store_op op) { return 0; }

#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
