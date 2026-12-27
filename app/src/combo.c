/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_combos

#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/util.h>
#include <zephyr/kernel.h>

#include <drivers/behavior.h>

#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/hid.h>
#include <zmk/matrix.h>
#include <zmk/keymap.h>
#include <zmk/virtual_key_position.h>

#include <zmk/combo_pending.h>
#include <zmk/settings_store.h>

#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
#include <zephyr/sys/byteorder.h>

#include <zmk/combo_runtime.h>
#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) || IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

#if CONFIG_ZMK_COMBO_MAX_KEYS_PER_COMBO > 0

#warning                                                                                           \
    "CONFIG_ZMK_COMBO_MAX_KEYS_PER_COMBO is deprecated, and is auto-calculated from the devicetree now."

#endif

#if CONFIG_ZMK_COMBO_MAX_COMBOS_PER_KEY > 0

#warning "CONFIG_ZMK_COMBO_MAX_COMBOS_PER_KEY is deprecated, and is auto-calculated."

#endif

#define COMBOS_KEYS_BYTE_ARRAY(node_id)                                                            \
    uint8_t _CONCAT(combo_prop_, node_id)[DT_PROP_LEN(node_id, key_positions)];

// The combo slots also exist in a keymap without a combos node
#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
#define COMBO_FOREACH_CHILD(fn) DT_INST_FOREACH_CHILD(0, fn)
#define COMBO_FOREACH_CHILD_VARGS(fn, ...) DT_INST_FOREACH_CHILD_VARGS(0, fn, __VA_ARGS__)
#else
#define COMBO_FOREACH_CHILD(fn)
#define COMBO_FOREACH_CHILD_VARGS(fn, ...)
#endif

#define DT_MAX_COMBO_KEYS sizeof(union {COMBO_FOREACH_CHILD(COMBOS_KEYS_BYTE_ARRAY)})

#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

#define MAX_COMBO_KEYS CONFIG_ZMK_COMBO_RUNTIME_MAX_KEYS

BUILD_ASSERT(DT_MAX_COMBO_KEYS <= MAX_COMBO_KEYS,
             "A combo of the keymap file has more keys than CONFIG_ZMK_COMBO_RUNTIME_MAX_KEYS");

#else

#define MAX_COMBO_KEYS DT_MAX_COMBO_KEYS

#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

struct combo_cfg {
    int32_t key_positions[MAX_COMBO_KEYS];
    int16_t key_position_len;
    int16_t require_prior_idle_ms;
    int32_t timeout_ms;
    uint32_t layer_mask;
    struct zmk_behavior_binding behavior;
    // if slow release is set, the combo releases when the last key is released.
    // otherwise, the combo releases when the first key is released.
    bool slow_release;
};

struct active_combo {
    uint16_t combo_idx;
    // Copies of the settings that pressed the combo, so its release matches the press after the
    // combo itself changed
    struct zmk_behavior_binding behavior;
    bool slow_release;
    uint8_t key_count;
    // key_positions_pressed is filled with key_positions when the combo is pressed.
    // The keys are removed from this array when they are released.
    // Once this array is empty, the behavior is released.
    uint16_t key_positions_pressed_count;
    struct zmk_position_state_changed_event key_positions_pressed[MAX_COMBO_KEYS];
};

#define PROP_BIT_AT_IDX(n, prop, idx) BIT(DT_PROP_BY_IDX(n, prop, idx))

#define NODE_PROP_BITMASK(n, prop)                                                                 \
    COND_CODE_1(DT_NODE_HAS_PROP(n, prop),                                                         \
                (DT_FOREACH_PROP_ELEM_SEP(n, prop, PROP_BIT_AT_IDX, (|))), (0))

// One bit per layer id. A combo without layers is on every layer.
#define COMBO_ALL_LAYERS ((uint32_t)(BIT64(ZMK_KEYMAP_LAYERS_LEN) - 1))

#define COMBO_LAYER_MASK(n)                                                                        \
    COND_CODE_1(DT_NODE_HAS_PROP(n, layers), (NODE_PROP_BITMASK(n, layers) & COMBO_ALL_LAYERS),    \
                (COMBO_ALL_LAYERS))

#define GET_KEY_POSITION_MASK_PORTION(idx, n) ((NODE_PROP_BITMASK(n, key_positions) >> idx) & 0xFF)

#define COMBO_INST(n, positions)                                                                   \
    COND_CODE_1(IS_EQ(DT_PROP_LEN(n, key_positions), positions),                                   \
                (                                                                                  \
                    {                                                                              \
                        .timeout_ms = DT_PROP(n, timeout_ms),                                      \
                        .require_prior_idle_ms = DT_PROP(n, require_prior_idle_ms),                \
                        .key_positions = DT_PROP(n, key_positions),                                \
                        .key_position_len = DT_PROP_LEN(n, key_positions),                         \
                        .behavior = ZMK_KEYMAP_EXTRACT_BINDING(0, n),                              \
                        .slow_release = DT_PROP(n, slow_release),                                  \
                        .layer_mask = COMBO_LAYER_MASK(n),                                         \
                    }, ),                                                                          \
                ())

#define COMBO_CONFIGS_WITH_MATCHING_POSITIONS_LEN(positions, _ignore)                              \
    COMBO_FOREACH_CHILD_VARGS(COMBO_INST, positions)

// We do some magic here to generate the `combos` array by "key position length", looping
// by key position length and on each iteration, only include entries where the `key-positions`
// length matches.
// Doing so allows our bitmasks to be "shorted key positions list first" when searching for matches.
// `20` is chosen as a reasonable limit, since the theoretical maximum number of keys you might
// reasonably press simultaneously with 10 fingers is 20 keys, two keys per finger.
#define COMBO_INITIALIZER                                                                          \
    { LISTIFY(20, COMBO_CONFIGS_WITH_MATCHING_POSITIONS_LEN, (), 0) }

