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
 */

static const struct device *const real_flash = DEVICE_DT_GET(STORE_FLASH_NODE);

static enum store_cut armed;
static bool cut;
static bool cut_in_half;
static uint32_t calls_left;

static int cut_flash_read(const struct device *dev, off_t offset, void *data, size_t len) {
    return flash_read(real_flash, offset, data, len);
}

static int cut_flash_write(const struct device *dev, off_t offset, const void *data, size_t len) {
    if (cut) {
        return 0;
    }

    if (armed == STORE_CUT_WRITE && calls_left == 0) {
        cut = true;
        size_t half = ROUND_DOWN(len / 2, flash_get_write_block_size(real_flash));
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
    if (cut) {
        return 0;
    }

    if (armed == STORE_CUT_ERASE) {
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

bool zmk_settings_store_test_is_cut(void) { return cut; }

bool zmk_settings_store_test_clear_cut(void) {
    bool was_cut = cut;
    armed = STORE_CUT_NONE;
    cut = false;

    return was_cut;
}
