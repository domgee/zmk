/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <zmk/behavior.h>
#include <zmk/combo_pending.h>
#include <zmk/combo_runtime.h>
#include <zmk/key_actions.h>
#include <zmk/keymap.h>
#include <zmk/settings_store.h>

#define SLOT_COUNT CONFIG_ZMK_KEY_ACTIONS_SLOTS
#define KEY_ACTIONS_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zmk_behavior_key_actions)

static struct zmk_key_actions slots[SLOT_COUNT];
static bool is_defined[SLOT_COUNT];
// Whether the actions were edited since the last load or save
static bool is_changed[SLOT_COUNT];
// Whether the last load could not read the record of the slot, one bit each
static uint32_t unreadable_slots[DIV_ROUND_UP(SLOT_COUNT, 32)];
// Whether a key or a combo names the slot, as of the last refresh. Only for the thread that holds
// the store lock.
static bool is_referenced[SLOT_COUNT];

// The actions of the last load that this firmware lacks, so the app can undo a change of them
static struct {
    uint32_t param1;
    uint32_t param2;
    uint16_t id;
    bool valid;
} remembered[SLOT_COUNT][ZMK_KEY_ACTIONS_MAX];

#define BEHAVIOR_NAME(n) DEVICE_DT_NAME(n),

// A slot in a slot, or another behavior that holds back keys, would decide twice
static const char *const refused_behaviors[] = {
    DT_FOREACH_STATUS_OKAY(zmk_behavior_hold_tap, BEHAVIOR_NAME)
        DT_FOREACH_STATUS_OKAY(zmk_behavior_tap_dance, BEHAVIOR_NAME)
            DEVICE_DT_NAME(KEY_ACTIONS_NODE)};

bool zmk_key_actions_is_refused(const char *behavior_dev) {
    for (size_t i = 0; i < ARRAY_SIZE(refused_behaviors); i++) {
        if (strcmp(behavior_dev, refused_behaviors[i]) == 0) {
            return true;
        }
    }

    return false;
}

bool zmk_key_actions_foreach_refused(bool (*fn)(zmk_behavior_local_id_t id, void *arg), void *arg) {
    for (size_t i = 0; i < ARRAY_SIZE(refused_behaviors); i++) {
        zmk_behavior_local_id_t id = zmk_behavior_get_local_id(refused_behaviors[i]);

        if (id != UINT16_MAX && !fn(id, arg)) {
            return false;
        }
    }

    return true;
}

bool zmk_key_actions_is_remembered(uint16_t slot, uint8_t action, uint16_t id, uint32_t param1,
                                   uint32_t param2) {
    return slot < SLOT_COUNT && action < ZMK_KEY_ACTIONS_MAX && remembered[slot][action].valid &&
           remembered[slot][action].id == id && remembered[slot][action].param1 == param1 &&
           remembered[slot][action].param2 == param2;
}

int zmk_key_actions_get(uint32_t slot, struct zmk_key_actions *actions) {
    if (slot >= SLOT_COUNT) {
        return -EINVAL;
    }

    if (!is_defined[slot]) {
        return -ENOENT;
    }

    *actions = slots[slot];

    return 0;
}

static bool is_action_allowed(uint16_t slot, uint8_t index,
                              const struct zmk_behavior_binding *action) {
    if (!action->behavior_dev) {
        return zmk_key_actions_is_remembered(slot, index, action->local_id, action->param1,
                                             action->param2);
    }

    return zmk_behavior_get_binding(action->behavior_dev) &&
           !zmk_key_actions_is_refused(action->behavior_dev);
}

static bool is_same_action(const struct zmk_behavior_binding *a,
                           const struct zmk_behavior_binding *b) {
    if (!a->behavior_dev || !b->behavior_dev) {
        return !a->behavior_dev && !b->behavior_dev && a->local_id == b->local_id &&
               a->param1 == b->param1 && a->param2 == b->param2;
    }

    return strcmp(a->behavior_dev, b->behavior_dev) == 0 && a->param1 == b->param1 &&
           a->param2 == b->param2;
}

