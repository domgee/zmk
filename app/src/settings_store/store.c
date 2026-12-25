/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <string.h>

#include <zephyr/drivers/flash.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/random/random.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

#include <zmk/keymap.h>
#include <zmk/physical_layouts.h>
#include <zmk/settings_store.h>

#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)
#include <zmk/studio/rpc.h>
#endif

#include "store_priv.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/*
 * Every slot has two copies. A save writes the changed slots to the copies that are not live, then
 * one commit record that names the live copies, then deletes the old ones. A save that is cut off
 * leaves the old or the new settings as a whole. The intent record exists only during a save and
 * tells the next boot to look for leftover copies.
 *
 * A marker in the stock settings holds the same generation as the header here. A factory reset
 * erases the marker, so a missing marker means that this partition has to be cleared too. Nothing
 * else ever clears it except a reset by the user. Any doubt leaves the bytes as they are.
 */

BUILD_ASSERT(IS_ENABLED(CONFIG_ZMK_BEHAVIOR_LOCAL_ID_TYPE_CRC16),
             "The stored records need behavior ids that stay the same after a factory reset");
BUILD_ASSERT(ZMK_KEYMAP_LAYERS_LEN <= ZMK_KEYMAP_STORED_ORDER_LEN,
             "The commit record has no room for this many layers");

// Records, all integers are little-endian
#define COMMIT_VERSION 1
#define COMMIT_FLAG_ORDER BIT(0)
#define COMMIT_FLAGS 1
#define COMMIT_LEN 2
#define COMMIT_SEQUENCE 4
#define COMMIT_BLOCK_COUNT 8
#define COMMIT_ORDER 12
#define COMMIT_BLOCKS (COMMIT_ORDER + ZMK_KEYMAP_STORED_ORDER_LEN)
#define BLOCK_SLOT_COUNT 2
#define BLOCK_PRESENT 4
#define CRC_SIZE ZMK_SETTINGS_RECORD_CRC_SIZE

// Room for every feature planned so far
#define COMMIT_MAX_SIZE 256

#define NVS_ENTRY_SIZE 8

#define APPLY_RETRY_COUNT 100
#define APPLY_RETRY_MS 10

// Serializes the marker with the stock settings
extern struct k_mutex settings_lock;

static struct nvs_fs fs = {
    .flash_device = DEVICE_DT_GET(STORE_FLASH_NODE),
    .offset = DT_REG_ADDR(STORE_PARTITION),
};

// Not available until the boot load is done
static K_SEM_DEFINE(store_sem, 0, 1);

static enum zmk_settings_store_state state = ZMK_SETTINGS_STORE_MOUNT_FAILED;
static bool save_interrupted;
static bool intent_left;
static uint32_t unreadable_records;
static uint32_t last_apply_us;
static bool notified_unsaved;

struct commit {
    uint8_t data[COMMIT_MAX_SIZE];
    // 0 while nothing is saved
    size_t len;
};

static struct commit live_commit;
static struct commit next_commit;

void zmk_settings_store_lock(void) { k_sem_take(&store_sem, K_FOREVER); }

void zmk_settings_store_unlock(void) { k_sem_give(&store_sem); }

enum zmk_settings_store_state zmk_settings_store_state(void) { return state; }

bool zmk_settings_store_save_interrupted(void) { return save_interrupted; }

uint32_t zmk_settings_store_unreadable_records(void) { return unreadable_records; }

uint32_t zmk_settings_store_last_apply_us(void) { return last_apply_us; }

static void put_crc(uint8_t *buf, size_t len) { sys_put_le32(crc32_ieee(buf, len), &buf[len]); }

/**
 * @param len Length with the CRC.
 */
static bool is_crc_valid(const uint8_t *buf, size_t len) {
    return len > CRC_SIZE && crc32_ieee(buf, len - CRC_SIZE) == sys_get_le32(&buf[len - CRC_SIZE]);
}

// Storage access

static ssize_t store_read(uint16_t id, void *data, size_t len) {
    int err = zmk_settings_store_test_fault(STORE_OP_READ);
    return err < 0 ? err : nvs_read(&fs, id, data, len);
}

static int store_write(uint16_t id, const void *data, size_t len) {
    int err = zmk_settings_store_test_fault(STORE_OP_WRITE);
    if (err == 0) {
        err = nvs_write(&fs, id, data, len);
    }

    return MIN(err, 0);
}

