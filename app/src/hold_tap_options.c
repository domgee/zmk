/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <dt-bindings/zmk/hid_usage_pages.h>
#include <dt-bindings/zmk/keys.h>

#include <zmk/combo_pending.h>
#include <zmk/hold_tap_options.h>
#include <zmk/keys.h>
#include <zmk/matrix.h>
#include <zmk/settings_store.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

// The values of one key position, packed since every position has them
struct position_options {
    uint16_t hold_ms;
    uint16_t quick_tap_ms;
    uint16_t prior_idle_ms;
    uint8_t mode : 2;
    uint8_t chordal : 2;
    uint8_t speculative : 2;
    uint8_t retro : 2;
};

#define POSITION_USES_GLOBAL                                                                       \
    {                                                                                              \
        .hold_ms = ZMK_HOLD_TAP_MS_USE_GLOBAL, .quick_tap_ms = ZMK_HOLD_TAP_MS_USE_GLOBAL,         \
        .prior_idle_ms = ZMK_HOLD_TAP_MS_USE_GLOBAL, .mode = ZMK_HOLD_TAP_USE_GLOBAL,              \
        .chordal = ZMK_HOLD_TAP_USE_GLOBAL, .speculative = ZMK_HOLD_TAP_USE_GLOBAL,                \
        .retro = ZMK_HOLD_TAP_USE_GLOBAL,                                                          \
    }

#define IS_MODE(value) ((value) <= ZMK_HOLD_TAP_MODE_TIMEOUT_ONLY)
#define IS_SWITCH(value) ((value) <= 1)
#define IS_HOLD_MS(value) IN_RANGE(value, ZMK_HOLD_TAP_HOLD_MIN_MS, ZMK_HOLD_TAP_HOLD_MAX_MS)

#define OPTIONS_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zmk_hold_tap_options)

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_hold_tap_options)

BUILD_ASSERT(IS_HOLD_MS(DT_PROP(OPTIONS_NODE, hold_time_ms)),
             "The hold-time-ms of the hold-tap options is outside 1 to 2000");
BUILD_ASSERT(DT_PROP(OPTIONS_NODE, quick_tap_ms) <= ZMK_HOLD_TAP_QUICK_TAP_MAX_MS,
             "The quick-tap-ms of the hold-tap options is above 1000");
BUILD_ASSERT(DT_PROP(OPTIONS_NODE, prior_idle_ms) <= ZMK_HOLD_TAP_PRIOR_IDLE_MAX_MS,
             "The prior-idle-ms of the hold-tap options is above 1000");
BUILD_ASSERT(DT_PROP(OPTIONS_NODE, flow_term_ms) <= ZMK_HOLD_TAP_FLOW_MAX_MS,
             "The flow-term-ms of the hold-tap options is above 250");

#define POSITION_ASSERT_KEY(n, prop, idx)                                                          \
    BUILD_ASSERT(DT_PROP_BY_IDX(n, prop, idx) < ZMK_KEYMAP_LEN,                                    \
                 "The hold-tap options name a key position that is not on the keyboard");

#define POSITION_ASSERT_RANGES(n)                                                                  \
    BUILD_ASSERT(!DT_NODE_HAS_PROP(n, hold_time_ms) || IS_HOLD_MS(DT_PROP_OR(n, hold_time_ms, 0)), \
                 "A hold-time-ms of the hold-tap options is outside 1 to 2000");                   \
    BUILD_ASSERT(DT_PROP_OR(n, quick_tap_ms, 0) <= ZMK_HOLD_TAP_QUICK_TAP_MAX_MS,                  \
                 "A quick-tap-ms of the hold-tap options is above 1000");                          \
    BUILD_ASSERT(DT_PROP_OR(n, prior_idle_ms, 0) <= ZMK_HOLD_TAP_PRIOR_IDLE_MAX_MS,                \
                 "A prior-idle-ms of the hold-tap options is above 1000");                         \
    DT_FOREACH_PROP_ELEM(n, positions, POSITION_ASSERT_KEY)

DT_FOREACH_CHILD(OPTIONS_NODE, POSITION_ASSERT_RANGES)

