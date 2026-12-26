/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/drivers/flash.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

#include <zmk/behavior.h>
#include <zmk/keymap.h>

#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
#include <zmk/combo_runtime.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
#include <dt-bindings/zmk/keys.h>

#include <zmk/hold_tap_options.h>
#include <zmk/key_actions.h>
#endif

#include "../studio/test_commands.h"
#include "store_priv.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define NVS_ENTRY_SIZE 8

#define TEST_NODE DT_INST(0, zmk_studio_rpc_test)

// Fail the test instead of going on with a wrong set-up
#define CHECK(_condition) __ASSERT(_condition, "The set-up of the test failed")

// Injected errors

static struct {
    uint32_t calls_before;
    uint32_t count;
    bool reached;
} op_faults[STORE_OP_COUNT];

static void set_fault(enum store_op op, uint32_t call, uint32_t count) {
    CHECK(op < STORE_OP_COUNT && call > 0);
    op_faults[op].calls_before = call - 1;
    op_faults[op].count = count;
    op_faults[op].reached = false;
}

static void clear_faults(void) {
    for (int op = 0; op < STORE_OP_COUNT; op++) {
        op_faults[op].count = 0;
    }
}

static void set_boot_fault(void) {
    static const uint32_t in_boot[] = DT_PROP_OR(TEST_NODE, fail_in_boot, {0});
    static bool done;

    if (!done && ARRAY_SIZE(in_boot) == 4 && in_boot[0] == zmk_studio_test_get_boot()) {
        set_fault(in_boot[1], in_boot[2], in_boot[3]);
    }

    done = true;
}

static struct nvs_fs *get_stock_fs(void) {
    void *storage = NULL;
    settings_storage_get(&storage);

    return storage;
}

int zmk_settings_store_test_fault(enum store_op op) {
    set_boot_fault();

    // The backend picks the flash itself, so replace it before the store uses the stock settings
    get_stock_fs()->flash_device = zmk_settings_store_test_get_flash();

    // Nothing reaches the stock settings either once the power is off
    if ((op == STORE_OP_MARKER_WRITE || op == STORE_OP_MARKER_DELETE) &&
        zmk_settings_store_test_cut_marker()) {
        return -EIO;
    }

    if (op_faults[op].count == 0) {
        return 0;
    }

    if (op_faults[op].calls_before > 0) {
        op_faults[op].calls_before--;
        return 0;
    }

    op_faults[op].count--;
    op_faults[op].reached = true;

    return op == STORE_OP_APPLY ? -EBUSY : -EIO;
}

// Records

static uint8_t record[4096];

static void change_record(struct nvs_fs *fs, uint16_t id, uint32_t offset, uint8_t value,
                          bool fix_crc, size_t new_len) {
    ssize_t len = nvs_read(fs, id, record, sizeof(record) / 2);
    CHECK(len > 4 && offset < len && record[offset] != value);

    record[offset] = value;
    if (fix_crc) {
        sys_put_le32(crc32_ieee(record, len - 4), &record[len - 4]);
    }

    CHECK(nvs_write(fs, id, record, new_len > 0 ? new_len : len) > 0);
}

/**
 * @brief Damage the NVS entries of an id, so NVS does not find it anymore.
 */
static void damage_entries(struct nvs_fs *fs, uint16_t id) {
    const struct device *flash = DEVICE_DT_GET(STORE_FLASH_NODE);
    int damaged = 0;

    CHECK(fs->sector_size == sizeof(record));
    for (int i = 0; i < fs->sector_count; i++) {
        off_t offset = fs->offset + i * fs->sector_size;
        flash_read(flash, offset, record, sizeof(record));

        // An entry starts with its id and ends with a CRC of the rest
        for (int j = 0; j < sizeof(record); j += NVS_ENTRY_SIZE) {
            uint8_t *entry = &record[j];
            if (sys_get_le16(entry) == id && crc8_ccitt(0xff, entry, 7) == entry[7]) {
                entry[7] ^= 1;
                damaged++;
            }
        }

        CHECK(flash_erase(flash, offset, sizeof(record)) == 0);
        CHECK(flash_write(flash, offset, record, sizeof(record)) == 0);
    }

    uint8_t value;
    CHECK(damaged > 0 && nvs_read(fs, id, &value, sizeof(value)) == -ENOENT);
}

static void put_intent(uint32_t sequence) {
    uint8_t intent[INTENT_SIZE];
    sys_put_le32(INTENT_MAGIC, intent);
    sys_put_le32(sequence, &intent[4]);
    sys_put_le32(crc32_ieee(intent, 8), &intent[8]);

    CHECK(nvs_write(zmk_settings_store_test_get_fs(), STORE_ID_INTENT, intent, sizeof(intent)) > 0);
}