// Look for the record too, since a reset drops the records before the next load
static bool has_unreadable_record(uint16_t slot) {
    return (unreadable_slots[slot / 32] & BIT(slot % 32)) &&
           zmk_settings_store_has_record(ZMK_SETTINGS_FEATURE_KEY_ACTIONS, slot);
}

int zmk_key_actions_set(uint16_t slot, const struct zmk_key_actions *actions) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (slot >= SLOT_COUNT) {
        return -EINVAL;
    }

    if (has_unreadable_record(slot)) {
        return -EACCES;
    }

    bool is_same = is_defined[slot];
    for (int i = 0; i < ZMK_KEY_ACTIONS_MAX; i++) {
        if (!is_action_allowed(slot, i, &actions->actions[i])) {
            return -ENOTSUP;
        }

        is_same = is_same && is_same_action(&slots[slot].actions[i], &actions->actions[i]);
    }

    if (is_same) {
        return 0;
    }

    // Settle the pending keys with the actions they were pressed for
    int err = zmk_combo_drain_pending();
    if (err < 0) {
        return err;
    }

    slots[slot] = *actions;
    is_defined[slot] = true;
    is_changed[slot] = true;

    return 0;
}

int zmk_key_actions_clear(uint16_t slot) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (slot >= SLOT_COUNT) {
        return -EINVAL;
    }

    if (!is_defined[slot]) {
        return 0;
    }

    int err = zmk_combo_drain_pending();
    if (err < 0) {
        return err;
    }

    is_defined[slot] = false;
    is_changed[slot] = true;

    return 0;
}

// Stored slot, all integers are little-endian. The actions follow the fixed part, one for each bit
// of the mask from the lowest one on.
#define STORED_VERSION 1
#define STORED_ACTION_MASK 1
#define STORED_FLAGS 2
#define STORED_RESERVED 3
#define STORED_ACTIONS 4

#define STORED_ACTION_SIZE 10
#define STORED_ACTION_PARAM1 2
#define STORED_ACTION_PARAM2 6

#define STORED_ALL_ACTIONS BIT_MASK(ZMK_KEY_ACTIONS_MAX)
#define STORED_SIZE (STORED_ACTIONS + STORED_ACTION_SIZE * ZMK_KEY_ACTIONS_MAX)

static void note_reference(const struct zmk_behavior_binding *binding) {
    static const char *const name = DEVICE_DT_NAME(KEY_ACTIONS_NODE);

    if (binding->param1 >= SLOT_COUNT || !binding->behavior_dev) {
        return;
    }

    // Compare the text only for a binding of the keymap file, which has no id. The others point to
    // the name of the device.
    if (binding->behavior_dev == DEVICE_DT_GET(KEY_ACTIONS_NODE)->name ||
        (binding->local_id == 0 && strcmp(binding->behavior_dev, name) == 0)) {
        is_referenced[binding->param1] = true;
    }
}

static void find_references(void) {
    memset(is_referenced, 0, sizeof(is_referenced));
    zmk_keymap_foreach_binding(note_reference);

    // Count a combo that is off too, since it comes back with its output
    for (int slot = 0; slot < CONFIG_ZMK_COMBO_RUNTIME_SLOTS; slot++) {
        struct zmk_combo_config combo;
        if (zmk_combo_get(slot, &combo) == 0) {
            const struct zmk_behavior_binding output = {.behavior_dev = combo.behavior_dev,
                                                        .param1 = combo.param1};
            note_reference(&output);
        }
    }
}

// A slot that nothing refers to loses its record at the next save, but keeps its actions until the
// next load for an undo. Drop nothing while a record is not readable, since it may refer to the
// slot.
static bool is_slot_in_use(uint16_t slot) {
    return is_defined[slot] &&
           (is_referenced[slot] ||
            (zmk_settings_store_unreadable_records() > 0 &&
             zmk_settings_store_has_record(ZMK_SETTINGS_FEATURE_KEY_ACTIONS, slot)));
}

static bool is_slot_dirty(uint16_t slot) {
    return is_changed[slot] ||
           (is_defined[slot] &&
            is_slot_in_use(slot) !=
                zmk_settings_store_has_record(ZMK_SETTINGS_FEATURE_KEY_ACTIONS, slot));
}