static int store_delete(uint16_t id) {
    int err = zmk_settings_store_test_fault(STORE_OP_DELETE);
    return err < 0 ? err : nvs_delete(&fs, id);
}

static struct nvs_fs *get_stock_fs(void) {
    void *storage = NULL;
    return settings_storage_get(&storage) < 0 ? NULL : storage;
}

/**
 * @retval 0 if the marker is present and intact.
 * @retval -ENOENT if there is certainly no marker.
 * @retval <0 if that is not known.
 */
static int read_marker(uint32_t *generation) {
    struct nvs_fs *stock_fs = get_stock_fs();
    if (!stock_fs) {
        return -ENODEV;
    }

    uint8_t marker[MARKER_SIZE];
    ssize_t len = zmk_settings_store_test_fault(STORE_OP_MARKER_READ);
    if (len == 0) {
        k_mutex_lock(&settings_lock, K_FOREVER);
        len = nvs_read(stock_fs, MARKER_ID, marker, sizeof(marker));
        k_mutex_unlock(&settings_lock);
    }

    if (len < 0) {
        return len;
    }

    *generation = sys_get_le32(&marker[8]);

    if (len != MARKER_SIZE || !is_crc_valid(marker, MARKER_SIZE) ||
        sys_get_le32(marker) != MARKER_MAGIC || marker[4] != MARKER_VERSION || *generation == 0) {
        return -EBADMSG;
    }

    return 0;
}

static int write_marker(uint32_t generation) {
    struct nvs_fs *stock_fs = get_stock_fs();
    if (!stock_fs) {
        return -ENODEV;
    }

    uint8_t marker[MARKER_SIZE] = {0};
    sys_put_le32(MARKER_MAGIC, marker);
    marker[4] = MARKER_VERSION;
    sys_put_le32(generation, &marker[8]);
    put_crc(marker, MARKER_SIZE - CRC_SIZE);

    int err = zmk_settings_store_test_fault(STORE_OP_MARKER_WRITE);
    if (err == 0) {
        k_mutex_lock(&settings_lock, K_FOREVER);
        err = nvs_write(stock_fs, MARKER_ID, marker, sizeof(marker));
        k_mutex_unlock(&settings_lock);
    }

    if (err < 0) {
        return err;
    }

    uint32_t written;
    err = read_marker(&written);
    if (err < 0) {
        return err;
    }

    return written == generation ? 0 : -EIO;
}

static int delete_marker(void) {
    struct nvs_fs *stock_fs = get_stock_fs();
    if (!stock_fs) {
        return -ENODEV;
    }

    int err = zmk_settings_store_test_fault(STORE_OP_MARKER_DELETE);
    if (err == 0) {
        k_mutex_lock(&settings_lock, K_FOREVER);
        err = nvs_delete(stock_fs, MARKER_ID);
        k_mutex_unlock(&settings_lock);
    }

    return err;
}

/**
 * @retval 1 if every byte is erased.
 * @retval 0 if not.
 * @retval <0 if the flash could not be read.
 */
static int is_blank(off_t offset, size_t size) {
    const uint8_t erase_value = flash_get_parameters(fs.flash_device)->erase_value;
    uint8_t buf[32];

    int err = zmk_settings_store_test_fault(STORE_OP_BLANK_CHECK);
    if (err < 0) {
        return err;
    }

    for (size_t done = 0; done < size; done += sizeof(buf)) {
        err = flash_read(fs.flash_device, offset + done, buf, sizeof(buf));
        if (err < 0) {
            return err;
        }

        for (int i = 0; i < sizeof(buf); i++) {
            if (buf[i] != erase_value) {
                return 0;
            }
        }
    }

    return 1;
}

static int init_fs(void) {
#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
    fs.flash_device = zmk_settings_store_test_get_flash();
#endif

    if (!device_is_ready(fs.flash_device)) {
        return -ENODEV;
    }

    struct flash_pages_info page;
    int err = flash_get_page_info_by_offs(fs.flash_device, fs.offset, &page);
    if (err < 0) {
        return err;
    }

    fs.ready = false;
    fs.sector_size = page.size;
    fs.sector_count = DT_REG_SIZE(STORE_PARTITION) / page.size;

    return 0;
}

