/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include "store_priv.h"

/*
 * A flash device in front of the simulator that can lose its power. From then on it drops writes
 * and erases and reports success, since the CPU would not run anymore either. The simulator has a
 * limit for writes and one for erases, so a garbage collection could still erase after the cut.
 *
 * The stock settings use the device too, for injected errors and the count of calls. A cut does not
 * reach them here, since a test counts the changes of the markers for that.
 */

static const struct device *const real_flash = DEVICE_DT_GET(STORE_FLASH_NODE);

static enum store_cut armed;
static bool cut;
static bool cut_in_half;
static uint32_t calls_left;

static struct {
    bool stock;
    enum store_flash_op op;
    enum store_flash_fault fault;
    uint32_t skip;
    uint32_t count;
    bool reached;
} flash_fault;

static uint32_t flash_calls[2][STORE_FLASH_OP_COUNT];

static bool is_stock(off_t offset) {
    return offset < DT_REG_ADDR(STORE_PARTITION) ||
           offset >= DT_REG_ADDR(STORE_PARTITION) + DT_REG_SIZE(STORE_PARTITION);
}

/**
 * @brief Count a call and get whether it has to fail.
 */
static bool take_fault(off_t offset, enum store_flash_op op) {
    flash_calls[is_stock(offset)][op]++;

    if (is_stock(offset) != flash_fault.stock || op != flash_fault.op || flash_fault.count == 0) {
        return false;
    }

    if (flash_fault.skip > 0) {
        flash_fault.skip--;
        return false;
    }

    flash_fault.count--;
    flash_fault.reached = true;

    return true;
}

static int cut_flash_read(const struct device *dev, off_t offset, void *data, size_t len) {
    if (take_fault(offset, STORE_FLASH_READ)) {
        return -EIO;
    }

    return flash_read(real_flash, offset, data, len);
}

static int cut_flash_write(const struct device *dev, off_t offset, const void *data, size_t len) {
    if (cut && !is_stock(offset)) {
        return 0;
    }

    size_t half = ROUND_DOWN(len / 2, flash_get_write_block_size(real_flash));

    if (take_fault(offset, STORE_FLASH_WRITE)) {
        if (flash_fault.fault == STORE_FLASH_FAULT_HALF && half > 0) {
            flash_write(real_flash, offset, data, half);
        }

        return flash_fault.fault == STORE_FLASH_FAULT_DROP ? 0 : -EIO;
    }

    if (is_stock(offset)) {
        return flash_write(real_flash, offset, data, len);
    }

    if (armed == STORE_CUT_WRITE && calls_left == 0) {
        cut = true;
        return cut_in_half && half > 0 ? flash_write(real_flash, offset, data, half) : 0;
    }

    int err = flash_write(real_flash, offset, data, len);

    if (armed == STORE_CUT_WRITE) {
        calls_left--;
        // Without half a write, drop the erase that follows the last write too
        cut = calls_left == 0 && !cut_in_half;
    }

    return err;
}

static int erase_first_half(off_t offset, size_t size) {
    static uint8_t second_half[2048];
    __ASSERT(size == 2 * sizeof(second_half), "Erase one page at a time");

    flash_read(real_flash, offset + size / 2, second_half, size / 2);
    flash_erase(real_flash, offset, size);

    return flash_write(real_flash, offset + size / 2, second_half, size / 2);
}

static int cut_flash_erase(const struct device *dev, off_t offset, size_t size) {
    if (cut && !is_stock(offset)) {
        return 0;
    }

    if (take_fault(offset, STORE_FLASH_ERASE)) {
        if (flash_fault.fault == STORE_FLASH_FAULT_HALF) {
            erase_first_half(offset, size);
        }

        return flash_fault.fault == STORE_FLASH_FAULT_DROP ? 0 : -EIO;
    }

    if (armed == STORE_CUT_ERASE && !is_stock(offset)) {
        cut = calls_left == 0;
        if (cut) {
            return cut_in_half ? erase_first_half(offset, size) : 0;
        }

        calls_left--;
    }

    return flash_erase(real_flash, offset, size);
}

static const struct flash_parameters *cut_flash_get_parameters(const struct device *dev) {
    return flash_get_parameters(real_flash);
}

#if IS_ENABLED(CONFIG_FLASH_PAGE_LAYOUT)

static void cut_flash_page_layout(const struct device *dev,
                                  const struct flash_pages_layout **layout, size_t *layout_size) {
    const struct flash_driver_api *api = real_flash->api;
    api->page_layout(real_flash, layout, layout_size);
}

#endif // IS_ENABLED(CONFIG_FLASH_PAGE_LAYOUT)

static const struct flash_driver_api cut_flash_api = {
    .read = cut_flash_read,
    .write = cut_flash_write,
    .erase = cut_flash_erase,
    .get_parameters = cut_flash_get_parameters,
#if IS_ENABLED(CONFIG_FLASH_PAGE_LAYOUT)
    .page_layout = cut_flash_page_layout,
#endif // IS_ENABLED(CONFIG_FLASH_PAGE_LAYOUT)
};

DEVICE_DEFINE(settings_store_test_flash, "settings_store_test_flash", NULL, NULL, NULL, NULL,
              POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &cut_flash_api);

const struct device *zmk_settings_store_test_get_flash(void) {
    return DEVICE_GET(settings_store_test_flash);
}

void zmk_settings_store_test_cut_flash(enum store_cut kind, uint32_t calls, bool half) {
    armed = kind;
    calls_left = calls;
    cut_in_half = half;
    cut = kind == STORE_CUT_WRITE && calls == 0 && !half;
}

bool zmk_settings_store_test_cut_marker(void) {
    if (armed == STORE_CUT_MARKER && !cut) {
        cut = calls_left == 0;
        calls_left -= cut ? 0 : 1;
    }

    return cut;
}

bool zmk_settings_store_test_clear_cut(void) {
    bool was_cut = cut;
    armed = STORE_CUT_NONE;
    cut = false;

    return was_cut;
}

void zmk_settings_store_test_set_flash_fault(bool stock, enum store_flash_op op, uint32_t skip,
                                             uint32_t count, enum store_flash_fault fault) {
    flash_fault.stock = stock;
    flash_fault.op = op;
    flash_fault.skip = skip;
    flash_fault.count = count;
    flash_fault.fault = fault;
    flash_fault.reached = false;
}

bool zmk_settings_store_test_clear_flash_fault(void) {
    flash_fault.count = 0;
    return flash_fault.reached;
}

uint32_t zmk_settings_store_test_get_flash_calls(bool stock, enum store_flash_op op) {
    return flash_calls[stock][op];
}
