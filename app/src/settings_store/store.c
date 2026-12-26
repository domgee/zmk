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
 * tells the next boot to look for leftover copies. A save counts as done only when a fresh mount
 * finds its commit record, since NVS can report success for what the next mount erases.
 *
 * Two markers in the stock settings hold the same generation as the header here. A factory reset
 * erases both, so this partition has to be cleared too when both are missing. NVS reports a damaged
 * entry as missing, so one marker alone could not tell. Nothing else ever clears the partition
 * except a reset by the user. Any doubt leaves the bytes as they are.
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
#define MARKER_ENTRY_SIZE (MARKER_SIZE + NVS_ENTRY_SIZE)
// NVS counts these as free in each sector, but keeps them for the end of a garbage collection and
// for a delete
#define SECTOR_RESERVE (2 * NVS_ENTRY_SIZE)

// In the first marker while the partition is about to be cleared, since the markers belong to
// other content. No header has this generation.
#define GENERATION_CLEARING 0

#define APPLY_RETRY_COUNT 100
#define APPLY_RETRY_MS 10

// Serializes the marker with the stock settings
extern struct k_mutex settings_lock;

static struct nvs_fs fs = {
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
// Whether storage lacks the live settings, so a save has to write every slot
static bool all_changed;
// Whether the staging area collects the records of a restore. staged_len holds the bytes received
// so far then, with the CRC.
static bool restore_active;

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

/**
 * @retval 1 if every byte is erased.
 * @retval 0 if not.
 * @retval <0 if the flash could not be read.
 */
static int is_erased(const struct device *flash, off_t offset, size_t size) {
    const uint8_t erase_value = flash_get_parameters(flash)->erase_value;
    uint8_t buf[32];

    for (size_t done = 0; done < size; done += sizeof(buf)) {
        size_t part = MIN(size - done, sizeof(buf));
        int err = flash_read(flash, offset + done, buf, part);
        if (err < 0) {
            return err;
        }

        for (int i = 0; i < part; i++) {
            if (buf[i] != erase_value) {
                return 0;
            }
        }
    }

    return 1;
}

static struct nvs_fs *get_stock_fs(void) {
    void *storage = NULL;
    return settings_storage_get(&storage) < 0 ? NULL : storage;
}

static uint32_t get_marker_magic(uint32_t generation) {
    return generation == GENERATION_CLEARING ? MARKER_CLEARING_MAGIC : MARKER_MAGIC;
}

/**
 * @retval 0 if the marker is present and intact.
 * @retval -ENOENT if NVS does not find it.
 * @retval <0 if that is not known.
 */
static int read_marker(uint16_t id, uint32_t *generation) {
    struct nvs_fs *stock_fs = get_stock_fs();
    if (!stock_fs) {
        return -ENODEV;
    }

    uint8_t marker[MARKER_SIZE];
    ssize_t len = zmk_settings_store_test_fault(STORE_OP_MARKER_READ);
    if (len == 0) {
        k_mutex_lock(&settings_lock, K_FOREVER);
        len = nvs_read(stock_fs, id, marker, sizeof(marker));
        k_mutex_unlock(&settings_lock);
    }

    if (len < 0) {
        return len;
    }

    *generation = sys_get_le32(&marker[8]);

    if (len != MARKER_SIZE || !is_crc_valid(marker, MARKER_SIZE) || marker[4] != MARKER_VERSION) {
        return -EBADMSG;
    }

    return sys_get_le32(marker) == get_marker_magic(*generation) ? 0 : -EBADMSG;
}

/**
 * @brief Read both markers. One intact marker is enough.
 *
 * @param other_id The marker that is not intact, if one is and the other is not.
 * @param other 0 if both are intact, or else the error of the one that is not.
 * @retval 0 if there is a marker.
 * @retval -ENOENT if the partition has to be cleared, since both are missing as after a factory
 *         reset, or since that was about to happen.
 * @retval <0 if that is not known, or if they disagree.
 */
static int read_markers(uint32_t *generation, uint16_t *other_id, int *other) {
    uint32_t second_generation;
    int first = read_marker(MARKER_ID_FIRST, generation);
    int second = read_marker(MARKER_ID_SECOND, &second_generation);
    *other_id = first == 0 ? MARKER_ID_SECOND : MARKER_ID_FIRST;

    if (first == 0 && *generation == GENERATION_CLEARING) {
        *other = second;
        return -ENOENT;
    }

    if (first == 0) {
        *other = second;
        return second == 0 && *generation != second_generation ? -EBADMSG : 0;
    }

    *other = first;
    if (second == 0) {
        *generation = second_generation;
        return 0;
    }

    return first == -ENOENT ? second : first;
}

/**
 * @brief Use up some bytes if the next marker would fill the sector exactly.
 *
 * NVS cannot mount the stock settings anymore after a power loss within such an entry, and the
 * bonds would be gone. The marker goes to the next sector then. A cut within the entry here is
 * harmless, since it does not fill the sector.
 */
static int avoid_full_sector(struct nvs_fs *stock_fs) {
    if (stock_fs->ate_wra - stock_fs->data_wra != MARKER_ENTRY_SIZE) {
        return 0;
    }

    const uint32_t filler = 0;
    int err = nvs_write(stock_fs, MARKER_ID_FILLER, &filler, sizeof(filler));
    return err < 0 ? err : nvs_delete(stock_fs, MARKER_ID_FILLER);
}

static int write_marker(uint16_t id, uint32_t generation) {
    struct nvs_fs *stock_fs = get_stock_fs();
    if (!stock_fs) {
        return -ENODEV;
    }

    uint8_t marker[MARKER_SIZE] = {0};
    sys_put_le32(get_marker_magic(generation), marker);
    marker[4] = MARKER_VERSION;
    sys_put_le32(generation, &marker[8]);
    put_crc(marker, MARKER_SIZE - CRC_SIZE);

    int err = zmk_settings_store_test_fault(STORE_OP_MARKER_WRITE);
    if (err == 0) {
        k_mutex_lock(&settings_lock, K_FOREVER);
        err = avoid_full_sector(stock_fs);
        if (err == 0) {
            err = nvs_write(stock_fs, id, marker, sizeof(marker));
        }

        k_mutex_unlock(&settings_lock);
    }

    if (err < 0) {
        return err;
    }

    uint32_t written;
    err = read_marker(id, &written);
    if (err < 0) {
        return err;
    }

    return written == generation ? 0 : -EIO;
}

/**
 * @brief Get the free bytes of the stock settings that new entries can use at best.
 */
static ssize_t get_stock_room(struct nvs_fs *stock_fs) {
    k_mutex_lock(&settings_lock, K_FOREVER);
    ssize_t available = nvs_calc_free_space(stock_fs);
    k_mutex_unlock(&settings_lock);

    return available - (stock_fs->sector_count - 1) * SECTOR_RESERVE;
}

/**
 * @brief Whether NVS surely finds room for a number of markers. If not, it may collect every
 *        sector of the stock settings in vain, and again at each boot.
 */
static bool has_sure_room_for_markers(int count) {
    struct nvs_fs *stock_fs = get_stock_fs();
    if (!stock_fs) {
        return false;
    }

    // At worst the free bytes are spread evenly over every sector but the one NVS keeps empty when
    // the last marker is written
    return get_stock_room(stock_fs) >= (stock_fs->sector_count - 1 + count - 1) * MARKER_ENTRY_SIZE;
}

static bool is_sector_closed(struct nvs_fs *stock_fs, uint16_t sector) {
    off_t end = stock_fs->offset + (sector + 1) * stock_fs->sector_size;
    return is_erased(stock_fs->flash_device, end - NVS_ENTRY_SIZE, NVS_ENTRY_SIZE) == 0;
}

/**
 * @brief Whether the next mount of the stock settings goes on in the sector in use now.
 *
 * NVS ignores a failed close of a sector and can go on after a failed garbage collection. The next
 * mount then erases the newest sector. Only look, since a mount could erase it right now.
 */
static bool is_stock_sector_kept(void) {
    struct nvs_fs *stock_fs = get_stock_fs();
    if (!stock_fs) {
        return false;
    }

    k_mutex_lock(&settings_lock, K_FOREVER);

    const uint16_t count = stock_fs->sector_count;
    uint16_t current = stock_fs->ate_wra >> 16;
    uint16_t next = (current + 1) % count;
    bool is_next_erased =
        is_erased(stock_fs->flash_device, stock_fs->offset + next * stock_fs->sector_size,
                  stock_fs->sector_size) == 1;

    // A mount takes the first open sector behind a closed one, or the first sector if all are open
    uint16_t found = 0;
    for (int i = 0; i < count; i++) {
        uint16_t following = (i + 1) % count;
        if (is_sector_closed(stock_fs, i) && !is_sector_closed(stock_fs, following)) {
            found = following;
            break;
        }
    }

    k_mutex_unlock(&settings_lock);

    return is_next_erased && found == current;
}

/**
 * @brief Write both markers when there is none. Stop at the first failure, since what is written
 *        after it can be gone after a restart.
 */
static int write_new_markers(uint32_t generation) {
    // The deletes before this may have failed without an error
    if (!is_stock_sector_kept()) {
        return -EIO;
    }

    if (!has_sure_room_for_markers(2)) {
        return -ENOSPC;
    }

    int err = write_marker(MARKER_ID_FIRST, generation);
    if (err == 0) {
        err = write_marker(MARKER_ID_SECOND, generation);
    }

    if (err < 0) {
        return err;
    }

    return is_stock_sector_kept() ? 0 : -EIO;
}

/**
 * @brief Write the marker that is lost, and leave the intact one alone.
 */
static void restore_lost_marker(uint16_t id, uint32_t generation) {
    if (!has_sure_room_for_markers(1)) {
        LOG_WRN("No room to write the lost marker of the settings partition again");
        return;
    }

    LOG_WRN("Write the lost marker of the settings partition again");
    int err = write_marker(id, generation);
    if (err < 0) {
        LOG_ERR("Failed to write the lost marker of the settings partition (%d)", err);
    }
}

/**
 * @brief Delete both markers. A power loss in between leaves the first one, so the settings stay
 *        whole, or the clearing of the partition goes on.
 */
static int delete_markers(void) {
    static const uint16_t ids[] = {MARKER_ID_SECOND, MARKER_ID_FIRST};

    struct nvs_fs *stock_fs = get_stock_fs();
    if (!stock_fs) {
        return -ENODEV;
    }

    for (int i = 0; i < ARRAY_SIZE(ids); i++) {
        int err = zmk_settings_store_test_fault(STORE_OP_MARKER_DELETE);
        if (err == 0) {
            k_mutex_lock(&settings_lock, K_FOREVER);
            err = nvs_delete(stock_fs, ids[i]);
            k_mutex_unlock(&settings_lock);
        }

        if (err < 0) {
            return err;
        }
    }

    return 0;
}

static int is_blank(off_t offset, size_t size) {
    int err = zmk_settings_store_test_fault(STORE_OP_BLANK_CHECK);
    return err < 0 ? err : is_erased(fs.flash_device, offset, size);
}

static int init_fs(void) {
    fs.flash_device = zmk_settings_flash_guard_get();
    if (!fs.flash_device) {
        return -ENODEV;
    }

    zmk_settings_flash_guard_clear();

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

/**
 * @brief Whether a mount ended with a positive value only because the sector in use is full.
 *
 * NVS returns 1 when it looks for the first free byte and finds none. That happens after a write
 * was cut off within the last entry of a sector. Both write positions are set by then, and the next
 * write starts a new sector. NVS only leaves out the lookup cache, so do not go on with one.
 */
static bool is_only_sector_full(int err) {
    return err > 0 && fs.ate_wra == fs.data_wra && !IS_ENABLED(CONFIG_NVS_LOOKUP_CACHE);
}

/**
 * @brief Mount the partition again, as the next boot will. Everything that uses it holds the store
 *        lock, so nothing reads it meanwhile.
 */
static int mount(void) {
    fs.ready = false;
    zmk_settings_flash_guard_clear();

    int err = nvs_mount(&fs);
    if (is_only_sector_full(err)) {
        LOG_INF("zss: mounted with a full sector");
        fs.ready = true;
        err = 0;
    } else if (err > 0) {
        err = -EIO;
    }

    if (err == 0 && zmk_settings_flash_guard_has_failed()) {
        // The mount takes a failed read for a used sector and goes on
        fs.ready = false;
        err = -EIO;
    }

    return err;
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

            if (is_blank(offset, fs.sector_size) != 1) {
                return -EIO;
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
 * @brief Write the markers of an empty partition. Nothing may be saved unless both survive a
 *        restart, since the next boot could clear it.
 */
static enum zmk_settings_store_state tie_to_markers(uint32_t generation) {
    // Make room for the markers first
    zmk_settings_store_delete_legacy_entries();

    int err = write_new_markers(generation);
    if (err < 0) {
        LOG_ERR("Failed to write the markers of the settings partition (%d)", err);
        return ZMK_SETTINGS_STORE_MARKER_UNREADABLE;
    }

    return ZMK_SETTINGS_STORE_READY;
}

/**
 * @brief Clear the partition and tie it to new markers. There is none when this starts, so a boot
 *        after a power loss in here starts it again.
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
        err = mount();
    }

    if (err == 0) {
        err = write_header(generation);
    }

    if (err < 0) {
        LOG_ERR("Failed to clear the settings partition (%d)", err);
        return ZMK_SETTINGS_STORE_MOUNT_FAILED;
    }

    return tie_to_markers(generation);
}

// Commit record

#define FOREACH_FEATURE(_feature) STRUCT_SECTION_FOREACH(zmk_settings_feature, _feature)

static const struct zmk_settings_feature *find_feature(uint32_t id) {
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

bool zmk_settings_store_has_record(uint8_t feature_id, uint16_t slot) {
    return get_live_copy(&live_commit, feature_id, slot) >= 0;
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
 * @retval 0 if storage holds this commit record, or none if nothing is saved.
 * @retval -ECANCELED if it holds another one.
 * @retval <0 if it could not be read.
 */
static int check_stored_commit(const struct commit *commit) {
    static uint8_t stored[COMMIT_MAX_SIZE];

    ssize_t len = store_read(STORE_ID_COMMIT, stored, sizeof(stored));
    if (len < 0 && len != -ENOENT) {
        return len;
    }

    bool is_same = commit->len == 0
                       ? len == -ENOENT
                       : len == commit->len && memcmp(stored, commit->data, commit->len) == 0;

    return is_same ? 0 : -ECANCELED;
}

/**
 * @brief Mount the partition again and check that the live commit is still there. Do this after
 *        every failure too, since NVS does not repair what it left behind before the next mount.
 */
static int recheck_live_commit(void) {
    int err = mount();
    return err < 0 ? err : check_stored_commit(&live_commit);
}

/**
 * @brief Stop saving until a restart or a reset, and leave the bytes as they are.
 */
static void refuse_saves(void) {
    state = ZMK_SETTINGS_STORE_CORRUPT;
    live_commit.len = 0;
}

/**
 * @retval 1 if storage holds a record of a feature, named by a commit or not.
 * @retval 0 if not.
 * @retval <0 if it could not be read.
 */
static int has_records(void) {
    uint8_t version;

    FOREACH_FEATURE(feature) {
        for (int slot = 0; slot < feature->slot_count; slot++) {
            for (int copy = 0; copy < 2; copy++) {
                ssize_t len =
                    store_read(STORE_ID_RECORD(feature->id, copy, slot), &version, sizeof(version));
                if (len != -ENOENT) {
                    return len < 0 ? len : 1;
                }
            }
        }
    }

    return 0;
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
        // A save writes the intent before its records, so records alone mean that a commit is lost
        return live_commit.len == 0 && has_records() != 0 ? ZMK_SETTINGS_STORE_CORRUPT
                                                          : ZMK_SETTINGS_STORE_READY;
    }

    bool is_intent_valid = len == INTENT_SIZE && is_crc_valid(intent, INTENT_SIZE);
    uint32_t sequence = is_intent_valid ? sys_get_le32(&intent[4]) : 0;

    // The commit before the save that was cut off must be there, else no copy may be deleted
    if (len < 0 ||
        (is_intent_valid ? sequence > get_sequence(&live_commit) + 1 : live_commit.len == 0)) {
        LOG_ERR("The commit record before save %d is lost", sequence);
        live_commit.len = 0;
        return ZMK_SETTINGS_STORE_CORRUPT;
    }

    save_interrupted = !is_intent_valid || sequence != get_sequence(&live_commit);

    // Leave the clean-up to the boot, once the saved settings are live
    intent_left = true;

    return ZMK_SETTINGS_STORE_READY;
}

/**
 * @brief Whether the partition was cleared but its markers could not be written.
 */
static bool is_only_header_left(void) {
    uint8_t value;
    return store_read(STORE_ID_COMMIT, &value, sizeof(value)) == -ENOENT &&
           store_read(STORE_ID_INTENT, &value, sizeof(value)) == -ENOENT && has_records() == 0;
}

static enum zmk_settings_store_state open_storage(void) {
    live_commit.len = 0;
    intent_left = false;
    save_interrupted = false;

    if (init_fs() < 0) {
        return ZMK_SETTINGS_STORE_MOUNT_FAILED;
    }

    uint32_t marker_generation;
    uint16_t other_id;
    int other_marker;
    int marker = read_markers(&marker_generation, &other_id, &other_marker);
    if (marker < 0 && marker != -ENOENT) {
        LOG_ERR("Failed to read the markers of the settings partition (%d)", marker);
        return ZMK_SETTINGS_STORE_MARKER_UNREADABLE;
    }

    // Check before the mount, since it writes an entry to an empty partition
    int blank = is_blank(fs.offset, DT_REG_SIZE(STORE_PARTITION));
    if (blank < 0) {
        return ZMK_SETTINGS_STORE_MOUNT_FAILED;
    }

    uint32_t generation = 0;
    bool keep_header = false;
    if (!blank) {
        int err = mount();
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
            // Leave a marker alone that could not be read, since it may be intact
            if (other_marker == -ENOENT || other_marker == -EBADMSG) {
                restore_lost_marker(other_id, generation);
            }

            return load_commit();
        }

        // Clear content of another generation only if both markers say so
        if (marker == 0 && other_marker < 0) {
            LOG_ERR("The only marker of the settings partition belongs to other content (%d)",
                    other_marker);
            return ZMK_SETTINGS_STORE_MARKER_UNREADABLE;
        }

        // Record the decision, since a power loss could leave one of the two markers
        if (marker == 0 && (!has_sure_room_for_markers(1) ||
                            write_marker(MARKER_ID_FIRST, GENERATION_CLEARING) < 0)) {
            return ZMK_SETTINGS_STORE_MARKER_UNREADABLE;
        }

        // Try only the markers again then, so a boot that cannot write them erases nothing
        keep_header = marker == -ENOENT && header == 0 && generation != 0 && is_only_header_left();
    }

    // Delete the markers first, so a power loss from here on ends in a new start as well
    if (delete_markers() < 0) {
        return ZMK_SETTINGS_STORE_MARKER_UNREADABLE;
    }

    return keep_header ? tie_to_markers(generation) : format_storage();
}

// Loading, in two steps. The first reads storage, the second changes the live settings on the key
// thread in one go, so no key press sees half of the old and half of the new settings.

static bool is_record_readable(const struct zmk_settings_feature *feature, uint16_t slot,
                               const uint8_t *buf, ssize_t len) {
    return len > CRC_SIZE && len <= feature->max_record_size && is_crc_valid(buf, len) &&
           buf[0] == feature->format_version && feature->verify(slot, buf, len - CRC_SIZE);
}

static void clear_staged(void) {
    restore_active = false;

    FOREACH_FEATURE(feature) {
        memset(feature->staged_len, 0, feature->slot_count * sizeof(feature->staged_len[0]));
    }
}

static void stage_defaults(void) {
    unreadable_records = 0;
    clear_staged();
}

static int stage_records(void) {
    uint32_t unreadable_count = 0;
    clear_staged();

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
                // A restore relies on the count, so never lower it before every record was read
                unreadable_records = MAX(unreadable_records, unreadable_count);
                return len;
            }

            if (!is_record_readable(feature, slot, buf, len)) {
                LOG_WRN("zss: record 0x%04x is not readable", id);
                unreadable_count++;
                continue;
            }

            feature->staged_len[slot] = len - CRC_SIZE;
        }
    }

    unreadable_records = unreadable_count;

    return 0;
}

