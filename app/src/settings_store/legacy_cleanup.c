/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#include "store_priv.h"

/*
 * Without the settings partition, Studio keeps the keymap and the behavior ids in the stock
 * settings. Delete such entries, since nothing reads them and they take room from the bonds.
 */

#define NAMES_PER_ROUND 8
#define NAME_SIZE 20

static bool entries_found;

// Called while the settings load, but only when an entry exists, so a normal boot does no work
static int found_entry(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    entries_found = true;
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(legacy_keymap, "keymap", NULL, found_entry, NULL, NULL);
SETTINGS_STATIC_HANDLER_DEFINE(legacy_behavior, "behavior", NULL, found_entry, NULL, NULL);

// Keep the names off the small stack of the main thread
static struct {
    char names[NAMES_PER_ROUND][NAME_SIZE];
    size_t count;
} found;

static int collect_name(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
                        void *param) {
    if (key && strlen(key) < NAME_SIZE) {
        strcpy(found.names[found.count++], key);
    }

    // Any other value than 0 ends the walk
    return found.count == NAMES_PER_ROUND ? 1 : 0;
}

static int delete_subtree(const char *subtree) {
    int deleted = 0;

    while (true) {
        found.count = 0;
        settings_load_subtree_direct(subtree, collect_name, NULL);

        if (found.count == 0) {
            return deleted;
        }

        for (int i = 0; i < found.count; i++) {
            char name[sizeof("behavior/") + NAME_SIZE];
            snprintf(name, sizeof(name), "%s/%s", subtree, found.names[i]);

            int err = settings_delete(name);
            if (err < 0) {
                return err;
            }

            deleted++;
        }
    }
}

void zmk_settings_store_delete_legacy_entries(void) {
    if (!entries_found) {
        return;
    }

    entries_found = false;

    int keymap_result = delete_subtree("keymap");
    int behavior_result = delete_subtree("behavior");
    LOG_INF("zss: deleted old entries, keymap %d, behavior %d", keymap_result, behavior_result);
}