static const struct zmk_hold_tap_options stock_global = {
    .mode = DT_ENUM_IDX(OPTIONS_NODE, decision_mode),
    .chordal = DT_PROP(OPTIONS_NODE, chordal_hold),
    .speculative = DT_PROP(OPTIONS_NODE, speculative_hold),
    .retro = DT_PROP(OPTIONS_NODE, retro_tapping),
    .hold_ms = DT_PROP(OPTIONS_NODE, hold_time_ms),
    .quick_tap_ms = DT_PROP(OPTIONS_NODE, quick_tap_ms),
    .prior_idle_ms = DT_PROP(OPTIONS_NODE, prior_idle_ms),
    .flow_ms = DT_PROP(OPTIONS_NODE, flow_term_ms),
};

#define STOCK_POSITION(n, prop, idx)                                                               \
    {                                                                                              \
        .position = DT_PROP_BY_IDX(n, prop, idx),                                                  \
        .options =                                                                                 \
            {                                                                                      \
                .hold_ms = DT_PROP_OR(n, hold_time_ms, ZMK_HOLD_TAP_MS_USE_GLOBAL),                \
                .quick_tap_ms = DT_PROP_OR(n, quick_tap_ms, ZMK_HOLD_TAP_MS_USE_GLOBAL),           \
                .prior_idle_ms = DT_PROP_OR(n, prior_idle_ms, ZMK_HOLD_TAP_MS_USE_GLOBAL),         \
                .mode = DT_ENUM_IDX_OR(n, decision_mode, ZMK_HOLD_TAP_USE_GLOBAL),                 \
                .chordal = DT_ENUM_IDX_OR(n, chordal_hold, ZMK_HOLD_TAP_USE_GLOBAL),               \
                .speculative = DT_ENUM_IDX_OR(n, speculative_hold, ZMK_HOLD_TAP_USE_GLOBAL),       \
                .retro = DT_ENUM_IDX_OR(n, retro_tapping, ZMK_HOLD_TAP_USE_GLOBAL),                \
            },                                                                                     \
    },

#define STOCK_POSITIONS(n) DT_FOREACH_PROP_ELEM(n, positions, STOCK_POSITION)

#define STOCK_POSITION_LIST DT_FOREACH_CHILD(OPTIONS_NODE, STOCK_POSITIONS)

#else

// Permissive and 200 ms, with every other option off
static const struct zmk_hold_tap_options stock_global = {
    .mode = ZMK_HOLD_TAP_MODE_PERMISSIVE,
    .hold_ms = 200,
};

#define STOCK_POSITION_LIST

#endif // DT_HAS_COMPAT_STATUS_OKAY(zmk_hold_tap_options)

// The key positions that the keymap file gives a value
static const struct {
    uint16_t position;
    struct position_options options;
} stock_positions[] = {STOCK_POSITION_LIST};

atomic_t zmk_hold_tap_pointer_use_time;

static struct zmk_hold_tap_options global_options;
static struct position_options position_options[ZMK_KEYMAP_LEN];

// What was edited since the last load or save
static bool global_changed;
static bool position_changed[ZMK_KEYMAP_LEN];

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_key_hands)

#define HANDS_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zmk_key_hands)

#define HAND_ASSERT_KEY(n, prop, idx)                                                              \
    BUILD_ASSERT(DT_PROP_BY_IDX(n, prop, idx) < ZMK_KEYMAP_LEN,                                    \
                 "The key hands name a key position that is not on the keyboard");

DT_FOREACH_PROP_ELEM(HANDS_NODE, left, HAND_ASSERT_KEY)
DT_FOREACH_PROP_ELEM(HANDS_NODE, right, HAND_ASSERT_KEY)

static const uint16_t left_positions[] = DT_PROP(HANDS_NODE, left);
static const uint16_t right_positions[] = DT_PROP(HANDS_NODE, right);

// Filled from the two lists at boot, so a position in both is found
static uint8_t hands[ZMK_KEYMAP_LEN];

static void set_hands(const uint16_t *positions, size_t count, enum zmk_hold_tap_hand hand) {
    for (size_t i = 0; i < count; i++) {
        if (hands[positions[i]] != ZMK_HOLD_TAP_HAND_NONE) {
            LOG_ERR("Key position %d has two hands", positions[i]);
            __ASSERT(false, "A key position is in both lists of the key hands");
        }

        hands[positions[i]] = hand;
    }
}

