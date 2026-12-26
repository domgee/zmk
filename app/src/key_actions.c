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
#include <zephyr/sys/util.h>

#include <zmk/behavior.h>
#include <zmk/combo_pending.h>
#include <zmk/key_actions.h>
#include <zmk/settings_store.h>

#define SLOT_COUNT CONFIG_ZMK_KEY_ACTIONS_SLOTS
#define KEY_ACTIONS_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zmk_behavior_key_actions)

static struct zmk_key_actions slots[SLOT_COUNT];
static bool is_defined[SLOT_COUNT];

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

int zmk_key_actions_get(uint16_t slot, struct zmk_key_actions *actions) {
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

int zmk_key_actions_set(uint16_t slot, const struct zmk_key_actions *actions) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (slot >= SLOT_COUNT) {
        return -EINVAL;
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

    return 0;
}
