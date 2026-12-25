/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "store_priv.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/*
 * The flash device that NVS uses for the settings partition. NVS ignores some errors, such as a
 * failed close of a sector, and goes on. The next mount then erases a sector that is in use.
 *
 * Refuse every write and erase after the first failure, until the next mount. The partition then
 * looks as after a power loss at that point, which NVS and the store can handle. Read back what is
 * written, so a write that fails without an error counts too.
 */

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
#define TARGET zmk_settings_store_test_get_flash()
#else
#define TARGET DEVICE_DT_GET(STORE_FLASH_NODE)
#endif

static bool failed;

static int check_result(int err) {
    if (err != 0 && !failed) {
        LOG_ERR("The flash of the settings partition failed (%d)", err);
        failed = true;
    }

    return err;
}

static int guard_read(const struct device *dev, off_t offset, void *data, size_t len) {
    return check_result(flash_read(TARGET, offset, data, len));
}

static int check_written(off_t offset, const uint8_t *data, size_t len) {
    uint8_t buf[32];

    for (size_t done = 0; done < len; done += sizeof(buf)) {
        size_t part = MIN(len - done, sizeof(buf));
        int err = flash_read(TARGET, offset + done, buf, part);
        if (err != 0) {
            return err;
        }

        if (memcmp(buf, &data[done], part) != 0) {
            return -EIO;
        }
    }

    return 0;
}

static int guard_write(const struct device *dev, off_t offset, const void *data, size_t len) {
    if (failed) {
        return -EIO;
    }

    int err = flash_write(TARGET, offset, data, len);
    return check_result(err != 0 ? err : check_written(offset, data, len));
}

// NVS checks itself that a sector is blank after an erase, and stops if not
static int guard_erase(const struct device *dev, off_t offset, size_t size) {
    return failed ? -EIO : check_result(flash_erase(TARGET, offset, size));
}

static const struct flash_parameters *guard_get_parameters(const struct device *dev) {
    return flash_get_parameters(TARGET);
}

static void guard_page_layout(const struct device *dev, const struct flash_pages_layout **layout,
                              size_t *layout_size) {
    const struct flash_driver_api *api = TARGET->api;
    api->page_layout(TARGET, layout, layout_size);
}

static const struct flash_driver_api guard_api = {
    .read = guard_read,
    .write = guard_write,
    .erase = guard_erase,
    .get_parameters = guard_get_parameters,
    .page_layout = guard_page_layout,
};

DEVICE_DEFINE(settings_store_flash, "settings_store_flash", NULL, NULL, NULL, NULL, POST_KERNEL,
              CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &guard_api);

const struct device *zmk_settings_flash_guard_get(void) {
    return device_is_ready(TARGET) ? DEVICE_GET(settings_store_flash) : NULL;
}

bool zmk_settings_flash_guard_has_failed(void) { return failed; }

void zmk_settings_flash_guard_clear(void) { failed = false; }
