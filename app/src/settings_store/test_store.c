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

#include "../studio/test_commands.h"
#include "store_priv.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define NVS_ENTRY_SIZE 8

#define TEST_NODE DT_INST(0, zmk_studio_rpc_test)

// Fail the test instead of going on with a wrong set-up
#define CHECK(_condition) __ASSERT(_condition, "The set-up of the test failed")

// Injected errors

static struct {
    enum store_op op;
    uint32_t calls_before;
    uint32_t count;
} fault;

static bool fault_reached;

static void set_fault(enum store_op op, uint32_t call, uint32_t count) {
    fault.op = op;
    fault.calls_before = call - 1;
    fault.count = count;
    fault_reached = false;
}

static void set_boot_fault(void) {
    static const uint32_t in_boot[] = DT_PROP_OR(TEST_NODE, fail_in_boot, {0});
    static bool done;

    if (!done && ARRAY_SIZE(in_boot) == 4 && in_boot[0] == zmk_studio_test_get_boot()) {
        set_fault(in_boot[1], in_boot[2], in_boot[3]);
    }

    done = true;
}

int zmk_settings_store_test_fault(enum store_op op) {
    set_boot_fault();

    // Nothing reaches the stock settings either once the power is off
    if (zmk_settings_store_test_is_cut() &&
        (op == STORE_OP_MARKER_WRITE || op == STORE_OP_MARKER_DELETE)) {
        return -EIO;
    }

    if (op != fault.op || fault.count == 0) {
        return 0;
    }

    if (fault.calls_before > 0) {
        fault.calls_before--;
        return 0;
    }

    fault.count--;
    fault_reached = true;

    return -EIO;
}

// Records

static uint8_t record[4096];

static struct nvs_fs *get_stock_fs(void) {
    void *storage = NULL;
    settings_storage_get(&storage);

    return storage;
}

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

    uint32_t crc = 0;
    for (size_t done = 0; done < DT_REG_SIZE(STORE_PARTITION); done += sizeof(record)) {
        flash_read(fs->flash_device, fs->offset + done, record, sizeof(record));
        crc = crc32_ieee_update(crc, record, sizeof(record));
    }

    int legacy_count = 0;
    settings_load_subtree_direct("keymap", count_entry, &legacy_count);
    settings_load_subtree_direct("behavior", count_entry, &legacy_count);

    LOG_INF("zss: boot %d state %d, unsaved %d, interrupted %d, unreadable %d, old entries %d, "
            "checksum %08x",
            boot, zmk_settings_store_state(), zmk_settings_store_unsaved(),
            zmk_settings_store_save_interrupted(), zmk_settings_store_unreadable_records(),
            legacy_count, crc);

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

// Settings the matrices tell apart

struct binding_args {
    uint8_t layer_id;
    uint8_t position;
    struct zmk_behavior_binding binding;
};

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

/**
 * @brief Change two layers and the layer order. States with another parity have another order.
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
        return '-';
    }

    return first == 0x70000 + name && second == first && is_stock_order == (name % 2 == 0) ? name
                                                                                           : '?';
}

static void reload(void) {
    zmk_settings_store_test_reload();
    CHECK(zmk_settings_store_state() != ZMK_SETTINGS_STORE_MARKER_UNREADABLE);
}

/**
 * @brief Start from an empty partition with state B saved and state E waiting.
 */
static void set_up_save(uint32_t room) {
    CHECK(zmk_settings_store_reset() == 0);
    set_state('B');
    CHECK(zmk_settings_store_save() == 0);

    if (room > 0) {
        age_store(room);
    }

    set_state('E');
}

static bool can_save_again(void) {
    set_state('G');
    if (zmk_settings_store_save() < 0) {
        return false;
    }

    reload();

    return zmk_settings_store_state() == ZMK_SETTINGS_STORE_READY && get_state() == 'G';
}

static void run_cut_matrix(bool cut_reset, uint32_t room, enum store_cut kind) {
    int cuts = 0, old_count = 0, new_count = 0, interrupted_count = 0, failures = 0;
    bool was_cut = true;

    for (int calls = 0; was_cut; calls++) {
        for (int half = 0; half < 2; half++) {
            set_up_save(room);

            zmk_settings_store_test_cut_flash(kind, calls, half != 0);
            int result = cut_reset ? zmk_settings_store_reset() : zmk_settings_store_save();
            was_cut = zmk_settings_store_test_clear_cut();
            reload();

            char state = get_state();
            char old_state = 'B', new_state = cut_reset ? '-' : 'E';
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
            kind == STORE_CUT_ERASE ? "erase" : "write", cut_reset ? "reset" : "save", room, cuts,
            old_count, new_count, interrupted_count, failures);
}

static void run_fail_matrix(enum store_op op) {
    for (int call = 1;; call++) {
        set_up_save(0);

        set_fault(op, call, 1);
        int result = zmk_settings_store_save();
        fault.count = 0;

        bool unsaved = zmk_settings_store_unsaved();
        char live = get_state();
        enum zmk_settings_store_state state = zmk_settings_store_state();
        reload();
        char loaded = get_state();
        bool interrupted = zmk_settings_store_save_interrupted();
        CHECK(can_save_again());

        // Once more, with another save before the restart
        set_up_save(0);
        set_fault(op, call, 1);
        zmk_settings_store_save();
        fault.count = 0;
        int next_result = zmk_settings_store_save();
        reload();

        LOG_INF(
            "zss: fail op %d call %d: save %d, unsaved %d, live %c, state %d, after restart %c, "
            "interrupted %d, or next save %d, after restart %c, state %d",
            op, call, result, unsaved, live, state, loaded, interrupted, next_result, get_state(),
            zmk_settings_store_state());

        CHECK(can_save_again());

        if (!fault_reached) {
            return;
        }
    }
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
        zmk_settings_store_test_cut_flash(STORE_CUT_WRITE, args[0], args[1] != 0);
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
        change_record(get_stock_fs(), MARKER_ID, args[0], args[1], args[2] != 0, args[3]);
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
        run_cut_matrix(args[0] != 0, args[1], args[2] != 0 ? STORE_CUT_ERASE : STORE_CUT_WRITE);
        break;
    case COMMAND_fail_matrix:
        run_fail_matrix(args[0]);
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