#define COMBO_ONE(n) +1

#define COMBO_CHILDREN_COUNT (0 COMBO_FOREACH_CHILD(COMBO_ONE))

#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

#define COMBO_COUNT CONFIG_ZMK_COMBO_RUNTIME_SLOTS

BUILD_ASSERT(COMBO_CHILDREN_COUNT <= COMBO_COUNT,
             "The keymap file has more combos than CONFIG_ZMK_COMBO_RUNTIME_SLOTS");
BUILD_ASSERT(COMBO_COUNT <= 32, "The slot bitmaps have 32 bits");

#if IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

// Hold the combos of the keymap file to the ranges of a write, so the app can write back whatever
// it reads and a save can load again. Without the idle requirement the keymap file has -1.
#define COMBO_ASSERT_KEY(n, prop, idx)                                                             \
    BUILD_ASSERT(DT_PROP_BY_IDX(n, prop, idx) < ZMK_KEYMAP_LEN,                                    \
                 "A combo of the keymap file has a key that is not on the keyboard");

#define COMBO_ASSERT_RANGES(n)                                                                     \
    BUILD_ASSERT(DT_PROP_LEN(n, key_positions) >= 2,                                               \
                 "A combo of the keymap file has fewer than 2 keys");                              \
    BUILD_ASSERT(                                                                                  \
        IN_RANGE(DT_PROP(n, timeout_ms), ZMK_COMBO_WINDOW_MIN_MS, ZMK_COMBO_WINDOW_MAX_MS),        \
        "A combo of the keymap file has a timeout-ms outside 1 to 500");                           \
    BUILD_ASSERT(DT_PROP(n, require_prior_idle_ms) <= ZMK_COMBO_IDLE_MAX_MS,                       \
                 "A combo of the keymap file has a require-prior-idle-ms above 1000");             \
    DT_FOREACH_PROP_ELEM(n, key_positions, COMBO_ASSERT_KEY)

COMBO_FOREACH_CHILD(COMBO_ASSERT_RANGES)

#endif // IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

// The combos of the keymap file are the defaults of the first slots
static const struct combo_cfg stock_combos[] = COMBO_INITIALIZER;

static struct combo_cfg combos[COMBO_COUNT];

static uint32_t used_slots;
static uint32_t enabled_slots;
// Slots that differ from storage
static uint32_t changed_slots;

// The last output of each slot that this firmware lacks, kept until the next load, so the app can
// undo a change of such a combo
static struct {
    uint16_t id;
    uint32_t param1;
    uint32_t param2;
    bool valid;
} remembered_outputs[COMBO_COUNT];

#else

#define COMBO_COUNT COMBO_CHILDREN_COUNT

static const struct combo_cfg combos[] = COMBO_INITIALIZER;

#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

// We need at least 4 bytes to avoid alignment issues
#define BYTES_FOR_COMBOS_MASK DIV_ROUND_UP(COMBO_COUNT, 32)

uint8_t pressed_keys_count = 0;
// set of keys pressed
struct zmk_position_state_changed_event pressed_keys[MAX_COMBO_KEYS] = {};
// the set of candidate combos based on the currently pressed_keys
uint32_t candidates[BYTES_FOR_COMBOS_MASK];
// the last candidate that was completely pressed
int16_t fully_pressed_combo = INT16_MAX;
// a lookup dict that maps a key position to all combos on that position
uint32_t combo_lookup[ZMK_KEYMAP_LEN][BYTES_FOR_COMBOS_MASK] = {};
// combos that have been activated and still have (some) keys pressed
// this array is always contiguous from 0.
struct active_combo active_combos[CONFIG_ZMK_COMBO_MAX_PRESSED_COMBOS] = {};
uint8_t active_combo_count = 0;

struct k_work_delayable timeout_task;
int64_t timeout_task_timeout_at;

// this keeps track of the last non-combo, non-mod key tap
int64_t last_tapped_timestamp = INT32_MIN;
// this keeps track of the last time a combo was pressed
int64_t last_combo_timestamp = INT32_MIN;

static void store_last_tapped(int64_t timestamp) {
    if (timestamp > last_combo_timestamp) {
        last_tapped_timestamp = timestamp;
    }
}

// Whether the combo takes part in key presses
static bool is_combo_live(size_t index) {
#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
    return (used_slots & enabled_slots & BIT(index)) && combos[index].behavior.behavior_dev;
#else
    return true;
#endif
}

// Store the combo key pointer in the combos array, one pointer for each key position
static void rebuild_lookup(void) {
    memset(combo_lookup, 0, sizeof(combo_lookup));

    for (size_t index = 0; index < ARRAY_SIZE(combos); index++) {
        if (!is_combo_live(index)) {
            continue;
        }

        const struct combo_cfg *combo = &combos[index];
        for (size_t kp = 0; kp < combo->key_position_len; kp++) {
            sys_bitfield_set_bit((mem_addr_t)&combo_lookup[combo->key_positions[kp]], index);
        }
    }
}

static bool has_combos(int32_t position) {
    if (position < 0 || position >= ZMK_KEYMAP_LEN) {
        return false;
    }

    for (int i = 0; i < BYTES_FOR_COMBOS_MASK; i++) {
        if (combo_lookup[position][i]) {
            return true;
        }
    }

    return false;
}

// A slot may get other keys while its output is still held, and one virtual position must never
// have two presses
static bool is_combo_active(size_t index) {
    for (int i = 0; i < active_combo_count; i++) {
        if (active_combos[i].combo_idx == index) {
            return true;
        }
    }

    return false;
}

static bool combo_active_on_layer(const struct combo_cfg *combo, zmk_keymap_layer_id_t layer_id) {
    return combo->layer_mask & BIT(layer_id);
}

static bool is_quick_tap(const struct combo_cfg *combo, int64_t timestamp) {
    // Off, also for a key that is raised again with a time before the last tap
    if (combo->require_prior_idle_ms <= 0) {
        return false;
    }

    return (last_tapped_timestamp + combo->require_prior_idle_ms) > timestamp;
}