static void fill_store(uint32_t free_bytes) {
    struct nvs_fs *fs = zmk_settings_store_test_get_fs();
    ssize_t available = nvs_calc_free_space(fs);

    // Feature 62 is kept for tests. Small records leave no gaps at the end of the sectors.
    for (int slot = 0; available > free_bytes && slot < STORE_MAX_SLOTS; slot++) {
        size_t len = CLAMP(available - free_bytes, 16, 128) - NVS_ENTRY_SIZE;
        memset(record, slot + 1, len);
        CHECK(nvs_write(fs, STORE_ID_RECORD(62, 0, slot), record, len) > 0);
        available = nvs_calc_free_space(fs);
    }

    CHECK(available >= 0 && available <= free_bytes);
}

/**
 * @brief Write the partition round once and stop near the end of a sector, so the next save moves
 *        records and erases a sector.
 */
static void age_store(uint32_t room) {
    struct nvs_fs *fs = zmk_settings_store_test_get_fs();
    fill_store(3 * fs->sector_size);

    const size_t len = 32;
    size_t written = 0;
    while (written < DT_REG_SIZE(STORE_PARTITION) || fs->ate_wra - fs->data_wra > room) {
        memset(record, 0, len);
        sys_put_le32(written, record);
        CHECK(nvs_write(fs, STORE_ID_RECORD(62, 1, 0), record, len) > 0);
        written += len + NVS_ENTRY_SIZE;
    }
}

/**
 * @brief Do the same, but leave exactly this room.
 */
static void age_store_exactly(uint32_t room) {
    struct nvs_fs *fs = zmk_settings_store_test_get_fs();
    age_store(room + 128);

    // Fill the sector with one last entry once the rest of it is small enough
    int left = 0;
    for (uint32_t value = 1; left != room; value++) {
        left = fs->ate_wra - fs->data_wra;
        bool is_last = left >= room + NVS_ENTRY_SIZE + 4 && left <= room + 128;
        size_t len = is_last ? left - room - NVS_ENTRY_SIZE : 32;

        memset(record, 0, len);
        sys_put_le32(value, record);
        CHECK(nvs_write(fs, STORE_ID_RECORD(62, 1, 1), record, len) > 0);
        left = fs->ate_wra - fs->data_wra;
    }
}

// The settings backend uses only ids from 0x8000
#define STOCK_TEST_ID 0x0100

// Differs for each entry, since NVS skips a write without a change
static uint32_t stock_value;

/**
 * @brief Write entries until NVS has no room for another one, large ones first. Then delete some of
 *        the last ones, which have 16 bytes each.
 */
static void fill_stock(uint32_t delete_count) {
    struct nvs_fs *fs = get_stock_fs();
    uint16_t id = STOCK_TEST_ID;

    memset(record, 0, 128);
    for (size_t len = 128; len >= 8; len /= 4) {
        while (nvs_write(fs, id, record, len) > 0) {
            id++;
        }
    }

    CHECK(id > STOCK_TEST_ID + delete_count);
    for (int i = 1; i <= delete_count; i++) {
        CHECK(nvs_delete(fs, id - i) == 0);
    }
}

/**
 * @brief Write the stock settings round once and leave exactly some room at the end of a sector,
 *        with entries that the next garbage collection has to move.
 */
static void age_stock(uint32_t room) {
    struct nvs_fs *fs = get_stock_fs();
    size_t written = 0;
    size_t left = 0;

    while (written < fs->sector_count * fs->sector_size || left != room) {
        // Fill the sector with one last entry once the rest of it is small enough
        bool is_last = left >= room + NVS_ENTRY_SIZE + 4 && left <= room + 128;
        size_t len = is_last ? left - room - NVS_ENTRY_SIZE : 32;
        // Write some ids only once per round, so each sector holds entries that are still in use
        uint32_t count = written / 40;
        uint16_t id = STOCK_TEST_ID + (count % 16 == 0 ? 1 + count / 16 % 16 : 0);

        memset(record, 0, len);
        sys_put_le32(++stock_value, record);
        CHECK(nvs_write(fs, id, record, len) > 0);
        written += len + NVS_ENTRY_SIZE;
        left = fs->ate_wra - fs->data_wra;
    }
}

static void garble_store(void) {
    struct nvs_fs *fs = zmk_settings_store_test_get_fs();
    static const uint8_t zeros[8];

    // Close every sector, which no NVS does
    for (int i = 0; i < fs->sector_count; i++) {
        off_t end = fs->offset + (i + 1) * fs->sector_size;
        CHECK(flash_write(fs->flash_device, end - sizeof(zeros), zeros, sizeof(zeros)) == 0);
    }
}

static void put_legacy_settings(void) {
    static const uint8_t binding[] = {1, 0, 4, 0, 7, 0};

    // More entries than one round of the clean-up takes
    for (int i = 0; i < 12; i++) {
        char name[24];
        snprintf(name, sizeof(name), "keymap/l/%d/%d", i / 4, i % 4);
        CHECK(settings_save_one(name, binding, sizeof(binding)) == 0);
    }

    CHECK(settings_save_one("keymap/l_n/0", "Old", 3) == 0);
    CHECK(settings_save_one("behavior/local_id/1", "key_press", 9) == 0);
}

static int count_entry(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
                       void *param) {
    int *count = param;
    (*count)++;

    return 0;
}

