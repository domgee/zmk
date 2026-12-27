/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/__assert.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>

/**
 * @brief Whether the settings partition can be used. Saving works only when it is ready. The values
 *        match StorageState in the Studio messages.
 */
enum zmk_settings_store_state {
    ZMK_SETTINGS_STORE_READY = 0,
    ZMK_SETTINGS_STORE_MOUNT_FAILED = 1,
    ZMK_SETTINGS_STORE_NEWER_FORMAT = 2,
    ZMK_SETTINGS_STORE_CORRUPT = 3,
    ZMK_SETTINGS_STORE_MARKER_UNREADABLE = 4,
};

/**
 * @brief Feature ids in storage. Never change or reuse a number.
 */
enum zmk_settings_feature_id {
    ZMK_SETTINGS_FEATURE_KEYMAP = 1,
    ZMK_SETTINGS_FEATURE_COMBOS = 2,
    ZMK_SETTINGS_FEATURE_KEY_ACTIONS = 3,
    ZMK_SETTINGS_FEATURE_HOLD_TAP_GLOBAL = 4,
    ZMK_SETTINGS_FEATURE_HOLD_TAP_POSITIONS = 5,
    ZMK_SETTINGS_FEATURE_LED_COLORS = 6,
    ZMK_SETTINGS_FEATURE_LED_PALETTE = 7,
    ZMK_SETTINGS_FEATURE_LED_OPTIONS = 8,
    // 9 is kept for LED effects
};

// Every stored record starts with the format version of its feature and ends with a CRC32
#define ZMK_SETTINGS_RECORD_CRC_SIZE 4

/**
 * @brief A feature with a fixed number of slots, each stored as one record.
 *
 * The key thread owns the live settings. The callbacks that change them run there, the others run
 * on the thread that holds the store lock.
 */
struct zmk_settings_feature {
    uint8_t id;
    uint8_t format_version;
    uint16_t slot_count;
    // Size of the largest record, with its CRC
    uint16_t max_record_size;

    // Verified records of a load, one area of max_record_size per slot
    uint8_t *staged;
    // Length without the CRC, 0 for a slot that gets its default
    uint16_t *staged_len;

    /** Optional. Prepare for a pass that asks the slots for their state, once for all of them. */
    void (*refresh)(void);
    /** Whether the slot differs from storage. */
    bool (*slot_dirty)(uint16_t slot);
    /** Whether the slot needs a record. A dirty slot that is not in use loses its record. */
    bool (*slot_in_use)(uint16_t slot);
    /** Write the record without its CRC, starting with the format version. Get its length. */
    size_t (*encode)(uint16_t slot, uint8_t *buf);
    /** Check the lengths and values of a record with a correct CRC and version. */
    bool (*verify)(uint16_t slot, const uint8_t *buf, size_t len);

    /** Key thread. Replace the live slot with a verified record. */
    void (*load)(uint16_t slot, const uint8_t *buf, size_t len);
    /** Key thread. Replace the live slot with the default from the firmware. */
    void (*apply_default)(uint16_t slot);
    /** Key thread. Mark every slot as saved. */
    void (*mark_clean)(void);
    /** Key thread, optional. Prepare for a change of all slots. An error stops the load. */
    int (*before_apply)(void);
    /** Key thread, optional. Finish a change of all slots. */
    void (*after_apply)(void);

    /**
     * Optional. Whether a verified record lets a key press reach a behavior. The layers are a mask
     * of the layer ids that a press can reach.
     */
    bool (*uses_behavior)(uint16_t slot, const uint8_t *buf, size_t len, uint16_t behavior_id,
                          uint32_t layers);
};

/**
 * @brief Result of a step of a restore. The values match RestoreStatus in the Studio messages.
 */
enum zmk_settings_restore_status {
    ZMK_SETTINGS_RESTORE_OK = 0,

    // Nothing changed
    ZMK_SETTINGS_RESTORE_NO_SESSION = 1,
    ZMK_SETTINGS_RESTORE_STORAGE = 2,
    ZMK_SETTINGS_RESTORE_INVALID_FEATURE = 3,
    ZMK_SETTINGS_RESTORE_INVALID_SLOT = 4,
    ZMK_SETTINGS_RESTORE_INVALID_OFFSET = 5,
    ZMK_SETTINGS_RESTORE_INVALID_RECORD = 6,
    ZMK_SETTINGS_RESTORE_INVALID_ORDER = 7,
    ZMK_SETTINGS_RESTORE_NO_UNLOCK_KEY = 8,
    ZMK_SETTINGS_RESTORE_BUSY = 9,

    // The settings saved before the restore are live again, and unsaved changes are gone
    ZMK_SETTINGS_RESTORE_SAVE_FAILED = 10,
    ZMK_SETTINGS_RESTORE_NO_SPACE = 11,

    // The restored settings are live, but storage holds the ones saved before
    ZMK_SETTINGS_RESTORE_NOT_SAVED = 12,
    // The restored settings are live, and it is not known which ones storage holds
    ZMK_SETTINGS_RESTORE_SAVE_UNKNOWN = 13,
};

struct zmk_settings_restore_result {
    enum zmk_settings_restore_status status;
    // The record that is not valid
    uint8_t feature;
    uint16_t slot;
};