static int setup_candidates_for_first_keypress(int32_t position, int64_t timestamp) {
    // Leave a key without combos before anything else is looked up
    if (!has_combos(position)) {
        return 0;
    }

    int number_of_combo_candidates = 0;
    // The mask follows a layer that moves in the order
    zmk_keymap_layer_id_t highest_active_layer =
        zmk_keymap_layer_index_to_id(zmk_keymap_highest_layer_active());

    for (size_t i = 0; i < ARRAY_SIZE(combos); i++) {
        if (sys_bitfield_test_bit((mem_addr_t)&combo_lookup[position], i)) {
            const struct combo_cfg *combo = &combos[i];
            if (combo_active_on_layer(combo, highest_active_layer) &&
                !is_quick_tap(combo, timestamp) && !is_combo_active(i)) {
                sys_bitfield_set_bit((mem_addr_t)&candidates, i);
                number_of_combo_candidates++;
            }
            // LOG_DBG("combo timeout %d %d %d", position, i, candidates[i].timeout_at);
        }
    }

    return number_of_combo_candidates;
}

static inline uint8_t zero_one_or_more_bits(uint32_t field) {
    if (field == 0) {
        return 0;
    }
    if ((field & (field - 1)) == 0) {
        return 1;
    }
    return 2;
}

static int filter_candidates(int32_t position) {
    if (position < 0 || position >= ZMK_KEYMAP_LEN) {
        memset(candidates, 0, sizeof(candidates));
        return 0;
    }

    int matches = 0;
    for (int i = 0; i < BYTES_FOR_COMBOS_MASK; i++) {
        candidates[i] &= combo_lookup[position][i];
        if (matches < 2) {
            matches += zero_one_or_more_bits(candidates[i]);
        }
    }

    LOG_DBG("combo matches after filter %d", matches);
    return matches;
}

static int64_t first_candidate_timeout() {
    if (pressed_keys_count == 0) {
        return LLONG_MAX;
    }

    int64_t first_timeout = LLONG_MAX;
    for (int i = 0; i < ARRAY_SIZE(combos); i++) {
        if (sys_bitfield_test_bit((mem_addr_t)&candidates, i)) {
            first_timeout = MIN(first_timeout, combos[i].timeout_ms);
        }
    }

    // No candidate means no timeout, and adding to the largest value would overflow
    if (first_timeout == LLONG_MAX) {
        return LLONG_MAX;
    }

    return pressed_keys[0].data.timestamp + first_timeout;
}

static inline bool candidate_is_completely_pressed(const struct combo_cfg *candidate) {
    // this code assumes set(pressed_keys) <= set(candidate->key_positions)
    // this invariant is enforced by filter_candidates
    // since events may have been reraised after clearing one or more slots at
    // the start of pressed_keys (see: release_pressed_keys), we have to check
    // that each key needed to trigger the combo was pressed, not just the last.
    return candidate->key_position_len == pressed_keys_count;
}

static int cleanup();

static int filter_timed_out_candidates(int64_t timestamp) {
    __ASSERT(pressed_keys_count > 0, "Searching for a candidate timeout with no keys pressed");

    int remaining_candidates = 0;
    for (int i = 0; i < ARRAY_SIZE(combos); i++) {
        if (sys_bitfield_test_bit((mem_addr_t)&candidates, i)) {

            if (pressed_keys[0].data.timestamp + combos[i].timeout_ms > timestamp) {
                remaining_candidates++;
            } else {
                sys_bitfield_clear_bit((mem_addr_t)&candidates, i);
            }
        }
    }

    LOG_DBG(
        "after filtering out timed out combo candidates: remaining_candidates=%d timestamp=%lld",
        remaining_candidates, timestamp);

    return remaining_candidates;
}

static int capture_pressed_key(const struct zmk_position_state_changed *ev) {
    if (pressed_keys_count == MAX_COMBO_KEYS) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    pressed_keys[pressed_keys_count++] = copy_raised_zmk_position_state_changed(ev);
    return ZMK_EV_EVENT_CAPTURED;
}

const struct zmk_listener zmk_listener_combo;

// Copies of the pending keys that are being passed on, for two nested rounds
static struct zmk_position_state_changed_event raised_keys[2 * MAX_COMBO_KEYS];
static uint8_t raised_keys_count;

// Pass the pending keys on and get the number that started again at the first listener.
//
// The first key goes on behind this listener, since nothing in front of it changed after it came
// through. That does not hold when a combo was just pressed for the keys before it. The output of
// that combo can be a hold-tap that has to see every later key, so all of them start again then.
static int release_pressed_keys(bool combo_pressed) {
    uint8_t count = pressed_keys_count;
    uint8_t base = raised_keys_count;
    int raised = 0;
    // A key that is raised can make a hold-tap replay several keys, which are then pending in any
    // place of the list. So raise from copies, kept off the stack since this function nests.
    bool copied = base + count <= ARRAY_SIZE(raised_keys);

    if (copied) {
        memcpy(&raised_keys[base], pressed_keys, count * sizeof(raised_keys[0]));
        raised_keys_count += count;
    }

    pressed_keys_count = 0;
    for (int i = 0; i < count; i++) {
        // Without room for the copies only the key that is raised is safe, as it was before
        struct zmk_position_state_changed_event last_resort;
        struct zmk_position_state_changed_event *ev = &last_resort;

        if (copied) {
            ev = &raised_keys[base + i];
        } else {
            last_resort = pressed_keys[i];
        }

        if (i == 0 && !combo_pressed) {
            LOG_DBG("combo: releasing position event %d", ev->data.position);
            ZMK_EVENT_RELEASE(*ev);
        } else {
            // reprocess events (see tests/combo/fully-overlapping-combos-3 for why this is needed)
            LOG_DBG("combo: reraising position event %d", ev->data.position);
            ZMK_EVENT_RAISE(*ev);
            raised++;
        }
    }

    raised_keys_count = base;

    return raised;
}