static void log_store(void) {
    struct nvs_fs *fs = zmk_settings_store_test_get_fs();
    uint32_t boot = zmk_studio_test_get_boot();

    // A CRC would be the same for any content, since every record ends with its own CRC
    uint32_t checksum = 2166136261;
    for (size_t done = 0; done < DT_REG_SIZE(STORE_PARTITION); done += sizeof(record)) {
        flash_read(fs->flash_device, fs->offset + done, record, sizeof(record));
        for (int i = 0; i < sizeof(record); i++) {
            checksum = (checksum ^ record[i]) * 16777619;
        }
    }

    int legacy_count = 0;
    settings_load_subtree_direct("keymap", count_entry, &legacy_count);
    settings_load_subtree_direct("behavior", count_entry, &legacy_count);

    LOG_INF("zss: boot %d state %d, unsaved %d, interrupted %d, unreadable %d, old entries %d, "
            "checksum %08x",
            boot, zmk_settings_store_state(), zmk_settings_store_unsaved(),
            zmk_settings_store_save_interrupted(), zmk_settings_store_unreadable_records(),
            legacy_count, checksum);

    if (!fs->ready) {
        return;
    }

    char ids[160] = "";
    size_t len = 0;
    for (uint32_t id = STORE_ID_HEADER; id < STORE_ID_RECORD(62, 0, 0); id++) {
        if (nvs_read(fs, id, record, 1) > 0 && len < sizeof(ids) - 6) {
            len += snprintf(&ids[len], sizeof(ids) - len, " %04x", id);
        }
    }
    LOG_INF("zss: boot %d records%s", boot, ids);
}

static void log_record(uint16_t id, uint32_t offset, uint32_t count) {
    ssize_t len = nvs_read(zmk_settings_store_test_get_fs(), id, record, sizeof(record) / 2);
    char bytes[100] = "";

    for (int i = 0; i < count && offset + i < len && 3 * i < sizeof(bytes) - 4; i++) {
        snprintf(&bytes[3 * i], 4, " %02x", record[offset + i]);
    }

    LOG_INF("zss: boot %d record %04x from %d:%s", zmk_studio_test_get_boot(), id, offset, bytes);
}

static void log_flash_calls(bool stock) {
    static uint32_t last[2][STORE_FLASH_OP_COUNT];
    uint32_t counts[STORE_FLASH_OP_COUNT];

    for (int op = 0; op < STORE_FLASH_OP_COUNT; op++) {
        uint32_t calls = zmk_settings_store_test_get_flash_calls(stock, op);
        counts[op] = calls - last[stock][op];
        last[stock][op] = calls;
    }

    LOG_INF("zss: %sflash calls: %d reads, %d writes, %d erases", stock ? "stock " : "",
            counts[STORE_FLASH_READ], counts[STORE_FLASH_WRITE], counts[STORE_FLASH_ERASE]);
}

// Settings the matrices tell apart

struct binding_args {
    uint8_t layer_id;
    uint8_t position;
    struct zmk_behavior_binding binding;
};

#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

static int set_combo_output_cb(void *arg) {
    const uint32_t *args = arg;
    return zmk_combo_set_raw_output(args[0], args[1], args[2], args[3]);
}

#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

static int set_binding_cb(void *arg) {
    const struct binding_args *args = arg;
    return zmk_keymap_set_layer_binding_at_idx(args->layer_id, args->position, args->binding);
}

static int move_layer_cb(void *arg) { return zmk_keymap_move_layer(1, 2); }

struct name_args {
    uint8_t layer_id;
    char name[4];
};

static int set_name_cb(void *arg) {
    const struct name_args *args = arg;
    return zmk_keymap_set_layer_name(args->layer_id, args->name, strlen(args->name));
}

#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

static int set_combo_cb(void *config) { return zmk_combo_set(0, config); }

static void set_state_combo(char state) {
    struct zmk_combo_config config = {
        .key_positions = {0, 1},
        .key_count = 2,
        .enabled = true,
        .window_ms = 30,
        .layer_mask = BIT(0),
        .behavior_dev = "key_press",
        .param1 = 0x70000 + state,
    };

    CHECK(zmk_settings_apply(set_combo_cb, &config) == 0);
}

/**
 * @brief Whether the combo is the one of the state. '-' is the keymap file, which has none.
 */
static bool is_state_combo(char state) {
    struct zmk_combo_config config;
    int err = zmk_combo_get(0, &config);

    return state == '-' ? err == -ENOENT : err == 0 && config.param1 == 0x70000 + state;
}

#else

static void set_state_combo(char state) {}

static bool is_state_combo(char state) { return true; }

#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)

struct key_actions_args {
    uint16_t slot;
    struct zmk_key_actions actions;
};

static int set_key_actions_cb(void *arg) {
    const struct key_actions_args *args = arg;
    return zmk_key_actions_set(args->slot, &args->actions);
}

static int set_hold_time_cb(void *options) { return zmk_hold_tap_options_set_position(0, options); }

/**
 * @brief Fill a slot, make a key refer to it and give another key a hold time. States with another
 *        parity have another slot, so a change of the state frees the slot of the one before.
 */