static void mark_all_clean(void) {
    FOREACH_FEATURE(feature) { feature->mark_clean(); }
    all_changed = false;
}

static int apply_staged_cb(void *order) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    int fault = zmk_settings_store_test_fault(STORE_OP_APPLY);
    if (fault < 0) {
        return fault;
    }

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

static int apply_staged_order(const uint8_t *order) {
    return zmk_settings_apply(apply_staged_cb, (void *)order);
}

static int apply_staged_order_with_retry(const uint8_t *order) {
    int err = apply_staged_order(order);
    for (int i = 0; i < APPLY_RETRY_COUNT && err == -EBUSY; i++) {
        k_sleep(K_MSEC(APPLY_RETRY_MS));
        err = apply_staged_order(order);
    }

    return err;
}

static const uint8_t *get_order_to_load(void) {
    // The defaults go with the order of the keymap file, also while a commit is still in RAM
    return state == ZMK_SETTINGS_STORE_READY ? get_saved_order(&live_commit) : NULL;
}

static int apply_staged(void) { return apply_staged_order(get_order_to_load()); }

static int apply_staged_with_retry(void) {
    return apply_staged_order_with_retry(get_order_to_load());
}

/**
 * @brief Make the saved settings live, or the defaults if the storage is not ready.
 */
static void apply_at_boot(void) {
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
}