static inline int press_combo_behavior(int combo_idx, const struct zmk_behavior_binding *behavior,
                                       int64_t timestamp) {
    struct zmk_behavior_binding_event event = {
        .position = ZMK_VIRTUAL_KEY_POSITION_COMBO(combo_idx),
        .timestamp = timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
#endif
    };

    last_combo_timestamp = timestamp;

    return zmk_behavior_invoke_binding(behavior, event, true);
}

static inline int release_combo_behavior(int combo_idx, const struct zmk_behavior_binding *behavior,
                                         int64_t timestamp) {
    struct zmk_behavior_binding_event event = {
        .position = ZMK_VIRTUAL_KEY_POSITION_COMBO(combo_idx),
        .timestamp = timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
#endif
    };

    return zmk_behavior_invoke_binding(behavior, event, false);
}

static void move_pressed_keys_to_active_combo(struct active_combo *active_combo) {

    int combo_length = MIN(pressed_keys_count, active_combo->key_count);
    for (int i = 0; i < combo_length; i++) {
        active_combo->key_positions_pressed[i] = pressed_keys[i];
    }
    active_combo->key_positions_pressed_count = combo_length;

    // move any other pressed keys up
    for (int i = 0; i + combo_length < pressed_keys_count; i++) {
        pressed_keys[i] = pressed_keys[i + combo_length];
    }

    pressed_keys_count -= combo_length;
}

static struct active_combo *store_active_combo(int32_t combo_idx) {
    for (int i = 0; i < CONFIG_ZMK_COMBO_MAX_PRESSED_COMBOS; i++) {
        if (active_combos[i].combo_idx == UINT16_MAX) {
            active_combos[i].combo_idx = combo_idx;
            active_combo_count++;
            return &active_combos[i];
        }
    }
    LOG_ERR("Unable to store combo; already %d active. Increase "
            "CONFIG_ZMK_COMBO_MAX_PRESSED_COMBOS",
            CONFIG_ZMK_COMBO_MAX_PRESSED_COMBOS);
    return NULL;
}

// Press the combo for the first pending keys. Without room for it the keys stay pending.
static bool activate_combo(int combo_idx) {
    struct active_combo *active_combo = store_active_combo(combo_idx);
    if (active_combo == NULL) {
        return false;
    }

    active_combo->behavior = combos[combo_idx].behavior;
    active_combo->slow_release = combos[combo_idx].slow_release;
    active_combo->key_count = combos[combo_idx].key_position_len;
    move_pressed_keys_to_active_combo(active_combo);

    // The behavior may raise events that move the active combos
    struct zmk_behavior_binding behavior = active_combo->behavior;
    press_combo_behavior(combo_idx, &behavior,
                         active_combo->key_positions_pressed[0].data.timestamp);

    return true;
}

static void deactivate_combo(int active_combo_index) {
    active_combo_count--;
    if (active_combo_index != active_combo_count) {
        memcpy(&active_combos[active_combo_index], &active_combos[active_combo_count],
               sizeof(struct active_combo));
    }
    active_combos[active_combo_count] = (struct active_combo){0};
    active_combos[active_combo_count].combo_idx = UINT16_MAX;
}

/* returns true if a key was released. */
static bool release_combo_key(int32_t position, int64_t timestamp) {
    for (int combo_idx = 0; combo_idx < active_combo_count; combo_idx++) {
        struct active_combo *active_combo = &active_combos[combo_idx];

        bool key_released = false;
        bool all_keys_pressed =
            active_combo->key_positions_pressed_count == active_combo->key_count;
        bool all_keys_released = true;
        for (int i = 0; i < active_combo->key_positions_pressed_count; i++) {
            if (key_released) {
                active_combo->key_positions_pressed[i - 1] = active_combo->key_positions_pressed[i];
                all_keys_released = false;
            } else if (active_combo->key_positions_pressed[i].data.position != position) {
                all_keys_released = false;
            } else { // position matches
                key_released = true;
            }
        }

        if (key_released) {
            active_combo->key_positions_pressed_count--;
            if ((active_combo->slow_release && all_keys_released) ||
                (!active_combo->slow_release && all_keys_pressed)) {
                // The behavior may raise events that move the active combos
                struct zmk_behavior_binding behavior = active_combo->behavior;
                release_combo_behavior(active_combo->combo_idx, &behavior, timestamp);
            }
            if (all_keys_released) {
                deactivate_combo(combo_idx);
            }
            return true;
        }
    }
    return false;
}

static int cleanup() {
    k_work_cancel_delayable(&timeout_task);
    // Forget the cancelled time, so a key that is pending again gets its timeout also when that
    // falls on the same time
    timeout_task_timeout_at = 0;
    memset(candidates, 0, BYTES_FOR_COMBOS_MASK * sizeof(uint32_t));

    bool combo_pressed = false;
    if (fully_pressed_combo != INT16_MAX) {
        int combo_idx = fully_pressed_combo;
        fully_pressed_combo = INT16_MAX;
        combo_pressed = activate_combo(combo_idx);
    }

    return release_pressed_keys(combo_pressed);
}

static void update_timeout_task() {
    int64_t first_timeout = first_candidate_timeout();
    if (timeout_task_timeout_at == first_timeout) {
        return;
    }
    if (first_timeout == LLONG_MAX) {
        timeout_task_timeout_at = 0;
        k_work_cancel_delayable(&timeout_task);
        return;
    }
    if (k_work_reschedule(&timeout_task, K_MSEC(first_timeout - k_uptime_get())) >= 0) {
        timeout_task_timeout_at = first_timeout;
    }
}