static void set_state_dual_function(char state) {
    struct key_actions_args slot = {
        .slot = state % 2,
        .actions.actions =
            {
                [ZMK_KEY_ACTIONS_TAP] = {.behavior_dev = "key_press", .param1 = 0x70000 + state},
                [ZMK_KEY_ACTIONS_HOLD] = {.behavior_dev = "key_press", .param1 = LSHIFT},
            },
    };
    struct binding_args key = {
        .layer_id = 0,
        .position = 1,
        .binding = {.behavior_dev = "key_actions", .param1 = slot.slot},
    };
    struct zmk_hold_tap_options options = {
        .mode = ZMK_HOLD_TAP_USE_GLOBAL,
        .chordal = ZMK_HOLD_TAP_USE_GLOBAL,
        .speculative = ZMK_HOLD_TAP_USE_GLOBAL,
        .retro = ZMK_HOLD_TAP_USE_GLOBAL,
        .hold_ms = 100 + state,
        .quick_tap_ms = ZMK_HOLD_TAP_MS_USE_GLOBAL,
        .prior_idle_ms = ZMK_HOLD_TAP_MS_USE_GLOBAL,
    };

    CHECK(zmk_settings_apply(set_key_actions_cb, &slot) == 0);
    CHECK(zmk_settings_apply(set_binding_cb, &key) == 0);
    CHECK(zmk_settings_apply(set_hold_time_cb, &options) == 0);
}

/**
 * @brief Whether the key, the slot it refers to and the hold time are those of the state.
 */
static bool is_state_dual_function(char state) {
    const struct zmk_behavior_binding *key = zmk_keymap_get_layer_binding_at_idx(0, 1);
    struct zmk_hold_tap_options options;
    bool has_options = zmk_hold_tap_options_get_position(0, &options) == 0;

    // The keymap of the tests has B there and no options
    if (state == '-') {
        return strcmp(key->behavior_dev, "key_press") == 0 && key->param1 == 0x70005 &&
               !has_options;
    }

    struct zmk_key_actions slot;

    return strcmp(key->behavior_dev, "key_actions") == 0 && key->param1 == state % 2 &&
           zmk_key_actions_get(key->param1, &slot) == 0 &&
           slot.actions[ZMK_KEY_ACTIONS_TAP].param1 == 0x70000 + state && has_options &&
           options.hold_ms == 100 + state;
}

#else

static void set_state_dual_function(char state) {}

static bool is_state_dual_function(char state) { return true; }

#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)

/**
 * @brief Change two layers, the layer order, a combo and a dual-function key. States with another
 *        parity have another order.
 */
static void set_state(char state) {
    const struct zmk_behavior_binding key = {
        .behavior_dev = "key_press",
        .param1 = 0x70000 + state,
    };
    struct binding_args first = {.layer_id = 0, .position = 0, .binding = key};
    struct binding_args second = {.layer_id = 2, .position = 1, .binding = key};
    struct name_args name = {.layer_id = 2, .name = {state}};

    CHECK(zmk_settings_apply(set_binding_cb, &first) == 0);
    CHECK(zmk_settings_apply(set_binding_cb, &second) == 0);
    CHECK(zmk_settings_apply(set_name_cb, &name) == 0);
    set_state_combo(state);
    set_state_dual_function(state);

    if ((zmk_keymap_layer_index_to_id(1) == 1) != (state % 2 == 0)) {
        CHECK(zmk_settings_apply(move_layer_cb, NULL) == 0);
    }
}

/**
 * @brief Get the state that all settings agree on, or '?' if they do not. '-' is the keymap file.
 */
static char get_state(void) {
    char name = zmk_keymap_layer_name(2)[0];
    uint32_t first = zmk_keymap_get_layer_binding_at_idx(0, 0)->param1;
    uint32_t second = zmk_keymap_get_layer_binding_at_idx(2, 1)->param1;
    bool is_stock_order = zmk_keymap_layer_index_to_id(1) == 1;

    // The keymap of the tests has A at the first place and F at the second
    if (name == 0 && first == 0x70004 && second == 0x70009 && is_stock_order) {
        return is_state_combo('-') && is_state_dual_function('-') ? '-' : '?';
    }

    bool is_same = first == 0x70000 + name && second == first &&
                   is_stock_order == (name % 2 == 0) && is_state_combo(name) &&
                   is_state_dual_function(name);

    return is_same ? name : '?';
}

static void reload(void) {
    zmk_settings_store_test_reload();
    CHECK(zmk_settings_store_state() != ZMK_SETTINGS_STORE_MARKER_UNREADABLE);
}

// What a matrix breaks off, numbered as in the arguments of the commands
enum operation {
    OPERATION_SAVE,
    OPERATION_RESET,
    OPERATION_RESTORE,
};

static const char *const operation_names[] = {"save", "reset", "restore"};

// The records of state E, one after the other
static struct {
    uint8_t records[2048];
    uint16_t lens[STORE_MAX_SLOTS];
    uint8_t order[ZMK_KEYMAP_STORED_ORDER_LEN];
} backup;