static int wipe(void) {
    fs.ready = false;

    for (int i = 0; i < fs.sector_count; i++) {
        off_t offset = fs.offset + i * fs.sector_size;

        // Skip blank pages, since each erase stops the CPU for about 85 ms on the nRF52
        int blank = is_blank(offset, fs.sector_size);
        if (blank < 0) {
            return blank;
        }

        if (!blank) {
            int err = flash_erase(fs.flash_device, offset, fs.sector_size);
            if (err < 0) {
                return err;
            }
        }
    }

    return 0;
}

static int write_header(uint32_t generation) {
    uint8_t header[HEADER_SIZE] = {0};
    sys_put_le32(HEADER_MAGIC, header);
    header[4] = HEADER_VERSION;
    sys_put_le32(generation, &header[8]);
    put_crc(header, HEADER_SIZE - CRC_SIZE);

    return store_write(STORE_ID_HEADER, header, sizeof(header));
}

/**
 * @retval 0 if the header is intact.
 * @retval -ENOENT if there is none.
 * @retval -EBADMSG if it is damaged.
 * @retval -EPROTO if a newer firmware wrote it.
 * @retval <0 if it could not be read.
 */
static int read_header(uint32_t *generation) {
    uint8_t header[HEADER_SIZE];
    ssize_t len = store_read(STORE_ID_HEADER, header, sizeof(header));
    if (len < 0) {
        return len;
    }

    // Look at the version first, since a newer format may have another length and CRC
    if (len > 4 && sys_get_le32(header) == HEADER_MAGIC && header[4] > HEADER_VERSION) {
        return -EPROTO;
    }

    if (len != HEADER_SIZE || !is_crc_valid(header, HEADER_SIZE) ||
        sys_get_le32(header) != HEADER_MAGIC || header[4] != HEADER_VERSION) {
        return -EBADMSG;
    }

    *generation = sys_get_le32(&header[8]);

    return 0;
}

/**
 * @brief Clear the partition and tie it to a new marker. There is no marker when this starts, so
 *        a boot after a power loss in here starts it again.
 */
static enum zmk_settings_store_state format_storage(void) {
    uint32_t generation = 0;
    while (generation == 0) {
        generation = sys_rand32_get();
    }

    live_commit.len = 0;
    intent_left = false;

    LOG_INF("zss: format");

    int err = wipe();
    if (err == 0) {
        err = nvs_mount(&fs);
    }

    if (err == 0) {
        err = write_header(generation);
    }

    if (err < 0) {
        LOG_ERR("Failed to clear the settings partition (%d)", err);
        return ZMK_SETTINGS_STORE_MOUNT_FAILED;
    }

    // Make room for the marker first
    zmk_settings_store_delete_legacy_entries();

    // Write the marker last. Without it nothing may be saved, since the next boot clears it again.
    err = write_marker(generation);
    if (err < 0) {
        LOG_ERR("Failed to write the marker of the settings partition (%d)", err);
        return ZMK_SETTINGS_STORE_MARKER_UNREADABLE;
    }

    return ZMK_SETTINGS_STORE_READY;
}

// Commit record

#define FOREACH_FEATURE(_feature) STRUCT_SECTION_FOREACH(zmk_settings_feature, _feature)

static const struct zmk_settings_feature *find_feature(uint8_t id) {
    FOREACH_FEATURE(feature) {
        if (feature->id == id) {
            return feature;
        }
    }

    return NULL;
}

static size_t get_bitmap_size(uint16_t slot_count) { return DIV_ROUND_UP(slot_count, 8); }

static size_t get_block_size(const uint8_t *block) {
    return BLOCK_PRESENT + 2 * get_bitmap_size(sys_get_le16(&block[BLOCK_SLOT_COUNT]));
}

static uint8_t *find_block(struct commit *commit, uint8_t feature_id) {
    if (commit->len == 0) {
        return NULL;
    }

    uint8_t *block = &commit->data[COMMIT_BLOCKS];
    for (int i = 0; i < commit->data[COMMIT_BLOCK_COUNT]; i++) {
        if (block[0] == feature_id) {
            return block;
        }

        block += get_block_size(block);
    }

    return NULL;
}

static uint16_t get_slot_count(struct commit *commit, uint8_t feature_id) {
    const uint8_t *block = find_block(commit, feature_id);
    return block ? sys_get_le16(&block[BLOCK_SLOT_COUNT]) : 0;
}

/**
 * @brief Get the copy of a slot that the commit record names.
 * @retval -1 if the slot has no record.
 */