#define ZMK_SETTINGS_FEATURE(name, _id, _format_version, _slot_count, _max_record_size, ...)       \
    static uint8_t name##_staged[(_slot_count) * (_max_record_size)];                              \
    static uint16_t name##_staged_len[_slot_count];                                                \
    static const STRUCT_SECTION_ITERABLE(zmk_settings_feature,                                     \
                                         name) = {.id = _id,                                       \
                                                  .format_version = _format_version,               \
                                                  .slot_count = _slot_count,                       \
                                                  .max_record_size = _max_record_size,             \
                                                  .staged = name##_staged,                         \
                                                  .staged_len = name##_staged_len,                 \
                                                  __VA_ARGS__}

#if IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

/**
 * @brief Open the settings partition and load the saved settings. Call it once from the main
 *        thread, after settings_load.
 */
void zmk_settings_store_boot(void);

/**
 * @brief Take the store before changing, saving or loading settings from another thread than the
 *        key thread. The key thread never takes it. The first call waits until the boot load is
 *        done.
 */
void zmk_settings_store_lock(void);
void zmk_settings_store_unlock(void);

/**
 * @brief Save every change of every feature, all or nothing. Needs the store lock.
 *
 * @retval 0 if everything is saved.
 * @retval -ENOTSUP if the storage is not ready.
 * @retval -ENOSPC if there is not enough room. Nothing changed in storage.
 * @retval <0 on any other failure.
 */
int zmk_settings_store_save(void);

/**
 * @brief Return to the saved settings. Needs the store lock.
 *
 * @retval <0 on failure. The live settings did not change then.
 */
int zmk_settings_store_discard(void);

/**
 * @brief Delete the saved settings, return to the defaults and repair the storage. Needs the store
 *        lock.
 */
int zmk_settings_store_reset(void);

/**
 * @brief Encode a slot as a save would write it now, with its CRC. Needs the store lock.
 *
 * This uses the staging area, so it ends a restore that is not committed.
 *
 * @param record The record, valid until the store lock is released.
 * @return The length, or 0 for a slot that needs no record.
 * @retval -ENOENT if there is no such feature.
 * @retval -EINVAL if the feature has no such slot.
 */
int zmk_settings_store_backup_read(uint32_t feature_id, uint32_t slot, const uint8_t **record);

/**
 * @brief Start to collect the records of a backup, and forget those of an earlier start. Needs the
 *        store lock.
 *
 * Nothing changes before the commit. A save, a discard, a reset or a read for a backup ends the
 * restore, and so does any error of a write.
 */
enum zmk_settings_restore_status zmk_settings_store_restore_begin(void);

/**
 * @brief Add bytes to the record of a slot. Needs the store lock.
 *
 * @param offset Number of bytes the slot has so far.
 */
enum zmk_settings_restore_status zmk_settings_store_restore_write(uint32_t feature_id,
                                                                  uint32_t slot, uint32_t offset,
                                                                  const uint8_t *data, size_t len);

/**
 * @brief Replace all live settings with the collected records and save them. A slot without a
 *        record gets its default. Needs the store lock.
 *
 * @param order Layer order with its unused entries.
 * @param required_behavior_id Behavior that a key press must be able to reach, or -1.
 */
struct zmk_settings_restore_result zmk_settings_store_restore_commit(const uint8_t *order,
                                                                     size_t order_len,
                                                                     int32_t required_behavior_id);

/**
 * @brief Whether a live setting differs from storage.
 */
bool zmk_settings_store_unsaved(void);

/**
 * @brief Tell the Studio client when the unsaved state is another than last time.
 */
void zmk_settings_store_notify_unsaved(void);

enum zmk_settings_store_state zmk_settings_store_state(void);

/**
 * @brief Whether the last save before this boot was cut off.
 */
bool zmk_settings_store_save_interrupted(void);

/**
 * @brief Number of saved records that the last load could not use. They stay in storage.
 */
uint32_t zmk_settings_store_unreadable_records(void);

/**
 * @brief Whether storage holds a record of the slot, readable or not. Needs the store lock, or runs
 *        on the key thread inside zmk_settings_apply.
 */
bool zmk_settings_store_has_record(uint8_t feature_id, uint16_t slot);

/**
 * @brief Time the last load took on the key thread, in microseconds.
 */
uint32_t zmk_settings_store_last_apply_us(void);

/**
 * @brief Run a change of live settings on the key thread and wait for it, so it never lands inside
 *        a key event. The caller holds the store lock or is the key thread.
 *
 * @return The result of the function.
 */
int zmk_settings_apply(int (*fn)(void *arg), void *arg);

bool zmk_settings_is_key_thread(void);

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
/** Fail a host test that changes live settings on another thread than the key thread. */
#define ZMK_SETTINGS_ASSERT_KEY_THREAD()                                                           \
    __ASSERT(zmk_settings_is_key_thread(), "Settings change on another thread than the key "       \
                                           "thread")
#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

#else

static inline void zmk_settings_store_lock(void) {}
static inline void zmk_settings_store_unlock(void) {}
static inline int zmk_settings_apply(int (*fn)(void *arg), void *arg) { return fn(arg); }

#endif // IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

#ifndef ZMK_SETTINGS_ASSERT_KEY_THREAD
#define ZMK_SETTINGS_ASSERT_KEY_THREAD()
#endif