static void read_backup(void) {
    size_t offset = 0;
    int count = 0;

    STRUCT_SECTION_FOREACH(zmk_settings_feature, feature) {
        for (int slot = 0; slot < feature->slot_count; slot++) {
            const uint8_t *data;
            int len = zmk_settings_store_backup_read(feature->id, slot, &data);
            CHECK(len >= 0 && offset + len <= sizeof(backup.records) &&
                  count < ARRAY_SIZE(backup.lens));

            memcpy(&backup.records[offset], data, len);
            backup.lens[count++] = len;
            offset += len;
        }
    }

    zmk_keymap_get_stored_order(backup.order, NULL);
}

/**
 * @brief Start a restore and write the backup in parts.
 */
static bool stage_backup(void) {
    size_t offset = 0;
    int count = 0;

    if (zmk_settings_store_restore_begin() != ZMK_SETTINGS_RESTORE_OK) {
        return false;
    }

    STRUCT_SECTION_FOREACH(zmk_settings_feature, feature) {
        for (int slot = 0; slot < feature->slot_count; slot++) {
            size_t len = backup.lens[count++];
            for (size_t done = 0; done < len; done += 24) {
                CHECK(zmk_settings_store_restore_write(
                          feature->id, slot, done, &backup.records[offset + done],
                          MIN(len - done, 24)) == ZMK_SETTINGS_RESTORE_OK);
            }

            offset += len;
        }
    }

    return true;
}

/**
 * @brief Start from an empty partition with state B saved and state E waiting. For a restore E is
 *        staged and state C is live.
 */
static void set_up(enum operation operation, uint32_t room) {
    CHECK(zmk_settings_store_reset() == 0);

    if (operation == OPERATION_RESTORE) {
        set_state('E');
        read_backup();
    }

    set_state('B');
    CHECK(zmk_settings_store_save() == 0);

    if (room > 0) {
        age_store(room);
    }

    if (operation == OPERATION_RESTORE) {
        set_state('C');
        CHECK(stage_backup());
    } else {
        set_state('E');
    }
}

/**
 * @retval 0 if it is done.
 */
static int run_operation(enum operation operation) {
    switch (operation) {
    case OPERATION_SAVE:
        return zmk_settings_store_save();
    case OPERATION_RESET:
        return zmk_settings_store_reset();
    case OPERATION_RESTORE:
        return zmk_settings_store_restore_commit(backup.order, sizeof(backup.order), -1).status;
    }

    return -EINVAL;
}

/**
 * @brief Get the state that is live and stored after the operation.
 */
static char get_new_state(enum operation operation) {
    return operation == OPERATION_RESET ? '-' : 'E';
}

struct restore_outcome {
    enum zmk_settings_restore_status status;
    char live;
    bool unsaved;
    enum zmk_settings_store_state state;
    // Live after a restart
    char loaded;
};

/**
 * @brief Whether a restore of E over the saved B and the unsaved C ended as its status says.
 */
static bool is_restore_outcome_right(const struct restore_outcome *outcome) {
    bool is_ready = outcome->state == ZMK_SETTINGS_STORE_READY;

    switch (outcome->status) {
    case ZMK_SETTINGS_RESTORE_OK:
        return outcome->live == 'E' && !outcome->unsaved && is_ready && outcome->loaded == 'E';
    case ZMK_SETTINGS_RESTORE_BUSY:
        return outcome->live == 'C' && outcome->unsaved && is_ready && outcome->loaded == 'B';
    case ZMK_SETTINGS_RESTORE_SAVE_FAILED:
    case ZMK_SETTINGS_RESTORE_NO_SPACE:
        return outcome->live == 'B' && !outcome->unsaved && is_ready && outcome->loaded == 'B';
    case ZMK_SETTINGS_RESTORE_NOT_SAVED:
        return outcome->live == 'E' && outcome->unsaved && is_ready && outcome->loaded == 'B';
    case ZMK_SETTINGS_RESTORE_SAVE_UNKNOWN:
        return outcome->live == 'E' && outcome->unsaved && !is_ready &&
               (outcome->loaded == 'B' || outcome->loaded == 'E');
    default:
        return false;
    }
}

static bool can_save_again(void) {
    set_state('G');
    if (zmk_settings_store_save() < 0) {
        return false;
    }

    reload();

    return zmk_settings_store_state() == ZMK_SETTINGS_STORE_READY && get_state() == 'G';
}