static int get_live_copy(struct commit *commit, uint8_t feature_id, uint16_t slot) {
    const uint8_t *block = find_block(commit, feature_id);
    if (!block) {
        return -1;
    }

    uint16_t slot_count = sys_get_le16(&block[BLOCK_SLOT_COUNT]);
    const uint8_t *present = &block[BLOCK_PRESENT];
    const uint8_t *copy = &present[get_bitmap_size(slot_count)];
    if (slot >= slot_count || !(present[slot / 8] & BIT(slot % 8))) {
        return -1;
    }

    return copy[slot / 8] & BIT(slot % 8) ? 1 : 0;
}

static uint32_t get_sequence(const struct commit *commit) {
    return commit->len == 0 ? 0 : sys_get_le32(&commit->data[COMMIT_SEQUENCE]);
}

static const uint8_t *get_saved_order(const struct commit *commit) {
    if (commit->len == 0 || !(commit->data[COMMIT_FLAGS] & COMMIT_FLAG_ORDER)) {
        return NULL;
    }

    return &commit->data[COMMIT_ORDER];
}

static enum zmk_settings_store_state check_commit(struct commit *commit) {
    // Look at the version first, since a newer format may have another layout
    if (commit->data[0] > COMMIT_VERSION) {
        return ZMK_SETTINGS_STORE_NEWER_FORMAT;
    }

    if (commit->data[0] != COMMIT_VERSION || commit->len < COMMIT_BLOCKS + CRC_SIZE ||
        commit->len > sizeof(commit->data) ||
        sys_get_le16(&commit->data[COMMIT_LEN]) != commit->len ||
        !is_crc_valid(commit->data, commit->len)) {
        return ZMK_SETTINGS_STORE_CORRUPT;
    }

    size_t end = commit->len - CRC_SIZE;
    size_t offset = COMMIT_BLOCKS;
    for (int i = 0; i < commit->data[COMMIT_BLOCK_COUNT]; i++) {
        const uint8_t *block = &commit->data[offset];
        if (offset + BLOCK_PRESENT > end || offset + get_block_size(block) > end ||
            sys_get_le16(&block[BLOCK_SLOT_COUNT]) > STORE_MAX_SLOTS) {
            return ZMK_SETTINGS_STORE_CORRUPT;
        }

        if (!find_feature(block[0])) {
            return ZMK_SETTINGS_STORE_NEWER_FORMAT;
        }

        offset += get_block_size(block);
    }

    const uint8_t *order = get_saved_order(commit);
    if (order && !zmk_keymap_is_stored_order_valid(order)) {
        return ZMK_SETTINGS_STORE_CORRUPT;
    }

    return ZMK_SETTINGS_STORE_READY;
}

/**
 * @brief Delete every copy that the live commit does not name, then the intent record.
 */
static int sweep_leftovers(void) {
    FOREACH_FEATURE(feature) {
        uint16_t slot_count = MAX(feature->slot_count, get_slot_count(&live_commit, feature->id));
        for (int slot = 0; slot < slot_count; slot++) {
            int live_copy = get_live_copy(&live_commit, feature->id, slot);
            for (int copy = 0; copy < 2; copy++) {
                int err =
                    copy == live_copy ? 0 : store_delete(STORE_ID_RECORD(feature->id, copy, slot));
                if (err < 0) {
                    return err;
                }
            }
        }
    }

    int err = store_delete(STORE_ID_INTENT);
    if (err == 0) {
        intent_left = false;
    }

    return err;
}

static enum zmk_settings_store_state load_commit(void) {
    ssize_t len = store_read(STORE_ID_COMMIT, live_commit.data, sizeof(live_commit.data));
    if (len < 0 && len != -ENOENT) {
        return ZMK_SETTINGS_STORE_CORRUPT;
    }

    if (len > 0) {
        live_commit.len = len;
        enum zmk_settings_store_state result = check_commit(&live_commit);
        if (result != ZMK_SETTINGS_STORE_READY) {
            live_commit.len = 0;
            return result;
        }
    }

    uint8_t intent[INTENT_SIZE];
    len = store_read(STORE_ID_INTENT, intent, sizeof(intent));
    if (len == -ENOENT) {
        return ZMK_SETTINGS_STORE_READY;
    }

    if (len < 0) {
        live_commit.len = 0;
        return ZMK_SETTINGS_STORE_CORRUPT;
    }