static void load_hands(void) {
    set_hands(left_positions, ARRAY_SIZE(left_positions), ZMK_HOLD_TAP_HAND_LEFT);
    set_hands(right_positions, ARRAY_SIZE(right_positions), ZMK_HOLD_TAP_HAND_RIGHT);
}

enum zmk_hold_tap_hand zmk_hold_tap_hand_of(uint32_t position) {
    return position < ZMK_KEYMAP_LEN ? hands[position] : ZMK_HOLD_TAP_HAND_NONE;
}

#else

static void load_hands(void) {}

// A board without the node has no hands, so Chordal Hold never applies
enum zmk_hold_tap_hand zmk_hold_tap_hand_of(uint32_t position) { return ZMK_HOLD_TAP_HAND_NONE; }

#endif // DT_HAS_COMPAT_STATUS_OKAY(zmk_key_hands)

uint32_t zmk_hold_tap_options_check(const struct zmk_hold_tap_options *options, bool is_position) {
    uint32_t invalid = 0;
    // A key position can leave each field to the global value
    bool mode_global = is_position && options->mode == ZMK_HOLD_TAP_USE_GLOBAL;
    bool chordal_global = is_position && options->chordal == ZMK_HOLD_TAP_USE_GLOBAL;
    bool speculative_global = is_position && options->speculative == ZMK_HOLD_TAP_USE_GLOBAL;
    bool retro_global = is_position && options->retro == ZMK_HOLD_TAP_USE_GLOBAL;
    bool hold_global = is_position && options->hold_ms == ZMK_HOLD_TAP_MS_USE_GLOBAL;
    bool quick_tap_global = is_position && options->quick_tap_ms == ZMK_HOLD_TAP_MS_USE_GLOBAL;
    bool prior_idle_global = is_position && options->prior_idle_ms == ZMK_HOLD_TAP_MS_USE_GLOBAL;

    if ((!mode_global && !IS_MODE(options->mode)) ||
        (!chordal_global && !IS_SWITCH(options->chordal)) ||
        (!speculative_global && !IS_SWITCH(options->speculative)) ||
        (!retro_global && !IS_SWITCH(options->retro))) {
        invalid |= ZMK_HOLD_TAP_INVALID_PARAMETERS;
    }

    if ((!hold_global && !IS_HOLD_MS(options->hold_ms)) ||
        (!quick_tap_global && options->quick_tap_ms > ZMK_HOLD_TAP_QUICK_TAP_MAX_MS) ||
        (!prior_idle_global && options->prior_idle_ms > ZMK_HOLD_TAP_PRIOR_IDLE_MAX_MS) ||
        (!is_position && options->flow_ms > ZMK_HOLD_TAP_FLOW_MAX_MS)) {
        invalid |= ZMK_HOLD_TAP_INVALID_TIMING;
    }

    return invalid;
}

void zmk_hold_tap_options_get_global(struct zmk_hold_tap_options *options) {
    *options = global_options;
}

static bool is_same_global(const struct zmk_hold_tap_options *a,
                           const struct zmk_hold_tap_options *b) {
    return a->mode == b->mode && a->chordal == b->chordal && a->speculative == b->speculative &&
           a->retro == b->retro && a->hold_ms == b->hold_ms && a->quick_tap_ms == b->quick_tap_ms &&
           a->prior_idle_ms == b->prior_idle_ms && a->flow_ms == b->flow_ms;
}

int zmk_hold_tap_options_set_global(const struct zmk_hold_tap_options *options) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (zmk_hold_tap_options_check(options, false)) {
        return -EINVAL;
    }

    if (is_same_global(&global_options, options)) {
        return 0;
    }

    // Settle the pending keys with the options they were pressed with
    int err = zmk_combo_drain_pending();
    if (err < 0) {
        return err;
    }

    global_options = *options;
    global_changed = true;

    return 0;
}

int zmk_hold_tap_options_reset_global(void) {
    return zmk_hold_tap_options_set_global(&stock_global);
}