static void run_cut_matrix(enum operation operation, uint32_t room, enum store_cut kind) {
    int cuts = 0, old_count = 0, new_count = 0, interrupted_count = 0, failures = 0;
    bool was_cut = true;

    for (int calls = 0; was_cut; calls++) {
        for (int half = 0; half < 2; half++) {
            set_up(operation, room);

            zmk_settings_store_test_cut_flash(kind, calls, half != 0);
            int result = run_operation(operation);
            was_cut = zmk_settings_store_test_clear_cut();
            reload();

            char state = get_state();
            char old_state = 'B', new_state = get_new_state(operation);
            bool is_expected = was_cut ? state == old_state || state == new_state
                                       : result == 0 && state == new_state;

            if (!is_expected || zmk_settings_store_state() != ZMK_SETTINGS_STORE_READY ||
                zmk_settings_store_unsaved() ||
                (state == new_state && zmk_settings_store_save_interrupted())) {
                LOG_ERR("zss: cut after %d calls, half %d gives %c in state %d", calls, half, state,
                        zmk_settings_store_state());
                failures++;
            }

            cuts += was_cut ? 1 : 0;
            old_count += state == old_state ? 1 : 0;
            new_count += state == new_state ? 1 : 0;
            interrupted_count += zmk_settings_store_save_interrupted() ? 1 : 0;

            if (!can_save_again()) {
                LOG_ERR("zss: no new save after %d calls, half %d", calls, half);
                failures++;
            }
        }
    }

    LOG_INF("zss: cut each %s of a %s with room %d: %d cuts, %d old, %d new, %d interrupted, "
            "%d failures",
            kind == STORE_CUT_ERASE    ? "erase"
            : kind == STORE_CUT_MARKER ? "marker change"
                                       : "write",
            operation_names[operation], room, cuts, old_count, new_count, interrupted_count,
            failures);
}

static void run_fail_matrix(enum store_op op) {
    for (int call = 1;; call++) {
        set_up(OPERATION_SAVE, 0);

        set_fault(op, call, 1);
        int result = zmk_settings_store_save();
        clear_faults();

        bool unsaved = zmk_settings_store_unsaved();
        char live = get_state();
        enum zmk_settings_store_state state = zmk_settings_store_state();
        reload();
        char loaded = get_state();
        bool interrupted = zmk_settings_store_save_interrupted();
        CHECK(can_save_again());

        // Once more, with another save before the restart
        set_up(OPERATION_SAVE, 0);
        set_fault(op, call, 1);
        zmk_settings_store_save();
        clear_faults();
        int next_result = zmk_settings_store_save();
        reload();

        LOG_INF(
            "zss: fail op %d call %d: save %d, unsaved %d, live %c, state %d, after restart %c, "
            "interrupted %d, or next save %d, after restart %c, state %d",
            op, call, result, unsaved, live, state, loaded, interrupted, next_result, get_state(),
            zmk_settings_store_state());

        CHECK(can_save_again());

        if (!op_faults[op].reached) {
            return;
        }
    }
}

struct restore_faults {
    enum store_op op;
    uint32_t count;
    // Another op that fails from this call on, or 0
    enum store_op other_op;
    uint32_t other_call;
};

/**
 * @retval true if a call of the op failed.
 */
static bool run_faulty_restore(const struct restore_faults *config, uint32_t call,
                               struct restore_outcome *outcome) {
    set_up(OPERATION_RESTORE, 0);

    set_fault(config->op, call, config->count);
    if (config->other_call > 0) {
        set_fault(config->other_op, config->other_call, UINT32_MAX);
    }

    outcome->status = run_operation(OPERATION_RESTORE);
    clear_faults();

    outcome->live = get_state();
    outcome->unsaved = zmk_settings_store_unsaved();
    outcome->state = zmk_settings_store_state();

    return op_faults[config->op].reached;
}

/**
 * @brief Fail calls of an op in a restore. The status must tell what is live and what is stored.
 */
static void run_restore_fail_matrix(const struct restore_faults *config) {
    bool reached = true;

    for (int call = 1; reached; call++) {
        struct restore_outcome outcome;
        reached = run_faulty_restore(config, call, &outcome);
        reload();
        outcome.loaded = get_state();
        CHECK(can_save_again());

        // Once more, with a save before the restart
        struct restore_outcome saved;
        run_faulty_restore(config, call, &saved);
        bool is_saved = zmk_settings_store_save() == 0;
        reload();
        saved.loaded = get_state();
        CHECK(can_save_again());

        bool is_next_right =
            saved.status == outcome.status &&
            (is_saved ? saved.loaded == saved.live
                      : saved.state != ZMK_SETTINGS_STORE_READY && saved.loaded == outcome.loaded);

        LOG_INF("zss: fail op %d call %d of a restore: status %d, live %c, unsaved %d, state %d, "
                "after restart %c, or after a save (%d) and restart %c, %s",
                config->op, call, outcome.status, outcome.live, outcome.unsaved, outcome.state,
                outcome.loaded, is_saved, saved.loaded,
                is_restore_outcome_right(&outcome) && is_next_right ? "right" : "WRONG");
    }
}

static void set_flash_fault(bool stock, enum store_flash_op op, uint32_t skip, uint32_t mode) {
    // The last mode is a flash that does not recover
    bool is_permanent = mode > STORE_FLASH_FAULT_HALF;
    zmk_settings_store_test_set_flash_fault(stock, op, skip, is_permanent ? UINT32_MAX : 1,
                                            is_permanent ? STORE_FLASH_FAULT_FAIL : mode);
}