static int position_state_down(const zmk_event_t *ev, struct zmk_position_state_changed *data) {
    // A second press of a key that still waits would count as another key of a combo
    for (int i = 0; i < pressed_keys_count; i++) {
        if (pressed_keys[i].data.position == data->position) {
            LOG_WRN("Position %d is pressed twice, ignore the second press", data->position);
            return ZMK_EV_EVENT_HANDLED;
        }
    }

    // Release a key that a combo still holds before its second press, as the keymap does, else
    // the release of the second press would end up at the combo
    if (active_combo_count > 0) {
        release_combo_key(data->position, data->timestamp);
    }

    int num_candidates;
    if (!pressed_keys_count) {
        num_candidates = setup_candidates_for_first_keypress(data->position, data->timestamp);
        if (num_candidates == 0) {
            return ZMK_EV_EVENT_BUBBLE;
        }
    } else {
        filter_timed_out_candidates(data->timestamp);
        num_candidates = filter_candidates(data->position);
    }

    LOG_DBG("combo: capturing position event %d", data->position);
    int ret = capture_pressed_key(data);
    update_timeout_task();

    if (!num_candidates) {
        cleanup();
        return ret;
    }

    // Every candidate holds all pressed keys, so one with as many keys is complete. The first one
    // wins, and it fires at once when no candidate waits for more keys.
    int complete_combo = INT16_MAX;
    bool longer_candidate = false;
    for (int i = 0; i < ARRAY_SIZE(combos); i++) {
        if (!sys_bitfield_test_bit((mem_addr_t)&candidates, i)) {
            continue;
        }

        if (!candidate_is_completely_pressed(&combos[i])) {
            longer_candidate = true;
        } else if (complete_combo == INT16_MAX) {
            complete_combo = i;
        }
    }

    if (complete_combo != INT16_MAX) {
        fully_pressed_combo = complete_combo;
        if (!longer_candidate) {
            cleanup();
        }
    }

    return ret;
}

static int position_state_up(const zmk_event_t *ev, struct zmk_position_state_changed *data) {
    // Nothing to settle or release, as on every key of a keyboard without combos
    if (pressed_keys_count == 0 && active_combo_count == 0) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    int raised_keys = cleanup();
    if (raised_keys > 0) {
        // Some key down events are re-raised. To preserve
        // correct order for e.g. hold-taps, reraise the key up event too.
        //
        // Do it before the release is matched with an active combo. A key that was raised can wait
        // for another combo, and it has to be typed before this release ends an output that it was
        // pressed under, such as a layer. Each round leaves fewer keys waiting, so this ends.
        struct zmk_position_state_changed_event dupe_ev =
            copy_raised_zmk_position_state_changed(data);
        ZMK_EVENT_RAISE(dupe_ev);
        return ZMK_EV_EVENT_CAPTURED;
    }

    if (release_combo_key(data->position, data->timestamp)) {
        return ZMK_EV_EVENT_HANDLED;
    }

    return ZMK_EV_EVENT_BUBBLE;
}

static void combo_timeout_handler(struct k_work *item) {
    if (timeout_task_timeout_at == 0 || k_uptime_get() < timeout_task_timeout_at) {
        // timer was cancelled or rescheduled.
        return;
    }

    if (pressed_keys_count == 0) {
        return;
    }

    if (filter_timed_out_candidates(timeout_task_timeout_at) == 0) {
        LOG_DBG("CLEANUP!");
        cleanup();
    }

    LOG_DBG("ABOUT TO UPDATE IN TIMEOUT");
    update_timeout_task();
}