/**
 * @brief Clean up after a save that was cut off.
 *
 * @retval false if storage does not hold the live commit anymore, or if that is not known.
 */
static bool sweep_at_boot(void) {
    int err = sweep_leftovers();
    if (err == 0) {
        return true;
    }

    LOG_WRN("Failed to delete old records, try again at the next save (%d)", err);

    return recheck_live_commit() == 0;
}

static void load_at_boot(void) {
    state = open_storage();

    // Look for old entries in every state in which the stock settings are known to be readable
    if (state != ZMK_SETTINGS_STORE_MARKER_UNREADABLE) {
        zmk_settings_store_delete_legacy_entries();
    }

    apply_at_boot();

    // Clean up only now, since it looks for every slot and the first keys need the saved settings.
    // Delete nothing when the storage could not be read.
    if (state == ZMK_SETTINGS_STORE_READY && intent_left && !sweep_at_boot()) {
        // Go on with the defaults, as the next boot will
        state = ZMK_SETTINGS_STORE_CORRUPT;
        apply_at_boot();
    }

    // A slot that nothing refers to is unsaved from the start, and its save has to be told
    notified_unsaved = zmk_settings_store_unsaved();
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
    restore_active = false;

    // More writes could cost the bonds then. A restart repairs the stock settings.
    if (!is_stock_sector_kept()) {
        LOG_ERR("A write of the stock settings failed, so a reset has to wait for a restart");
        return -EIO;
    }

    // The storage is not usable until a new marker is written
    state = ZMK_SETTINGS_STORE_MARKER_UNREADABLE;
    int err = delete_markers();
    if (err < 0) {
        LOG_ERR("Failed to delete the markers of the settings partition (%d)", err);
        return err;
    }

    err = init_fs();
    state = err < 0 ? ZMK_SETTINGS_STORE_MOUNT_FAILED : format_storage();
    // Until the defaults are applied the live settings differ from storage
    all_changed = true;
    if (state == ZMK_SETTINGS_STORE_MOUNT_FAILED) {
        return -EIO;
    }

    save_interrupted = false;
    stage_defaults();
    err = apply_staged_with_retry();
    if (err < 0) {
        LOG_ERR("The storage is cleared, but the settings in use could not be reset (%d)", err);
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

static bool is_slot_changed(const struct zmk_settings_feature *feature, uint16_t slot) {
    if (!all_changed && !feature->slot_dirty(slot)) {
        return false;
    }

    // A slot that was added and removed again has nothing to save or delete
    return feature->slot_in_use(slot) || get_live_copy(&live_commit, feature->id, slot) >= 0;
}

static void refresh_feature(const struct zmk_settings_feature *feature) {
    if (feature->refresh) {
        feature->refresh();
    }
}

static bool has_changes(void) {
    if (zmk_keymap_stored_order_changed()) {
        return true;
    }

    FOREACH_FEATURE(feature) {
        refresh_feature(feature);

        for (int slot = 0; slot < feature->slot_count; slot++) {
            if (is_slot_changed(feature, slot)) {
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

    if (zmk_keymap_get_stored_order(&data[COMMIT_ORDER], get_saved_order(&live_commit))) {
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

        refresh_feature(feature);

        for (int slot = 0; slot < feature->slot_count; slot++) {
            uint8_t mask = BIT(slot % 8);
            // Keep the record of a slot that nobody touched, also one that this firmware cannot
            // read and therefore shows as not in use
            if (!is_slot_changed(feature, slot)) {
                continue;
            }

            if (!feature->slot_in_use(slot)) {
                present[slot / 8] &= ~mask;
            } else {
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

/**
 * @brief Encode a live slot with its CRC at the start of the staging area. Nothing else uses that
 *        while the store is locked.
 */
static size_t encode_record(const struct zmk_settings_feature *feature, uint16_t slot) {
    size_t len = feature->encode(slot, feature->staged);
    put_crc(feature->staged, len);

    return len + CRC_SIZE;
}

static int write_record(const struct zmk_settings_feature *feature, uint16_t slot, int copy) {
    uint8_t *buf = feature->staged;
    size_t len = encode_record(feature, slot);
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

static int mark_saved_cb(void *arg) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    mark_all_clean();
    zmk_keymap_mark_order_stored();
    return 0;
}

/**
 * @brief Write the intent, the new copies and the commit record.
 */
static int write_next_commit(void) {
    int err = write_intent();
    if (err == 0) {
        err = write_new_copies();
    }

    if (err == 0) {
        err = store_write(STORE_ID_COMMIT, next_commit.data, next_commit.len);
    }

    return err;
}

static int save_records(void) {
    // A read may have failed since the last mount, and then nothing can be written
    int err = zmk_settings_flash_guard_has_failed() ? recheck_live_commit() : 0;
    if (err < 0) {
        refuse_saves();
        return err;
    }

    err = intent_left ? sweep_leftovers() : 0;
    if (err < 0) {
        if (recheck_live_commit() < 0) {
            refuse_saves();
        }

        return err;
    }

    err = prepare_next_commit();
    if (err == 0) {
        err = check_space();
    }

    if (err < 0) {
        return err;
    }

    int write_err = write_next_commit();

    // Storage decides which commit is live, whatever the writes reported
    err = mount();
    if (err == 0) {
        err = check_stored_commit(&next_commit);
    }

    bool is_saved = err == 0;
    if (err == -ECANCELED) {
        err = check_stored_commit(&live_commit);
    }

    if (err < 0) {
        // Either commit may be the one the next boot finds, so keep the copies of both
        refuse_saves();
        return err;
    }

    if (is_saved) {
        delete_copies_only_in(&live_commit, &next_commit);
        live_commit = next_commit;
    } else {
        delete_copies_only_in(&next_commit, &live_commit);
    }

    // The clean-up can move records too, so look again before the result is final
    err = recheck_live_commit();
    if (err < 0) {
        refuse_saves();
        return err;
    }

    if (!is_saved) {
        return write_err < 0 ? write_err : -EIO;
    }

    save_interrupted = false;

    return zmk_settings_apply(mark_saved_cb, NULL);
}

int zmk_settings_store_save(void) {
    // Writing a record uses the staging area
    restore_active = false;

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

// Backup and restore

int zmk_settings_store_backup_read(uint32_t feature_id, uint32_t slot, const uint8_t **record) {
    restore_active = false;

    const struct zmk_settings_feature *feature = find_feature(feature_id);
    if (!feature) {
        return -ENOENT;
    }

    if (slot >= feature->slot_count) {
        return -EINVAL;
    }

    *record = feature->staged;
    refresh_feature(feature);

    return feature->slot_in_use(slot) ? encode_record(feature, slot) : 0;
}

// A record that cannot be read would be lost, since a restore replaces every slot
static bool is_restore_possible(void) {
    return state == ZMK_SETTINGS_STORE_READY && unreadable_records == 0;
}

enum zmk_settings_restore_status zmk_settings_store_restore_begin(void) {
    clear_staged();

    if (!is_restore_possible()) {
        return ZMK_SETTINGS_RESTORE_STORAGE;
    }

    restore_active = true;

    return ZMK_SETTINGS_RESTORE_OK;
}

static enum zmk_settings_restore_status
stage_part(uint32_t feature_id, uint32_t slot, uint32_t offset, const uint8_t *data, size_t len) {
    const struct zmk_settings_feature *feature = find_feature(feature_id);
    if (!feature) {
        return ZMK_SETTINGS_RESTORE_INVALID_FEATURE;
    }

    if (slot >= feature->slot_count) {
        return ZMK_SETTINGS_RESTORE_INVALID_SLOT;
    }

    if (len == 0 || offset != feature->staged_len[slot] ||
        len > feature->max_record_size - offset) {
        return ZMK_SETTINGS_RESTORE_INVALID_OFFSET;
    }

    memcpy(&feature->staged[slot * feature->max_record_size + offset], data, len);
    feature->staged_len[slot] += len;

    return ZMK_SETTINGS_RESTORE_OK;
}

enum zmk_settings_restore_status zmk_settings_store_restore_write(uint32_t feature_id,
                                                                  uint32_t slot, uint32_t offset,
                                                                  const uint8_t *data, size_t len) {
    if (!restore_active) {
        return ZMK_SETTINGS_RESTORE_NO_SESSION;
    }

    enum zmk_settings_restore_status status = stage_part(feature_id, slot, offset, data, len);
    restore_active = status == ZMK_SETTINGS_RESTORE_OK;

    return status;
}

/**
 * @brief Check every received record, and leave the lengths as a load needs them.
 */
static struct zmk_settings_restore_result check_received_records(void) {
    FOREACH_FEATURE(feature) {
        for (int slot = 0; slot < feature->slot_count; slot++) {
            const uint8_t *buf = &feature->staged[slot * feature->max_record_size];
            uint16_t *len = &feature->staged_len[slot];

            if (*len == 0) {
                continue;
            }

            if (!is_record_readable(feature, slot, buf, *len)) {
                return (struct zmk_settings_restore_result){
                    .status = ZMK_SETTINGS_RESTORE_INVALID_RECORD,
                    .feature = feature->id,
                    .slot = slot,
                };
            }

            *len -= CRC_SIZE;
        }
    }

    return (struct zmk_settings_restore_result){.status = ZMK_SETTINGS_RESTORE_OK};
}

/**
 * @brief Whether an order is valid and names only layers that this firmware has. A save keeps the
 *        layers of a larger firmware on its own.
 */
static bool is_order_restorable(const uint8_t *order, size_t len) {
    if (len != ZMK_KEYMAP_STORED_ORDER_LEN || !zmk_keymap_is_stored_order_valid(order)) {
        return false;
    }

    for (int i = 0; i < len; i++) {
        if (order[i] != ZMK_KEYMAP_LAYER_ID_INVAL && order[i] >= ZMK_KEYMAP_LAYERS_LEN) {
            return false;
        }
    }

    return true;
}

static bool is_behavior_staged(uint16_t behavior_id, uint32_t layers) {
    FOREACH_FEATURE(feature) {
        for (int slot = 0; feature->uses_behavior && slot < feature->slot_count; slot++) {
            const uint8_t *buf = &feature->staged[slot * feature->max_record_size];
            size_t len = feature->staged_len[slot];

            if (len > 0 && feature->uses_behavior(slot, buf, len, behavior_id, layers)) {
                return true;
            }
        }
    }

    return false;
}

/**
 * @brief Save the restored settings, which are live already. Return to the saved ones if that
 *        fails.
 */
static enum zmk_settings_restore_status save_restored(void) {
    all_changed = true;

    int err = save_records();
    if (err == 0) {
        return ZMK_SETTINGS_RESTORE_OK;
    }

    LOG_ERR("Failed to save the restored settings (%d)", err);

    // Either commit can be the stored one, and a discard would load the defaults
    if (state != ZMK_SETTINGS_STORE_READY) {
        return ZMK_SETTINGS_RESTORE_SAVE_UNKNOWN;
    }

    int discard_err = stage_records();
    if (discard_err == 0) {
        discard_err = apply_staged_with_retry();
    }

    if (discard_err < 0) {
        LOG_ERR("Failed to return to the saved settings (%d)", discard_err);
        return ZMK_SETTINGS_RESTORE_NOT_SAVED;
    }

    return err == -ENOSPC ? ZMK_SETTINGS_RESTORE_NO_SPACE : ZMK_SETTINGS_RESTORE_SAVE_FAILED;
}

struct zmk_settings_restore_result zmk_settings_store_restore_commit(const uint8_t *order,
                                                                     size_t order_len,
                                                                     int32_t required_behavior_id) {
    struct zmk_settings_restore_result result = {.status = ZMK_SETTINGS_RESTORE_OK};

    if (!restore_active) {
        result.status = ZMK_SETTINGS_RESTORE_NO_SESSION;
        return result;
    }

    restore_active = false;

    if (!is_restore_possible()) {
        result.status = ZMK_SETTINGS_RESTORE_STORAGE;
        return result;
    }

    result = check_received_records();
    if (result.status != ZMK_SETTINGS_RESTORE_OK) {
        return result;
    }

    if (!is_order_restorable(order, order_len)) {
        result.status = ZMK_SETTINGS_RESTORE_INVALID_ORDER;
        return result;
    }

    if (required_behavior_id >= 0 &&
        !is_behavior_staged(required_behavior_id, zmk_keymap_get_reachable_layers(order))) {
        result.status = ZMK_SETTINGS_RESTORE_NO_UNLOCK_KEY;
        return result;
    }

    // Stop at an error, since it comes before the first change
    int err = apply_staged_order_with_retry(order);
    if (err < 0) {
        LOG_ERR("Failed to apply the restored settings (%d)", err);
        result.status = ZMK_SETTINGS_RESTORE_BUSY;
        return result;
    }

    // Leave out the physical layout, since it lives outside the commit
    result.status = save_restored();

    return result;
}

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

void zmk_settings_store_test_reload(void) { load_at_boot(); }

struct nvs_fs *zmk_settings_store_test_get_fs(void) { return &fs; }

#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