    save_interrupted = len != INTENT_SIZE || !is_crc_valid(intent, INTENT_SIZE) ||
                       sys_get_le32(&intent[4]) != get_sequence(&live_commit);

    intent_left = true;
    int err = sweep_leftovers();
    if (err < 0) {
        LOG_WRN("Failed to delete old records, try again at the next save (%d)", err);
    }

    return ZMK_SETTINGS_STORE_READY;
}

static enum zmk_settings_store_state open_storage(void) {
    live_commit.len = 0;
    intent_left = false;
    save_interrupted = false;

    if (init_fs() < 0) {
        return ZMK_SETTINGS_STORE_MOUNT_FAILED;
    }

    uint32_t marker_generation;
    int marker = read_marker(&marker_generation);
    if (marker < 0 && marker != -ENOENT) {
        LOG_ERR("Failed to read the marker of the settings partition (%d)", marker);
        return ZMK_SETTINGS_STORE_MARKER_UNREADABLE;
    }

    // Check before the mount, since it writes an entry to an empty partition
    int blank = is_blank(fs.offset, DT_REG_SIZE(STORE_PARTITION));
    if (blank < 0) {
        return ZMK_SETTINGS_STORE_MOUNT_FAILED;
    }

    uint32_t generation = 0;
    if (!blank) {
        int err = nvs_mount(&fs);
        if (err < 0 && marker == 0) {
            LOG_ERR("Failed to mount the settings partition (%d)", err);
            return ZMK_SETTINGS_STORE_MOUNT_FAILED;
        }

        int header = err < 0 ? -ENOENT : read_header(&generation);
        if (header == -EPROTO) {
            return ZMK_SETTINGS_STORE_NEWER_FORMAT;
        }

        // Without a marker a missing or damaged header does not matter, but a failed read does
        if (header < 0 && (marker == 0 || (header != -ENOENT && header != -EBADMSG))) {
            LOG_ERR("Failed to read the header of the settings partition (%d)", header);
            return ZMK_SETTINGS_STORE_CORRUPT;
        }

        if (marker == 0 && generation == marker_generation) {
            return load_commit();
        }
    }

    // Delete the marker first, so a power loss from here on ends in a new start as well
    if (marker == 0 && delete_marker() < 0) {
        return ZMK_SETTINGS_STORE_MARKER_UNREADABLE;
    }

    return format_storage();
}

// Loading, in two steps. The first reads storage, the second changes the live settings on the key
// thread in one go, so no key press sees half of the old and half of the new settings.

static bool is_record_readable(const struct zmk_settings_feature *feature, uint16_t slot,
                               const uint8_t *buf, ssize_t len) {
    return len > CRC_SIZE && len <= feature->max_record_size && is_crc_valid(buf, len) &&
           buf[0] == feature->format_version && feature->verify(slot, buf, len - CRC_SIZE);
}

static void stage_defaults(void) {
    unreadable_records = 0;

    FOREACH_FEATURE(feature) {
        memset(feature->staged_len, 0, feature->slot_count * sizeof(feature->staged_len[0]));
    }
}

static int stage_records(void) {
    stage_defaults();

    FOREACH_FEATURE(feature) {
        for (int slot = 0; slot < feature->slot_count; slot++) {
            int copy = get_live_copy(&live_commit, feature->id, slot);
            if (copy < 0) {
                continue;
            }

            uint8_t *buf = &feature->staged[slot * feature->max_record_size];
            uint16_t id = STORE_ID_RECORD(feature->id, copy, slot);
            ssize_t len = store_read(id, buf, feature->max_record_size);
            if (len < 0 && len != -ENOENT) {
                return len;
            }

            if (!is_record_readable(feature, slot, buf, len)) {
                LOG_WRN("zss: record 0x%04x is not readable", id);
                unreadable_records++;
                continue;
            }

            feature->staged_len[slot] = len - CRC_SIZE;
        }
    }

    return 0;
}

static void mark_all_clean(void) {
    FOREACH_FEATURE(feature) { feature->mark_clean(); }
}