static int run_faulty(enum operation operation, uint32_t room, enum store_flash_op op,
                      uint32_t mode, uint32_t skip, bool *reached) {
    set_up(operation, room);
    set_flash_fault(false, op, skip, mode);
    int result = run_operation(operation);
    *reached = zmk_settings_store_test_clear_flash_fault();

    return result;
}

static const char *const flash_ops[] = {"read", "write", "erase"};
static const char *const fault_modes[] = {"fails", "is lost", "fails in its middle",
                                          "fails for good"};

/**
 * @brief Fail single calls of the flash driver. Whatever a save reports must be what a restart
 *        finds, and no fault may leave a mix.
 */
static void run_flash_matrix(enum operation operation, uint32_t room, enum store_flash_op op,
                             uint32_t mode, uint32_t step) {
    int faults = 0, good_count = 0, new_count = 0, next_count = 0, failures = 0;
    char new_state = get_new_state(operation);
    bool reached = true;

    // The first calls close a sector when little room is left, so take each of them
    for (uint32_t skip = 0; reached; skip += skip < 16 ? 1 : step) {
        int result = run_faulty(operation, room, op, mode, skip, &reached);
        bool unsaved = zmk_settings_store_unsaved();
        struct restore_outcome outcome = {
            .status = result,
            .live = get_state(),
            .unsaved = unsaved,
            .state = zmk_settings_store_state(),
        };
        reload();

        char loaded = get_state();
        outcome.loaded = loaded;
        bool is_good = operation == OPERATION_RESTORE ? is_restore_outcome_right(&outcome)
                       : result == 0                  ? loaded == new_state && !unsaved
                                                      : loaded == new_state || loaded == 'B';
        if (!is_good || zmk_settings_store_state() != ZMK_SETTINGS_STORE_READY) {
            LOG_ERR("zss: fault after %d calls: result %d, then %c in state %d", skip, result,
                    loaded, zmk_settings_store_state());
            failures++;
        }

        CHECK(can_save_again());

        // Once more, with another try before the restart
        run_faulty(operation, room, op, mode, skip, &reached);
        if (operation == OPERATION_RESTORE) {
            // Refused when the storage is not ready, and the commit too then
            stage_backup();
        }

        int next_result = run_operation(operation);
        reload();

        char next_loaded = get_state();
        if (next_result == 0 ? next_loaded != new_state
                             : next_loaded != new_state && next_loaded != 'B') {
            LOG_ERR("zss: fault after %d calls: next result %d, then %c", skip, next_result,
                    next_loaded);
            failures++;
        }

        CHECK(can_save_again());

        faults += reached ? 1 : 0;
        good_count += reached && result == 0 ? 1 : 0;
        new_count += reached && loaded == new_state ? 1 : 0;
        next_count += reached && next_result == 0 ? 1 : 0;
    }

    LOG_INF("zss: %s %s in a %s with room %d: %d faults, %d reported as done, %d new after a "
            "restart, %d done at the next try, %d failures",
            flash_ops[op], fault_modes[mode], operation_names[operation], room, faults, good_count,
            new_count, next_count, failures);
}

/**
 * @brief Mount the stock settings and load the store, as after a restart.
 */
static void restart_all(void) {
    CHECK(nvs_mount(get_stock_fs()) == 0);
    zmk_settings_store_test_reload();
}

/**
 * @brief Fail single calls of the flash driver for the stock settings while a reset writes new
 *        markers. A save after that is either refused or still there after a restart.
 */
static void run_stock_matrix(uint32_t room, enum store_flash_op op, uint32_t mode, uint32_t step) {
    int faults = 0, accepted_count = 0, refused_count = 0, stuck_count = 0, failures = 0;
    bool reached = true;

    for (uint32_t skip = 0; reached; skip += skip < 32 ? 1 : step) {
        // Once with a save right after the reset, and once with another reset first
        for (int resets = 1; resets <= 2; resets++) {
            set_up(OPERATION_RESET, 0);
            age_stock(room);

            set_flash_fault(true, op, skip, mode);
            int result = zmk_settings_store_reset();
            reached = zmk_settings_store_test_clear_flash_fault();
            if (resets == 2) {
                result = zmk_settings_store_reset();
            }

            set_state('G');
            bool is_saved = zmk_settings_store_save() == 0;
            restart_all();

            char loaded = get_state();
            enum zmk_settings_store_state state = zmk_settings_store_state();
            // A refused save leaves the settings of before the reset or none
            bool is_good = is_saved ? loaded == 'G' : loaded == '-' || loaded == 'B';
            if (!is_good || (result == 0 && !is_saved) ||
                (is_saved && state != ZMK_SETTINGS_STORE_READY)) {
                LOG_ERR("zss: stock fault after %d calls, %d resets: result %d, saved %d, then %c "
                        "in state %d",
                        skip, resets, result, is_saved, loaded, state);
                failures++;
            }

            // Another reset has to repair what is refused
            if (state != ZMK_SETTINGS_STORE_READY) {
                stuck_count++;
                CHECK(zmk_settings_store_reset() == 0);
            }

            CHECK(can_save_again());

            faults += reached ? 1 : 0;
            accepted_count += reached && is_saved ? 1 : 0;
            refused_count += reached && !is_saved ? 1 : 0;
        }
    }

    LOG_INF("zss: stock %s %s in a reset with room %d: %d faults, then %d saves accepted, %d "
            "refused, %d not usable after a restart until a reset, %d failures",
            flash_ops[op], fault_modes[mode], room, faults, accepted_count, refused_count,
            stuck_count, failures);
}

