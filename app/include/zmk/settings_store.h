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