static int apply_staged_cb(void *order) {
    uint32_t start = k_cycle_get_32();

    FOREACH_FEATURE(feature) {
        int err = feature->before_apply ? feature->before_apply() : 0;
        if (err < 0) {
            return err;
        }
    }

    FOREACH_FEATURE(feature) {
        for (int slot = 0; slot < feature->slot_count; slot++) {
            if (feature->staged_len[slot] > 0) {
                feature->load(slot, &feature->staged[slot * feature->max_record_size],
                              feature->staged_len[slot]);
            } else {
                feature->apply_default(slot);
            }
        }
    }

    zmk_keymap_load_stored_order(order);

    FOREACH_FEATURE(feature) {
        if (feature->after_apply) {
            feature->after_apply();
        }
    }

    mark_all_clean();

    last_apply_us = k_cyc_to_us_near32(k_cycle_get_32() - start);
    LOG_INF("zss: apply took %d us", last_apply_us);

    return 0;
}

static int apply_staged(void) {
    return zmk_settings_apply(apply_staged_cb, (void *)get_saved_order(&live_commit));
}

static int apply_staged_with_retry(void) {
    int err = apply_staged();
    for (int i = 0; i < APPLY_RETRY_COUNT && err == -EBUSY; i++) {
        k_sleep(K_MSEC(APPLY_RETRY_MS));
        err = apply_staged();
    }

    return err;
}

static void load_at_boot(void) {
    state = open_storage();

    // Look for old entries in every state in which the stock settings are known to be readable
    if (state != ZMK_SETTINGS_STORE_MARKER_UNREADABLE) {
        zmk_settings_store_delete_legacy_entries();
    }

    if (state == ZMK_SETTINGS_STORE_READY && stage_records() < 0) {
        state = ZMK_SETTINGS_STORE_CORRUPT;
    }

    if (state != ZMK_SETTINGS_STORE_READY) {
        live_commit.len = 0;
        stage_defaults();
    }

    if (apply_staged_with_retry() < 0) {
        state = ZMK_SETTINGS_STORE_CORRUPT;
    }

    notified_unsaved = false;
    LOG_INF("zss: boot state %d, interrupted %d, unreadable %d, saves %d", state, save_interrupted,
            unreadable_records, get_sequence(&live_commit));
}

void zmk_settings_store_boot(void) {
    load_at_boot();
    zmk_settings_store_unlock();
}

int zmk_settings_store_discard(void) {
    if (state == ZMK_SETTINGS_STORE_READY) {
        int err = stage_records();
        if (err < 0) {
            LOG_ERR("Failed to read the saved settings (%d)", err);
            return err;
        }
    } else {
        stage_defaults();
    }

    return apply_staged();
}

int zmk_settings_store_reset(void) {
    // The storage is not usable until the new marker is written
    state = ZMK_SETTINGS_STORE_MARKER_UNREADABLE;
    int err = delete_marker();
    if (err < 0) {
        LOG_ERR("Failed to delete the marker of the settings partition (%d)", err);
        return err;
    }

    err = init_fs();
    state = err < 0 ? ZMK_SETTINGS_STORE_MOUNT_FAILED : format_storage();
    if (state == ZMK_SETTINGS_STORE_MOUNT_FAILED) {
        return -EIO;
    }

    save_interrupted = false;
    stage_defaults();
    err = apply_staged_with_retry();
    if (err < 0) {
        return err;
    }

    return state == ZMK_SETTINGS_STORE_READY ? 0 : -EIO;
}

// Saving

static bool is_slot_live(struct commit *commit, uint8_t feature_id, uint16_t slot, int copy) {
    return copy >= 0 && get_live_copy(commit, feature_id, slot) == copy;
}

/**
 * @brief Get the copy that only the first of two commits names.
 * @retval -1 if there is none.
 */
static int get_copy_only_in(struct commit *commit, struct commit *other, uint8_t feature_id,
                            uint16_t slot) {
    int copy = get_live_copy(commit, feature_id, slot);
    return is_slot_live(other, feature_id, slot, copy) ? -1 : copy;
}

static bool has_changes(void) {
    if (zmk_keymap_stored_order_changed()) {
        return true;
    }

    FOREACH_FEATURE(feature) {
        for (int slot = 0; slot < feature->slot_count; slot++) {
            if (feature->slot_dirty(slot)) {
                return true;
            }
        }
    }

    return false;
}

bool zmk_settings_store_unsaved(void) {
    return has_changes() || zmk_physical_layouts_check_unsaved_selection() > 0;
}

void zmk_settings_store_notify_unsaved(void) {
    bool unsaved = zmk_settings_store_unsaved();
    if (unsaved == notified_unsaved) {
        return;
    }

    notified_unsaved = unsaved;
#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)
    raise_zmk_studio_rpc_notification((struct zmk_studio_rpc_notification){
        .notification = ZMK_RPC_NOTIFICATION(keymap, unsaved_changes_status_changed, unsaved)});
#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)
}