static int position_state_changed_listener(const zmk_event_t *ev) {
    struct zmk_position_state_changed *data = as_zmk_position_state_changed(ev);
    if (data == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (data->state) { // keydown
        return position_state_down(ev, data);
    } else { // keyup
        return position_state_up(ev, data);
    }
}

static int keycode_state_changed_listener(const zmk_event_t *eh) {
    struct zmk_keycode_state_changed *ev = as_zmk_keycode_state_changed(eh);
    if (ev->state && !is_mod(ev->usage_page, ev->keycode)) {
        store_last_tapped(ev->timestamp);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

int behavior_combo_listener(const zmk_event_t *eh) {
    if (as_zmk_position_state_changed(eh) != NULL) {
        return position_state_changed_listener(eh);
    } else if (as_zmk_keycode_state_changed(eh) != NULL) {
        return keycode_state_changed_listener(eh);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(combo, behavior_combo_listener);
ZMK_SUBSCRIPTION(combo, zmk_position_state_changed);
ZMK_SUBSCRIPTION(combo, zmk_keycode_state_changed);

// Rounds that settle the pending keys. Each round presses a combo for at least two of them or
// passes the first one on, and the rest can be pending again. A key that a hold-tap captured comes
// back here once, when that hold-tap is decided. The cap is only a guard against a loop.
#ifdef CONFIG_ZMK_BEHAVIOR_HOLD_TAP_MAX_CAPTURED_EVENTS
#define DRAIN_MAX_ROUNDS (2 * (MAX_COMBO_KEYS + CONFIG_ZMK_BEHAVIOR_HOLD_TAP_MAX_CAPTURED_EVENTS))
#else
#define DRAIN_MAX_ROUNDS (2 * MAX_COMBO_KEYS)
#endif

int zmk_combo_drain_pending(void) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    // One cleanup can leave keys pending again, since it raises all but the first one anew
    for (int round = 0; pressed_keys_count > 0; round++) {
        if (round == DRAIN_MAX_ROUNDS) {
            LOG_ERR("Combo keys are still pending after %d rounds", round);
            return -EBUSY;
        }

        cleanup();
    }

    return 0;
}

void zmk_combo_peek(const struct zmk_combo_peek_key *keys, uint8_t count, int64_t typed_at,
                    struct zmk_combo_peek_result *result) {
    *result = (struct zmk_combo_peek_result){0};

    if (count == 0 || count > MAX_COMBO_KEYS || !has_combos(keys[0].position)) {
        return;
    }

    // The combos that the first key starts, as setup_candidates_for_first_keypress
    uint32_t possible[BYTES_FOR_COMBOS_MASK] = {0};
    int64_t last_typed = MAX(last_tapped_timestamp, typed_at);
    zmk_keymap_layer_id_t highest_active_layer =
        zmk_keymap_layer_index_to_id(zmk_keymap_highest_layer_active());

    for (size_t i = 0; i < ARRAY_SIZE(combos); i++) {
        const struct combo_cfg *combo = &combos[i];
        bool typed_before = combo->require_prior_idle_ms > 0 &&
                            last_typed + combo->require_prior_idle_ms > keys[0].timestamp;

        if (sys_bitfield_test_bit((mem_addr_t)&combo_lookup[keys[0].position], i) &&
            combo_active_on_layer(combo, highest_active_layer) && !typed_before &&
            !is_combo_active(i)) {
            sys_bitfield_set_bit((mem_addr_t)&possible, i);
        }
    }

    for (uint8_t k = 0; k < count; k++) {
        bool on_keyboard = keys[k].position >= 0 && keys[k].position < ZMK_KEYMAP_LEN;
        bool any = false;

        for (size_t i = 0; i < ARRAY_SIZE(combos); i++) {
            if (!sys_bitfield_test_bit((mem_addr_t)&possible, i)) {
                continue;
            }

            // Drop the combos whose window ended before this key and the ones without it
            if (k > 0 &&
                (keys[0].timestamp + combos[i].timeout_ms <= keys[k].timestamp || !on_keyboard ||
                 !sys_bitfield_test_bit((mem_addr_t)&combo_lookup[keys[k].position], i))) {
                sys_bitfield_clear_bit((mem_addr_t)&possible, i);
                continue;
            }

            any = true;
            if (combos[i].key_position_len == k + 1) {
                result->complete_len = k + 1;
            }
        }

        if (!any) {
            return;
        }
    }

    for (size_t i = 0; i < ARRAY_SIZE(combos); i++) {
        if (!sys_bitfield_test_bit((mem_addr_t)&possible, i)) {
            continue;
        }

        // The keys wait until the window of every combo that is left has ended
        result->expires_at = MAX(result->expires_at, keys[0].timestamp + combos[i].timeout_ms);
        if (combos[i].key_position_len > count) {
            result->pending = true;
        }
    }
}

uint8_t zmk_combo_get_pressed_keys(uint32_t position, struct zmk_combo_peek_key *keys,
                                   uint8_t max_keys) {
    for (int i = 0; i < active_combo_count; i++) {
        const struct active_combo *active_combo = &active_combos[i];

        if (ZMK_VIRTUAL_KEY_POSITION_COMBO(active_combo->combo_idx) != position) {
            continue;
        }

        const uint8_t count = MIN(active_combo->key_positions_pressed_count, max_keys);
        for (int k = 0; k < count; k++) {
            keys[k] = (struct zmk_combo_peek_key){
                .position = active_combo->key_positions_pressed[k].data.position,
                .timestamp = active_combo->key_positions_pressed[k].data.timestamp,
            };
        }

        return count;
    }

    return 0;
}

#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

static void empty_slot(uint16_t slot) {
    combos[slot] = (struct combo_cfg){0};
    WRITE_BIT(used_slots, slot, 0);
    WRITE_BIT(enabled_slots, slot, 0);
}

static void load_stock_combo(uint16_t slot) {
    remembered_outputs[slot].valid = false;

    if (slot >= COMBO_CHILDREN_COUNT) {
        empty_slot(slot);
        return;
    }

    combos[slot] = stock_combos[slot];
    WRITE_BIT(used_slots, slot, 1);
    WRITE_BIT(enabled_slots, slot, 1);
}

static void put_combo(uint16_t slot, const struct zmk_combo_config *config) {
    struct combo_cfg *combo = &combos[slot];

    *combo = (struct combo_cfg){
        .key_position_len = config->key_count,
        .require_prior_idle_ms = config->idle_ms,
        .timeout_ms = config->window_ms,
        .layer_mask = config->layer_mask,
        .behavior = {.behavior_dev = config->behavior_dev,
                     .param1 = config->param1,
                     .param2 = config->param2},
        .slow_release = config->release_on_last_key,
    };

    for (int i = 0; i < config->key_count; i++) {
        combo->key_positions[i] = config->key_positions[i];
    }

    WRITE_BIT(used_slots, slot, 1);
    WRITE_BIT(enabled_slots, slot, config->enabled);
}

uint32_t zmk_combo_check(const struct zmk_combo_config *config) {
    uint32_t invalid = 0;

    if (!IN_RANGE(config->key_count, 2, MAX_COMBO_KEYS)) {
        return ZMK_COMBO_INVALID_KEYS;
    }

    for (int i = 0; i < config->key_count; i++) {
        if (config->key_positions[i] >= ZMK_KEYMAP_LEN) {
            invalid |= ZMK_COMBO_INVALID_KEYS;
        }

        for (int j = 0; j < i; j++) {
            if (config->key_positions[i] == config->key_positions[j]) {
                invalid |= ZMK_COMBO_INVALID_KEYS;
            }
        }
    }

    if (config->layer_mask & ~COMBO_ALL_LAYERS) {
        invalid |= ZMK_COMBO_INVALID_LAYERS;
    }

    if (!IN_RANGE(config->window_ms, ZMK_COMBO_WINDOW_MIN_MS, ZMK_COMBO_WINDOW_MAX_MS) ||
        config->idle_ms > ZMK_COMBO_IDLE_MAX_MS) {
        invalid |= ZMK_COMBO_INVALID_TIMING;
    }

    return invalid;
}

bool zmk_combo_is_remembered_output(uint16_t slot, uint16_t id, uint32_t param1, uint32_t param2) {
    return slot < COMBO_COUNT && remembered_outputs[slot].valid &&
           remembered_outputs[slot].id == id && remembered_outputs[slot].param1 == param1 &&
           remembered_outputs[slot].param2 == param2;
}

int zmk_combo_get(uint16_t slot, struct zmk_combo_config *config) {
    if (slot >= COMBO_COUNT) {
        return -EINVAL;
    }

    if (!(used_slots & BIT(slot))) {
        return -ENOENT;
    }

    const struct combo_cfg *combo = &combos[slot];

    *config = (struct zmk_combo_config){
        .key_count = combo->key_position_len,
        .enabled = (enabled_slots & BIT(slot)) != 0,
        .release_on_last_key = combo->slow_release,
        .window_ms = MIN(combo->timeout_ms, UINT16_MAX),
        // The keymap file turns the idle requirement off with -1
        .idle_ms = MAX(combo->require_prior_idle_ms, 0),
        .layer_mask = combo->layer_mask,
        .behavior_dev = combo->behavior.behavior_dev,
        // Only a remembered output can be in a slot without a behavior
        .unresolved_id = combo->behavior.behavior_dev ? 0 : remembered_outputs[slot].id,
        .param1 = combo->behavior.param1,
        .param2 = combo->behavior.param2,
    };

    for (int i = 0; i < combo->key_position_len; i++) {
        config->key_positions[i] = combo->key_positions[i];
    }

    return 0;
}

static bool is_same_config(const struct zmk_combo_config *a, const struct zmk_combo_config *b) {
    return a->key_count == b->key_count &&
           memcmp(a->key_positions, b->key_positions, a->key_count * sizeof(a->key_positions[0])) ==
               0 &&
           a->enabled == b->enabled && a->release_on_last_key == b->release_on_last_key &&
           a->window_ms == b->window_ms && a->idle_ms == b->idle_ms &&
           a->layer_mask == b->layer_mask && !a->behavior_dev == !b->behavior_dev &&
           (!a->behavior_dev || strcmp(a->behavior_dev, b->behavior_dev) == 0) &&
           a->param1 == b->param1 && a->param2 == b->param2;
}

int zmk_combo_set(uint16_t slot, const struct zmk_combo_config *config) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (slot >= COMBO_COUNT || zmk_combo_check(config) != 0) {
        return -EINVAL;
    }

    if (!config->behavior_dev && !zmk_combo_is_remembered_output(slot, config->unresolved_id,
                                                                 config->param1, config->param2)) {
        return -ENOTSUP;
    }

    struct zmk_combo_config old;
    if (zmk_combo_get(slot, &old) == 0 && is_same_config(&old, config)) {
        return 0;
    }

    // Settle the pending keys with the combos they were pressed for
    int err = zmk_combo_drain_pending();
    if (err < 0) {
        return err;
    }

    put_combo(slot, config);
    WRITE_BIT(changed_slots, slot, 1);
    rebuild_lookup();

    return 0;
}

int zmk_combo_clear(uint16_t slot) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (slot >= COMBO_COUNT) {
        return -EINVAL;
    }

    if (!(used_slots & BIT(slot))) {
        return 0;
    }

    int err = zmk_combo_drain_pending();
    if (err < 0) {
        return err;
    }

    empty_slot(slot);
    WRITE_BIT(changed_slots, slot, 1);
    rebuild_lookup();

    return 0;
}

void zmk_combo_clear_layer(zmk_keymap_layer_id_t layer_id) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    for (int slot = 0; slot < COMBO_COUNT; slot++) {
        if ((used_slots & BIT(slot)) && (combos[slot].layer_mask & BIT(layer_id))) {
            combos[slot].layer_mask &= ~BIT(layer_id);
            WRITE_BIT(changed_slots, slot, 1);
        }
    }
}

int zmk_combo_set_raw_output(uint16_t slot, uint16_t id, uint32_t param1, uint32_t param2) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (slot >= COMBO_COUNT || !(used_slots & BIT(slot))) {
        return -EINVAL;
    }

    int err = zmk_combo_drain_pending();
    if (err < 0) {
        return err;
    }

    remembered_outputs[slot].id = id;
    remembered_outputs[slot].param1 = param1;
    remembered_outputs[slot].param2 = param2;
    remembered_outputs[slot].valid = true;

    combos[slot].behavior = (struct zmk_behavior_binding){.param1 = param1, .param2 = param2};
    WRITE_BIT(changed_slots, slot, 1);
    rebuild_lookup();

    return 0;
}