static void run_command(enum test_command command, const uint32_t *args) {
    struct nvs_fs *fs = zmk_settings_store_test_get_fs();

    switch (command) {
    case COMMAND_log_store:
        log_store();
        break;
    case COMMAND_reload_store:
        zmk_settings_store_test_reload();
        break;
    case COMMAND_cut_flash:
        zmk_settings_store_test_cut_flash(STORE_CUT_WRITE + args[2], args[0], args[1] != 0);
        break;
    case COMMAND_clear_flash_cut:
        LOG_INF("zss: power was %s", zmk_settings_store_test_clear_cut() ? "off" : "on");
        break;
    case COMMAND_fail_store_op:
        set_fault(args[0], args[1], args[2]);
        break;
    case COMMAND_change_record:
        change_record(fs, args[0], args[1], args[2], args[3] != 0, 0);
        break;
    case COMMAND_change_marker:
        if (args[4] != 2) {
            change_record(get_stock_fs(), MARKER_ID_FIRST, args[0], args[1], args[2] != 0, args[3]);
        }

        if (args[4] != 1) {
            change_record(get_stock_fs(), MARKER_ID_SECOND, args[0], args[1], args[2] != 0,
                          args[3]);
        }
        break;
    case COMMAND_damage_entry:
        damage_entries(args[0] != 0 ? get_stock_fs() : fs, args[1]);
        break;
    case COMMAND_log_record:
        log_record(args[0], args[1], args[2]);
        break;
    case COMMAND_log_flash_calls:
        log_flash_calls(args[0] != 0);
        break;
    case COMMAND_put_intent:
        put_intent(args[0]);
        break;
    case COMMAND_fill_store:
        fill_store(args[0]);
        break;
    case COMMAND_set_raw_binding: {
        struct binding_args binding = {
            .layer_id = args[0],
            .position = args[1],
            .binding = {.local_id = args[2], .param1 = args[3], .param2 = args[4]},
        };
        CHECK(zmk_settings_apply(set_binding_cb, &binding) == 0);
        break;
    }
#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
    case COMMAND_set_raw_combo_output:
        CHECK(zmk_settings_apply(set_combo_output_cb, (void *)args) == 0);
        break;
#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
    case COMMAND_put_legacy_settings:
        put_legacy_settings();
        break;
    case COMMAND_erase_stock_settings:
        CHECK(nvs_clear(get_stock_fs()) == 0);
        break;
    case COMMAND_erase_store:
        CHECK(flash_erase(fs->flash_device, fs->offset, DT_REG_SIZE(STORE_PARTITION)) == 0);
        break;
    case COMMAND_garble_store:
        garble_store();
        break;
    case COMMAND_cut_matrix:
        run_cut_matrix(args[0], args[1], STORE_CUT_WRITE + args[2]);
        break;
    case COMMAND_fail_matrix:
        if (args[1] == OPERATION_RESTORE) {
            const struct restore_faults config = {
                .op = args[0],
                .count = MAX(args[2], 1),
                .other_op = args[3],
                .other_call = args[4],
            };
            run_restore_fail_matrix(&config);
        } else {
            run_fail_matrix(args[0]);
        }
        break;
    case COMMAND_fail_flash_matrix:
        run_flash_matrix(args[0], args[1], args[2], args[3], args[4]);
        break;
    case COMMAND_age_store:
        age_store_exactly(args[0]);
        break;
    case COMMAND_fail_flash:
        set_flash_fault(args[0] != 0, args[1], args[2], args[3]);
        break;
    case COMMAND_fill_stock:
        fill_stock(args[0]);
        break;
    case COMMAND_age_stock:
        age_stock(args[0]);
        break;
    case COMMAND_fail_stock_matrix:
        run_stock_matrix(args[0], args[1], args[2], args[3]);
        break;
    default:
        CHECK(false);
    }
}

struct queued_command {
    enum test_command command;
    uint32_t args[TEST_COMMAND_MAX_ARGS];
};

K_MSGQ_DEFINE(command_queue, sizeof(struct queued_command), 8, 4);

void zmk_settings_store_test_run(enum test_command command, const uint32_t *args) {
    struct queued_command queued = {.command = command};
    memcpy(queued.args, args, sizeof(queued.args));
    CHECK(k_msgq_put(&command_queue, &queued, K_NO_WAIT) == 0);
}

static void test_store_main(void) {
    struct queued_command queued;

    while (k_msgq_get(&command_queue, &queued, K_FOREVER) == 0) {
        zmk_settings_store_lock();
        run_command(queued.command, queued.args);
        zmk_settings_store_unlock();
    }
}

K_THREAD_DEFINE(test_store_thread, 4096, test_store_main, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);