/**
 * @brief Fill in the record that names the copies of the coming save.
 * @retval -ENOMEM if it does not fit.
 */
static int prepare_next_commit(void) {
    uint8_t *data = next_commit.data;
    memset(data, 0, sizeof(next_commit.data));

    data[0] = COMMIT_VERSION;
    sys_put_le32(get_sequence(&live_commit) + 1, &data[COMMIT_SEQUENCE]);

    if (zmk_keymap_get_stored_order(&data[COMMIT_ORDER])) {
        data[COMMIT_FLAGS] |= COMMIT_FLAG_ORDER;

        if (!zmk_keymap_is_stored_order_valid(&data[COMMIT_ORDER])) {
            return -EINVAL;
        }
    }

    size_t offset = COMMIT_BLOCKS;
    FOREACH_FEATURE(feature) {
        const uint8_t *old_block = find_block(&live_commit, feature->id);
        // Keep the slots of a firmware that had more of them
        uint16_t old_count = get_slot_count(&live_commit, feature->id);
        uint16_t slot_count = MAX(feature->slot_count, old_count);
        size_t bitmap_size = get_bitmap_size(slot_count);
        uint8_t *block = &data[offset];

        if (offset + BLOCK_PRESENT + 2 * bitmap_size + CRC_SIZE > sizeof(next_commit.data)) {
            return -ENOMEM;
        }

        block[0] = feature->id;
        sys_put_le16(slot_count, &block[BLOCK_SLOT_COUNT]);
        uint8_t *present = &block[BLOCK_PRESENT];
        uint8_t *copy = &present[bitmap_size];

        if (old_block) {
            size_t old_size = get_bitmap_size(old_count);
            memcpy(present, &old_block[BLOCK_PRESENT], old_size);
            memcpy(copy, &old_block[BLOCK_PRESENT + old_size], old_size);
        }

        for (int slot = 0; slot < feature->slot_count; slot++) {
            uint8_t mask = BIT(slot % 8);
            if (!feature->slot_in_use(slot)) {
                present[slot / 8] &= ~mask;
            } else if (feature->slot_dirty(slot)) {
                // Leave the live copy alone until the commit
                bool to_second_copy = get_live_copy(&live_commit, feature->id, slot) == 0;
                present[slot / 8] |= mask;
                WRITE_BIT(copy[slot / 8], slot % 8, to_second_copy);
            }
        }

        data[COMMIT_BLOCK_COUNT]++;
        offset += BLOCK_PRESENT + 2 * bitmap_size;
    }

    next_commit.len = offset + CRC_SIZE;
    sys_put_le16(next_commit.len, &data[COMMIT_LEN]);
    put_crc(data, offset);

    return 0;
}

static size_t get_entry_size(size_t len) {
    return ROUND_UP(len, fs.flash_parameters->write_block_size) + NVS_ENTRY_SIZE;
}

static int check_space(void) {
    // Keep a sector free for garbage collection and for what does not fit at the end of a sector
    size_t needed = fs.sector_size + get_entry_size(next_commit.len) + get_entry_size(INTENT_SIZE);

    FOREACH_FEATURE(feature) {
        for (int slot = 0; slot < feature->slot_count; slot++) {
            if (get_copy_only_in(&next_commit, &live_commit, feature->id, slot) >= 0) {
                needed += get_entry_size(feature->max_record_size);
            }

            if (get_copy_only_in(&live_commit, &next_commit, feature->id, slot) >= 0) {
                needed += NVS_ENTRY_SIZE;
            }
        }
    }

    ssize_t available = nvs_calc_free_space(&fs);
    if (available < 0) {
        return available;
    }

    return available < needed ? -ENOSPC : 0;
}

static int write_intent(void) {
    uint8_t intent[INTENT_SIZE];
    sys_put_le32(INTENT_MAGIC, intent);
    sys_put_le32(get_sequence(&next_commit), &intent[4]);
    put_crc(intent, INTENT_SIZE - CRC_SIZE);

    return store_write(STORE_ID_INTENT, intent, sizeof(intent));
}