#if IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

// Stored combo, all integers are little-endian. The key positions follow the fixed part.
#define STORED_COMBO_VERSION 1
#define STORED_COMBO_FLAGS 1
#define STORED_COMBO_KEY_COUNT 2
#define STORED_COMBO_WINDOW 4
#define STORED_COMBO_IDLE 6
#define STORED_COMBO_LAYERS 8
#define STORED_COMBO_BEHAVIOR 12
#define STORED_COMBO_PARAM1 14
#define STORED_COMBO_PARAM2 18
#define STORED_COMBO_KEYS 22

#define STORED_COMBO_FLAG_ENABLED BIT(0)
#define STORED_COMBO_FLAG_RELEASE_ON_LAST_KEY BIT(1)

#define STORED_COMBO_MAX_SIZE                                                                      \
    (STORED_COMBO_KEYS + 2 * MAX_COMBO_KEYS + ZMK_SETTINGS_RECORD_CRC_SIZE)

static bool is_combo_changed(uint16_t slot) { return (changed_slots & BIT(slot)) != 0; }

// A cleared combo of the keymap file needs a record too, else it is back after a restart
static bool is_combo_stored(uint16_t slot) {
    return (used_slots & BIT(slot)) || slot < COMBO_CHILDREN_COUNT;
}