static bool is_same_position(const struct position_options *a, const struct position_options *b) {
    return a->hold_ms == b->hold_ms && a->quick_tap_ms == b->quick_tap_ms &&
           a->prior_idle_ms == b->prior_idle_ms && a->mode == b->mode && a->chordal == b->chordal &&
           a->speculative == b->speculative && a->retro == b->retro;
}

static bool position_uses_global(const struct position_options *options) {
    static const struct position_options uses_global = POSITION_USES_GLOBAL;

    return is_same_position(options, &uses_global);
}

static struct position_options pack_position(const struct zmk_hold_tap_options *options) {
    return (struct position_options){
        .hold_ms = options->hold_ms,
        .quick_tap_ms = options->quick_tap_ms,
        .prior_idle_ms = options->prior_idle_ms,
        .mode = options->mode,
        .chordal = options->chordal,
        .speculative = options->speculative,
        .retro = options->retro,
    };
}

static struct zmk_hold_tap_options unpack_position(const struct position_options *stored) {
    return (struct zmk_hold_tap_options){
        .mode = stored->mode,
        .chordal = stored->chordal,
        .speculative = stored->speculative,
        .retro = stored->retro,
        .hold_ms = stored->hold_ms,
        .quick_tap_ms = stored->quick_tap_ms,
        .prior_idle_ms = stored->prior_idle_ms,
    };
}

int zmk_hold_tap_options_get_position(uint16_t position, struct zmk_hold_tap_options *options) {
    if (position >= ZMK_KEYMAP_LEN) {
        return -EINVAL;
    }

    if (position_uses_global(&position_options[position])) {
        return -ENOENT;
    }

    *options = unpack_position(&position_options[position]);

    return 0;
}

static int put_position(uint16_t position, struct position_options options) {
    if (is_same_position(&position_options[position], &options)) {
        return 0;
    }

    int err = zmk_combo_drain_pending();
    if (err < 0) {
        return err;
    }

    position_options[position] = options;
    position_changed[position] = true;

    return 0;
}

int zmk_hold_tap_options_set_position(uint16_t position,
                                      const struct zmk_hold_tap_options *options) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (position >= ZMK_KEYMAP_LEN || zmk_hold_tap_options_check(options, true)) {
        return -EINVAL;
    }

    return put_position(position, pack_position(options));
}

int zmk_hold_tap_options_clear_position(uint16_t position) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (position >= ZMK_KEYMAP_LEN) {
        return -EINVAL;
    }

    return put_position(position, (struct position_options)POSITION_USES_GLOBAL);
}

static void load_stock_position(uint16_t position) {
    position_options[position] = (struct position_options)POSITION_USES_GLOBAL;

    for (size_t i = 0; i < ARRAY_SIZE(stock_positions); i++) {
        if (stock_positions[i].position == position) {
            position_options[position] = stock_positions[i].options;
        }
    }
}

void zmk_hold_tap_options_resolve(uint32_t position, struct zmk_hold_tap_options *effective) {
    *effective = global_options;

    if (position >= ZMK_KEYMAP_LEN) {
        return;
    }

    const struct position_options *own = &position_options[position];

    if (own->mode != ZMK_HOLD_TAP_USE_GLOBAL) {
        effective->mode = own->mode;
    }

    if (own->chordal != ZMK_HOLD_TAP_USE_GLOBAL) {
        effective->chordal = own->chordal;
    }

    if (own->speculative != ZMK_HOLD_TAP_USE_GLOBAL) {
        effective->speculative = own->speculative;
    }

    if (own->retro != ZMK_HOLD_TAP_USE_GLOBAL) {
        effective->retro = own->retro;
    }

    if (own->hold_ms != ZMK_HOLD_TAP_MS_USE_GLOBAL) {
        effective->hold_ms = own->hold_ms;
    }

    if (own->quick_tap_ms != ZMK_HOLD_TAP_MS_USE_GLOBAL) {
        effective->quick_tap_ms = own->quick_tap_ms;
    }

    if (own->prior_idle_ms != ZMK_HOLD_TAP_MS_USE_GLOBAL) {
        effective->prior_idle_ms = own->prior_idle_ms;
    }
}

#define BEHAVIOR_NAME(n) DEVICE_DT_NAME(n),

