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

// The settings backend uses only ids from 0x8000, so these stay clear of it
#define MARKER_ID_FIRST 0x5A53
#define MARKER_ID_SECOND 0x5A54
#define MARKER_ID_FILLER 0x5A55

#define HEADER_SIZE 16
#define HEADER_MAGIC 0x3153535A
#define HEADER_VERSION 1

#define MARKER_SIZE 16
#define MARKER_MAGIC 0x4D53535A
#define MARKER_CLEARING_MAGIC 0x4353535A
#define MARKER_VERSION 1

#define INTENT_SIZE 12
#define INTENT_MAGIC 0x49535A5A

#define STORE_PARTITION DT_CHOSEN(zmk_settings_partition)
#define STORE_FLASH_NODE DT_MTD_FROM_FIXED_PARTITION(STORE_PARTITION)

/**
 * @brief Delete the keymap entries and behavior ids that older firmware kept in the stock settings.
 */
void zmk_settings_store_delete_legacy_entries(void);

/**
 * @brief Get the flash device for the settings partition. It refuses writes and erases after the
 *        first failure.
 * @return NULL if the flash is not ready.
 */
const struct device *zmk_settings_flash_guard_get(void);

/**
 * @brief Whether a read, write or erase failed since the last clear.
 */
bool zmk_settings_flash_guard_has_failed(void);

/**
 * @brief Allow writes and erases again. Only a mount may follow, since NVS has to look first.
 */
void zmk_settings_flash_guard_clear(void);

enum store_op {
    STORE_OP_READ,
    STORE_OP_WRITE,
    STORE_OP_DELETE,
    STORE_OP_MARKER_READ,
    STORE_OP_MARKER_WRITE,
    STORE_OP_MARKER_DELETE,
    STORE_OP_BLANK_CHECK,
    STORE_OP_APPLY,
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
    STORE_CUT_MARKER,
};

/**
 * @brief Cut the power after a number of writes or erases of the settings partition, or of writes
 *        and deletes of the markers.
 *
 * @param calls Number of calls of that kind that still reach the flash.
 * @param half Whether half of the next one reaches the flash too.
 */
void zmk_settings_store_test_cut_flash(enum store_cut kind, uint32_t calls, bool half);

/**
 * @brief Count a write or delete of a marker.
 *
 * @retval true if the power is off, so it must not reach the flash.
 */
bool zmk_settings_store_test_cut_marker(void);

/**
 * @brief Let writes and erases through again.
 *
 * @retval true if the power was off.
 */
bool zmk_settings_store_test_clear_cut(void);

enum store_flash_op {
    STORE_FLASH_READ,
    STORE_FLASH_WRITE,
    STORE_FLASH_ERASE,
    STORE_FLASH_OP_COUNT,
};

enum store_flash_fault {
    // Do nothing and return an error
    STORE_FLASH_FAULT_FAIL,
    // Do nothing and return success
    STORE_FLASH_FAULT_DROP,
    // Do half of it and return an error
    STORE_FLASH_FAULT_HALF,
};

/**
 * @brief Fail calls of the flash driver for the settings partition.
 *
 * @param stock Whether to fail those for the stock settings instead.
 * @param skip Number of calls of that kind that still work first.
 * @param count Number of calls that fail then. Later ones work again.
 */
void zmk_settings_store_test_set_flash_fault(bool stock, enum store_flash_op op, uint32_t skip,
                                             uint32_t count, enum store_flash_fault fault);

/**
 * @brief Let every call work again.
 *
 * @retval true if one failed.
 */
bool zmk_settings_store_test_clear_flash_fault(void);

/**
 * @brief Get the number of calls of the flash driver since boot, for the settings partition or for
 *        the stock settings.
 */
uint32_t zmk_settings_store_test_get_flash_calls(bool stock, enum store_flash_op op);

#else

static inline int zmk_settings_store_test_fault(enum store_op op) { return 0; }

#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