static size_t encode_combo(uint16_t slot, uint8_t *buf) {
    struct zmk_combo_config config = {0};
    zmk_combo_get(slot, &config);

    memset(buf, 0, STORED_COMBO_KEYS);
    buf[0] = STORED_COMBO_VERSION;
    buf[STORED_COMBO_FLAGS] =
        (config.enabled ? STORED_COMBO_FLAG_ENABLED : 0) |
        (config.release_on_last_key ? STORED_COMBO_FLAG_RELEASE_ON_LAST_KEY : 0);
    // An empty slot is stored without keys
    buf[STORED_COMBO_KEY_COUNT] = config.key_count;
    sys_put_le16(config.window_ms, &buf[STORED_COMBO_WINDOW]);
    sys_put_le16(config.idle_ms, &buf[STORED_COMBO_IDLE]);
    sys_put_le32(config.layer_mask, &buf[STORED_COMBO_LAYERS]);
    // Keep the id of a behavior that this firmware lacks
    sys_put_le16(config.behavior_dev ? zmk_behavior_get_local_id(config.behavior_dev)
                                     : config.unresolved_id,
                 &buf[STORED_COMBO_BEHAVIOR]);
    sys_put_le32(config.param1, &buf[STORED_COMBO_PARAM1]);
    sys_put_le32(config.param2, &buf[STORED_COMBO_PARAM2]);

    for (int i = 0; i < config.key_count; i++) {
        sys_put_le16(config.key_positions[i], &buf[STORED_COMBO_KEYS + 2 * i]);
    }

    return STORED_COMBO_KEYS + 2 * config.key_count;
}

// Get the fields of a record. The key count is 0 when the record does not hold its keys.
static void decode_combo(const uint8_t *buf, size_t len, struct zmk_combo_config *config) {
    *config = (struct zmk_combo_config){
        .key_count = buf[STORED_COMBO_KEY_COUNT],
        .enabled = (buf[STORED_COMBO_FLAGS] & STORED_COMBO_FLAG_ENABLED) != 0,
        .release_on_last_key =
            (buf[STORED_COMBO_FLAGS] & STORED_COMBO_FLAG_RELEASE_ON_LAST_KEY) != 0,
        .window_ms = sys_get_le16(&buf[STORED_COMBO_WINDOW]),
        .idle_ms = sys_get_le16(&buf[STORED_COMBO_IDLE]),
        // Drop the layers of a firmware that has more of them
        .layer_mask = sys_get_le32(&buf[STORED_COMBO_LAYERS]) & COMBO_ALL_LAYERS,
        .param1 = sys_get_le32(&buf[STORED_COMBO_PARAM1]),
        .param2 = sys_get_le32(&buf[STORED_COMBO_PARAM2]),
    };

    if (config->key_count > MAX_COMBO_KEYS || len < STORED_COMBO_KEYS + 2 * config->key_count) {
        config->key_count = 0;
        return;
    }

    for (int i = 0; i < config->key_count; i++) {
        config->key_positions[i] = sys_get_le16(&buf[STORED_COMBO_KEYS + 2 * i]);
    }
}

static bool verify_combo(uint16_t slot, const uint8_t *buf, size_t len) {
    if (len < STORED_COMBO_KEYS) {
        return false;
    }

    // An empty slot is stored without keys
    if (buf[STORED_COMBO_KEY_COUNT] == 0) {
        return true;
    }

    // Hold a record to the ranges of a write, so the app can write back whatever it reads
    struct zmk_combo_config config;
    decode_combo(buf, len, &config);

    return zmk_combo_check(&config) == 0;
}

static bool combo_record_uses_behavior(uint16_t slot, const uint8_t *buf, size_t len,
                                       uint16_t behavior_id, uint32_t layers) {
    struct zmk_combo_config config;
    decode_combo(buf, len, &config);

    return config.key_count > 0 && config.enabled && (config.layer_mask & layers) != 0 &&
           sys_get_le16(&buf[STORED_COMBO_BEHAVIOR]) == behavior_id;
}

static void load_combo(uint16_t slot, const uint8_t *buf, size_t len) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    remembered_outputs[slot].valid = false;

    struct zmk_combo_config config;
    decode_combo(buf, len, &config);

    if (config.key_count == 0) {
        empty_slot(slot);
        return;
    }

    uint16_t id = sys_get_le16(&buf[STORED_COMBO_BEHAVIOR]);
    config.behavior_dev = zmk_behavior_find_behavior_name_from_local_id(id);
    if (!config.behavior_dev) {
        remembered_outputs[slot].id = id;
        remembered_outputs[slot].param1 = config.param1;
        remembered_outputs[slot].param2 = config.param2;
        remembered_outputs[slot].valid = true;
    }

    put_combo(slot, &config);
}

static void load_default_combo(uint16_t slot) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    load_stock_combo(slot);
}

static void mark_combos_clean(void) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    changed_slots = 0;
}

static void finish_combos_load(void) { rebuild_lookup(); }

ZMK_SETTINGS_FEATURE(combo_feature, ZMK_SETTINGS_FEATURE_COMBOS, STORED_COMBO_VERSION, COMBO_COUNT,
                     STORED_COMBO_MAX_SIZE, .slot_dirty = is_combo_changed,
                     .slot_in_use = is_combo_stored, .encode = encode_combo, .verify = verify_combo,
                     .load = load_combo, .apply_default = load_default_combo,
                     .mark_clean = mark_combos_clean, .before_apply = zmk_combo_drain_pending,
                     .after_apply = finish_combos_load,
                     .uses_behavior = combo_record_uses_behavior);

#endif // IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

static int combo_init(void) {
    for (size_t i = 0; i < CONFIG_ZMK_COMBO_MAX_PRESSED_COMBOS; i++) {
        active_combos[i].combo_idx = UINT16_MAX;
    }

    k_work_init_delayable(&timeout_task, combo_timeout_handler);
    LOG_WRN("Have %d combos!", ARRAY_SIZE(combos));

#if IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)
    for (int slot = 0; slot < COMBO_COUNT; slot++) {
        load_stock_combo(slot);
    }
#endif // IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

    rebuild_lookup();

    return 0;
}

SYS_INIT(combo_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

#endif