static bool is_named(const char *name, const char *const *names, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(name, names[i]) == 0) {
            return true;
        }
    }

    return false;
}

static bool is_key_press(const struct zmk_behavior_binding *binding) {
    static const char *const names[] = {
        DT_FOREACH_STATUS_OKAY(zmk_behavior_key_press, BEHAVIOR_NAME)};

    return binding && binding->behavior_dev &&
           is_named(binding->behavior_dev, names, ARRAY_SIZE(names));
}

static bool is_momentary_layer(const struct zmk_behavior_binding *binding) {
    static const char *const names[] = {
        DT_FOREACH_STATUS_OKAY(zmk_behavior_momentary_layer, BEHAVIOR_NAME)};

    return binding && binding->behavior_dev &&
           is_named(binding->behavior_dev, names, ARRAY_SIZE(names));
}

bool zmk_hold_tap_is_modifier_key(const struct zmk_behavior_binding *binding) {
    if (!is_key_press(binding)) {
        return false;
    }

    // A usage without a page is on the keyboard page
    uint16_t page = ZMK_HID_USAGE_PAGE(binding->param1);

    return is_mod(page ? page : HID_USAGE_KEY, ZMK_HID_USAGE_ID(binding->param1));
}

zmk_mod_flags_t zmk_hold_tap_modifier_flags(uint32_t encoded) {
    return BIT(ZMK_HID_USAGE_ID(encoded) - HID_USAGE_KEY_KEYBOARD_LEFTCONTROL) |
           SELECT_MODS(encoded);
}

enum zmk_hold_tap_hold_class zmk_hold_tap_classify_hold(const struct zmk_behavior_binding *hold) {
    if (zmk_hold_tap_is_modifier_key(hold)) {
        return ZMK_HOLD_TAP_HOLD_MOD;
    }

    if (is_momentary_layer(hold)) {
        return ZMK_HOLD_TAP_HOLD_LAYER;
    }

    return ZMK_HOLD_TAP_HOLD_OTHER;
}

#if IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

// Stored options, all integers are little-endian. The global record goes on where the one of a key
// position ends.
#define STORED_VERSION 1
#define STORED_CHOICES 1
#define STORED_HOLD 2
#define STORED_QUICK_TAP 4
#define STORED_PRIOR_IDLE 6
#define STORED_POSITION_SIZE 8
#define STORED_FLOW 8
#define STORED_RESERVED 10
#define STORED_GLOBAL_SIZE 12

// Bits of the choices, two for each
#define STORED_MODE_SHIFT 0
#define STORED_CHORDAL_SHIFT 2
#define STORED_SPECULATIVE_SHIFT 4
#define STORED_RETRO_SHIFT 6

static void encode_common(const struct zmk_hold_tap_options *options, uint8_t *buf) {
    buf[0] = STORED_VERSION;
    buf[STORED_CHOICES] =
        options->mode << STORED_MODE_SHIFT | options->chordal << STORED_CHORDAL_SHIFT |
        options->speculative << STORED_SPECULATIVE_SHIFT | options->retro << STORED_RETRO_SHIFT;
    sys_put_le16(options->hold_ms, &buf[STORED_HOLD]);
    sys_put_le16(options->quick_tap_ms, &buf[STORED_QUICK_TAP]);
    sys_put_le16(options->prior_idle_ms, &buf[STORED_PRIOR_IDLE]);
}

static struct zmk_hold_tap_options decode_common(const uint8_t *buf) {
    uint8_t choices = buf[STORED_CHOICES];

    return (struct zmk_hold_tap_options){
        .mode = (choices >> STORED_MODE_SHIFT) & BIT_MASK(2),
        .chordal = (choices >> STORED_CHORDAL_SHIFT) & BIT_MASK(2),
        .speculative = (choices >> STORED_SPECULATIVE_SHIFT) & BIT_MASK(2),
        .retro = (choices >> STORED_RETRO_SHIFT) & BIT_MASK(2),
        .hold_ms = sys_get_le16(&buf[STORED_HOLD]),
        .quick_tap_ms = sys_get_le16(&buf[STORED_QUICK_TAP]),
        .prior_idle_ms = sys_get_le16(&buf[STORED_PRIOR_IDLE]),
    };
}