static int write_record(const struct zmk_settings_feature *feature, uint16_t slot, int copy) {
    // Nothing else uses the staging area while the store is locked
    uint8_t *buf = feature->staged;
    size_t len = feature->encode(slot, buf);
    put_crc(buf, len);
    len += CRC_SIZE;
    uint32_t crc = sys_get_le32(&buf[len - CRC_SIZE]);

    uint16_t id = STORE_ID_RECORD(feature->id, copy, slot);
    int err = store_write(id, buf, len);
    if (err < 0) {
        return err;
    }

    memset(buf, 0, len);
    ssize_t read_len = store_read(id, buf, len);
    if (read_len < 0) {
        return read_len;
    }

    return read_len == len && is_crc_valid(buf, len) && sys_get_le32(&buf[len - CRC_SIZE]) == crc
               ? 0
               : -EIO;
}

static int write_new_copies(void) {
    FOREACH_FEATURE(feature) {
        for (int slot = 0; slot < feature->slot_count; slot++) {
            int copy = get_copy_only_in(&next_commit, &live_commit, feature->id, slot);
            int err = copy < 0 ? 0 : write_record(feature, slot, copy);
            if (err < 0) {
                return err;
            }
        }
    }

    return 0;
}

/**
 * @brief Delete the copies that only this commit names, then the intent record.
 */
static void delete_copies_only_in(struct commit *commit, struct commit *other) {
    intent_left = true;

    FOREACH_FEATURE(feature) {
        for (int slot = 0; slot < feature->slot_count; slot++) {
            int copy = get_copy_only_in(commit, other, feature->id, slot);
            if (copy >= 0 && store_delete(STORE_ID_RECORD(feature->id, copy, slot)) < 0) {
                // The intent record stays, so the next save or boot tries again
                return;
            }
        }
    }

    intent_left = store_delete(STORE_ID_INTENT) < 0;
}

/**
 * @brief Write the commit record and find out which one storage holds afterwards.
 *
 * @retval 0 if it is the new one.
 * @retval -ECANCELED if it is still the old one.
 * @retval <0 if it is not known.
 */
static int write_commit(void) {
    static uint8_t stored[COMMIT_MAX_SIZE];

    int write_err = store_write(STORE_ID_COMMIT, next_commit.data, next_commit.len);
    if (write_err < 0) {
        LOG_ERR("Failed to write the commit record (%d)", write_err);
    }

    ssize_t len = store_read(STORE_ID_COMMIT, stored, sizeof(stored));
    if (len == next_commit.len && memcmp(stored, next_commit.data, len) == 0) {
        return 0;
    }

    bool is_old = live_commit.len == 0
                      ? len == -ENOENT
                      : len == live_commit.len && memcmp(stored, live_commit.data, len) == 0;

    return is_old ? -ECANCELED : -EIO;
}

static int mark_saved_cb(void *arg) {
    mark_all_clean();
    zmk_keymap_mark_order_stored();
    return 0;
}

static int save_records(void) {
    int err = intent_left ? sweep_leftovers() : 0;
    if (err == 0) {
        err = prepare_next_commit();
    }

    if (err == 0) {
        err = check_space();
    }

    if (err < 0) {
        return err;
    }

    err = write_intent();
    if (err == 0) {
        err = write_new_copies();
    }

    if (err == 0) {
        err = write_commit();
        if (err < 0 && err != -ECANCELED) {
            // Either commit may be the one the next boot finds, so keep the copies of both
            state = ZMK_SETTINGS_STORE_CORRUPT;
            live_commit.len = 0;
            return err;
        }
    }

    if (err < 0) {
        delete_copies_only_in(&next_commit, &live_commit);
        return err;
    }

    delete_copies_only_in(&live_commit, &next_commit);
    live_commit = next_commit;
    save_interrupted = false;

    return zmk_settings_apply(mark_saved_cb, NULL);
}

int zmk_settings_store_save(void) {
    if (state != ZMK_SETTINGS_STORE_READY) {
        return -ENOTSUP;
    }

    int err = has_changes() ? save_records() : 0;
    if (err < 0) {
        LOG_ERR("Failed to save the settings (%d)", err);
        return err;
    }

    // The layout lives in the stock settings, outside the commit. A board with one layout never
    // gets here.
    if (zmk_physical_layouts_check_unsaved_selection() > 0) {
        err = zmk_physical_layouts_save_selected();
    }

    return MIN(err, 0);
}

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

void zmk_settings_store_test_reload(void) { load_at_boot(); }

struct nvs_fs *zmk_settings_store_test_get_fs(void) { return &fs; }

#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