static size_t encode_slot(uint16_t slot, uint8_t *buf) {
    memset(buf, 0, STORED_ACTIONS);
    buf[0] = STORED_VERSION;
    buf[STORED_ACTION_MASK] = STORED_ALL_ACTIONS;

    for (int i = 0; i < ZMK_KEY_ACTIONS_MAX; i++) {
        const struct zmk_behavior_binding *action = &slots[slot].actions[i];
        uint8_t *out = &buf[STORED_ACTIONS + i * STORED_ACTION_SIZE];

        // Keep the id of a behavior that this firmware lacks
        sys_put_le16(action->behavior_dev ? zmk_behavior_get_local_id(action->behavior_dev)
                                          : action->local_id,
                     out);
        sys_put_le32(action->param1, &out[STORED_ACTION_PARAM1]);
        sys_put_le32(action->param2, &out[STORED_ACTION_PARAM2]);
    }

    return STORED_SIZE;
}

static struct zmk_behavior_binding decode_action(const uint8_t *buf, int index) {
    const uint8_t *in = &buf[STORED_ACTIONS + index * STORED_ACTION_SIZE];
    uint16_t id = sys_get_le16(in);

    return (struct zmk_behavior_binding){
        .local_id = id,
        .behavior_dev = zmk_behavior_find_behavior_name_from_local_id(id),
        .param1 = sys_get_le32(&in[STORED_ACTION_PARAM1]),
        .param2 = sys_get_le32(&in[STORED_ACTION_PARAM2]),
    };
}

static bool verify_slot(uint16_t slot, const uint8_t *buf, size_t len) {
    if (len != STORED_SIZE || buf[STORED_ACTION_MASK] != STORED_ALL_ACTIONS ||
        buf[STORED_FLAGS] != 0 || buf[STORED_RESERVED] != 0) {
        return false;
    }

    for (int i = 0; i < ZMK_KEY_ACTIONS_MAX; i++) {
        struct zmk_behavior_binding action = decode_action(buf, i);
        if (action.behavior_dev && zmk_key_actions_is_refused(action.behavior_dev)) {
            return false;
        }
    }

    return true;
}

static void load_slot(uint16_t slot, const uint8_t *buf, size_t len) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    for (int i = 0; i < ZMK_KEY_ACTIONS_MAX; i++) {
        struct zmk_behavior_binding action = decode_action(buf, i);

        slots[slot].actions[i] = action;
        remembered[slot][i].id = action.local_id;
        remembered[slot][i].param1 = action.param1;
        remembered[slot][i].param2 = action.param2;
        remembered[slot][i].valid = !action.behavior_dev;
    }

    is_defined[slot] = true;
    WRITE_BIT(unreadable_slots[slot / 32], slot % 32, 0);
}

static void empty_slot(uint16_t slot) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    is_defined[slot] = false;
    // A restore leaves out readable records too, but it needs a load that could read every record
    WRITE_BIT(unreadable_slots[slot / 32], slot % 32,
              zmk_settings_store_unreadable_records() > 0 &&
                  zmk_settings_store_has_record(ZMK_SETTINGS_FEATURE_KEY_ACTIONS, slot));

    for (int i = 0; i < ZMK_KEY_ACTIONS_MAX; i++) {
        remembered[slot][i].valid = false;
    }
}

static void mark_slots_clean(void) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    memset(is_changed, 0, sizeof(is_changed));
}

// Leave out uses_behavior, so an unlock key in a slot does not count as reachable in a restore
ZMK_SETTINGS_FEATURE(key_actions_feature, ZMK_SETTINGS_FEATURE_KEY_ACTIONS, STORED_VERSION,
                     SLOT_COUNT, STORED_SIZE + ZMK_SETTINGS_RECORD_CRC_SIZE,
                     .refresh = find_references, .slot_dirty = is_slot_dirty,
                     .slot_in_use = is_slot_in_use, .encode = encode_slot, .verify = verify_slot,
                     .load = load_slot, .apply_default = empty_slot,
                     .mark_clean = mark_slots_clean);