static struct zmk_hold_tap_options decode_global(const uint8_t *buf) {
    struct zmk_hold_tap_options options = decode_common(buf);
    options.flow_ms = sys_get_le16(&buf[STORED_FLOW]);

    return options;
}

static bool is_global_dirty(uint16_t slot) { return global_changed; }

static bool is_global_in_use(uint16_t slot) {
    return !is_same_global(&global_options, &stock_global);
}

static size_t encode_global(uint16_t slot, uint8_t *buf) {
    encode_common(&global_options, buf);
    sys_put_le16(global_options.flow_ms, &buf[STORED_FLOW]);
    sys_put_le16(0, &buf[STORED_RESERVED]);

    return STORED_GLOBAL_SIZE;
}

static bool verify_global(uint16_t slot, const uint8_t *buf, size_t len) {
    if (len != STORED_GLOBAL_SIZE || sys_get_le16(&buf[STORED_RESERVED]) != 0) {
        return false;
    }

    struct zmk_hold_tap_options options = decode_global(buf);

    return zmk_hold_tap_options_check(&options, false) == 0;
}

static void load_global(uint16_t slot, const uint8_t *buf, size_t len) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    global_options = decode_global(buf);
}

static void load_default_global(uint16_t slot) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    global_options = stock_global;
}

static void mark_global_clean(void) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    global_changed = false;
}

static bool is_position_dirty(uint16_t position) { return position_changed[position]; }

static bool has_stock_position(uint16_t position) {
    for (size_t i = 0; i < ARRAY_SIZE(stock_positions); i++) {
        if (stock_positions[i].position == position) {
            return true;
        }
    }

    return false;
}

// A position cleared of the values of the keymap file needs a record, else a restart brings them
// back
static bool is_position_in_use(uint16_t position) {
    return !position_uses_global(&position_options[position]) || has_stock_position(position);
}

static size_t encode_position(uint16_t position, uint8_t *buf) {
    struct zmk_hold_tap_options options = unpack_position(&position_options[position]);
    encode_common(&options, buf);

    return STORED_POSITION_SIZE;
}

static bool verify_position(uint16_t position, const uint8_t *buf, size_t len) {
    if (len != STORED_POSITION_SIZE) {
        return false;
    }

    struct zmk_hold_tap_options options = decode_common(buf);

    return zmk_hold_tap_options_check(&options, true) == 0;
}

static void load_position(uint16_t position, const uint8_t *buf, size_t len) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    struct zmk_hold_tap_options options = decode_common(buf);
    position_options[position] = pack_position(&options);
}

static void load_default_position(uint16_t position) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    load_stock_position(position);
}

static void mark_positions_clean(void) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    memset(position_changed, 0, sizeof(position_changed));
}

ZMK_SETTINGS_FEATURE(hold_tap_global_feature, ZMK_SETTINGS_FEATURE_HOLD_TAP_GLOBAL, STORED_VERSION,
                     1, STORED_GLOBAL_SIZE + ZMK_SETTINGS_RECORD_CRC_SIZE,
                     .slot_dirty = is_global_dirty, .slot_in_use = is_global_in_use,
                     .encode = encode_global, .verify = verify_global, .load = load_global,
                     .apply_default = load_default_global, .mark_clean = mark_global_clean);

ZMK_SETTINGS_FEATURE(hold_tap_positions_feature, ZMK_SETTINGS_FEATURE_HOLD_TAP_POSITIONS,
                     STORED_VERSION, ZMK_KEYMAP_LEN,
                     STORED_POSITION_SIZE + ZMK_SETTINGS_RECORD_CRC_SIZE,
                     .slot_dirty = is_position_dirty, .slot_in_use = is_position_in_use,
                     .encode = encode_position, .verify = verify_position, .load = load_position,
                     .apply_default = load_default_position, .mark_clean = mark_positions_clean);

#endif // IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

static int hold_tap_options_init(void) {
    load_hands();

    global_options = stock_global;
    for (size_t i = 0; i < ARRAY_SIZE(position_options); i++) {
        load_stock_position(i);
    }

    return 0;
}

SYS_INIT(hold_tap_options_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
