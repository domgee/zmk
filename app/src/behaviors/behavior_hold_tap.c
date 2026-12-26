/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_hold_tap

#include <zephyr/device.h>
#include <drivers/behavior.h>
#include <zmk/keys.h>
#include <dt-bindings/zmk/keys.h>
#include <zephyr/logging/log.h>
#include <zmk/behavior.h>
#include <zmk/matrix.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/behavior.h>
#include <zmk/combo_pending.h>

#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)
#include <string.h>

#include <zmk/behavior_queue.h>
#include <zmk/hid.h>
#include <zmk/hold_tap_options.h>
#include <zmk/keymap.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
#include <zmk/key_actions.h>
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define ZMK_BHV_HOLD_TAP_MAX_HELD CONFIG_ZMK_BEHAVIOR_HOLD_TAP_MAX_HELD
#define ZMK_BHV_HOLD_TAP_MAX_CAPTURED_EVENTS CONFIG_ZMK_BEHAVIOR_HOLD_TAP_MAX_CAPTURED_EVENTS

// increase if you have keyboard with more keys.
#define ZMK_BHV_HOLD_TAP_POSITION_NOT_USED 9999

enum flavor {
    FLAVOR_HOLD_PREFERRED,
    FLAVOR_BALANCED,
    FLAVOR_TAP_PREFERRED,
    FLAVOR_TAP_UNLESS_INTERRUPTED,
};

enum status {
    STATUS_UNDECIDED,
    STATUS_TAP,
    STATUS_HOLD_INTERRUPT,
    STATUS_HOLD_TIMER,
};

enum decision_moment {
    HT_KEY_DOWN,
    HT_KEY_UP,
    HT_OTHER_KEY_DOWN,
    HT_OTHER_KEY_UP,
    HT_TIMER_EVENT,
    HT_QUICK_TAP,
    HT_QUEUE_FULL,
    HT_INTERRUPT_TAP,
    HT_CHORDAL_TAP,
    HT_STACKED_TAP,
};

struct behavior_hold_tap_config {
    int tapping_term_ms;
    char *hold_behavior_dev;
    char *tap_behavior_dev;
    int quick_tap_ms;
    int require_prior_idle_ms;
    enum flavor flavor;
    bool hold_while_undecided;
    bool hold_while_undecided_linger;
    bool retro_tap;
    bool hold_trigger_on_release;
#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)
    // Take the options from the tables that change at runtime
    bool runtime_options;
#endif
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
    // Take the tap and the hold from the slot that the first parameter names
    bool key_actions;
#endif
    int32_t hold_trigger_key_positions_len;
    int32_t hold_trigger_key_positions[];
};

struct behavior_hold_tap_data {
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    struct behavior_parameter_metadata_set set;
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

// The settings and outputs of one press, copied at the press so a later change never reaches a
// key that is held
struct hold_tap_press {
    struct zmk_behavior_binding hold;
    struct zmk_behavior_binding tap;
    int32_t tapping_term_ms;
    int32_t quick_tap_ms;
    int32_t require_prior_idle_ms;
    enum flavor flavor;
    bool hold_while_undecided;
    bool hold_while_undecided_linger;
    bool retro_tap;
    bool hold_trigger_on_release;
    // Points into the devicetree config, which never changes
    const int32_t *hold_trigger_key_positions;
    int32_t hold_trigger_key_positions_len;
#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)
    // The press follows the options that change at runtime
    bool runtime;
    // Chordal Hold is on and the key has a hand
    bool chordal;
    // Speculative Hold is on and the key can use it
    bool speculative;
    // Retro Tapping is on and the hold is a modifier or a layer
    bool retro;
    uint8_t hold_class;
    uint8_t hand;
    uint16_t flow_ms;
#endif
};

// this data is specific for each hold-tap
struct active_hold_tap {
    int32_t position;
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
    uint8_t source;
#endif
    int64_t timestamp;
    enum status status;
    struct hold_tap_press press;
    struct k_work_delayable work;
    bool work_is_cancelled;

    // initialized to -1, which is to be interpreted as "no other key has been pressed yet"
    int32_t position_of_first_other_key_pressed;

#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)
    // Modifiers that are down in the report while the key is undecided, 0 for none
    zmk_mod_flags_t speculative_mods;
    // No other key was pressed since this key became the undecided one
    bool retro_eligible;
#endif
};

// The undecided hold tap is the hold tap that needs to be decided before
// other keypress events can be released. While the undecided_hold_tap is
// not NULL, most events are captured in captured_events.
// After the hold_tap is decided, it will stay in the active_hold_taps until
// its key-up has been processed and the delayed work is cleaned up.
struct active_hold_tap *undecided_hold_tap = NULL;
struct active_hold_tap active_hold_taps[ZMK_BHV_HOLD_TAP_MAX_HELD] = {};
// We capture most position_state_changed events and some modifiers_state_changed events.

enum captured_event_tag {
    ET_NONE,
    ET_POS_CHANGED,
    ET_CODE_CHANGED,
};

union captured_event_data {
    struct zmk_position_state_changed_event position;
    struct zmk_keycode_state_changed_event keycode;
};

struct captured_event {
    enum captured_event_tag tag;
    union captured_event_data data;
};

struct captured_event captured_events[ZMK_BHV_HOLD_TAP_MAX_CAPTURED_EVENTS] = {};

// Keep track of which key was tapped most recently for the standard, if it is a hold-tap
// a position, will be given, if not it will just be INT32_MIN
struct last_tapped {
    int32_t position;
    int64_t timestamp;
};

// Set time stamp to large negative number initially for test suites, but not
// int64 min since it will overflow if -1 is added
struct last_tapped last_tapped = {INT32_MIN, INT32_MIN};

static void store_last_tapped(int64_t timestamp) {
    if (timestamp > last_tapped.timestamp) {
        last_tapped.position = INT32_MIN;
        last_tapped.timestamp = timestamp;
    }
}

static void store_last_hold_tapped(struct active_hold_tap *hold_tap) {
    last_tapped.position = hold_tap->position;
    last_tapped.timestamp = hold_tap->timestamp;
}

#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)

static inline bool is_runtime(const struct active_hold_tap *hold_tap) {
    return hold_tap->press.runtime;
}

// The last tap that a quick tap can repeat
static struct {
    int32_t position;
    int64_t press_time;
    int64_t release_time;
    // Time of the first press of another key since the press of the tap
    int64_t first_other_press;
    // The tap is released and was short enough
    bool armed;
} quick_tap = {.position = INT32_MIN};

static bool is_runtime_quick_tap(const struct active_hold_tap *hold_tap) {
    const struct hold_tap_press *press = &hold_tap->press;

    // Typing right before the press gives the tap
    if (press->require_prior_idle_ms > 0 &&
        last_tapped.timestamp + press->require_prior_idle_ms > hold_tap->timestamp) {
        return true;
    }

    // A press soon after the release of the tap of this key repeats the tap, unless another key
    // was pressed in between. The result of a combo has the time of its first key, so its own
    // keys are not in between.
    return press->quick_tap_ms > 0 && quick_tap.armed && quick_tap.position == hold_tap->position &&
           quick_tap.first_other_press >= hold_tap->timestamp &&
           hold_tap->timestamp >= quick_tap.release_time &&
           hold_tap->timestamp - quick_tap.release_time <
               MIN(press->quick_tap_ms, press->tapping_term_ms);
}

// Remember the tap that is about to be pressed, for a quick tap after its release
static void mark_quick_tap(const struct active_hold_tap *hold_tap) {
    if (zmk_hold_tap_is_modifier_key(&hold_tap->press.tap)) {
        // A modifier is held on purpose, so it never repeats
        quick_tap.position = INT32_MIN;
        quick_tap.armed = false;
        return;
    }

    quick_tap.position = hold_tap->position;
    quick_tap.press_time = hold_tap->timestamp;
    quick_tap.first_other_press = INT64_MAX;
    quick_tap.armed = false;
}

static void note_quick_tap_release(const struct active_hold_tap *hold_tap, int64_t timestamp) {
    if (!hold_tap->press.runtime || hold_tap->status != STATUS_TAP ||
        quick_tap.position != hold_tap->position || quick_tap.armed) {
        return;
    }

    if (timestamp - quick_tap.press_time <= hold_tap->press.tapping_term_ms) {
        quick_tap.release_time = timestamp;
        quick_tap.armed = true;
    } else {
        // A key that was held down is no tap to repeat
        quick_tap.position = INT32_MIN;
    }
}

// The two latest key presses, for the flow term of Speculative Hold
static struct {
    int32_t position;
    int64_t timestamp;
} latest_press = {INT32_MIN, INT32_MIN}, second_press = {INT32_MIN, INT32_MIN};

// Take note of a key press, once for every time it passes the listener
static void runtime_note_press(const struct zmk_position_state_changed *ev) {
    if (!ev->state) {
        return;
    }

    bool is_latest =
        ev->position == latest_press.position && ev->timestamp == latest_press.timestamp;
    bool is_second =
        ev->position == second_press.position && ev->timestamp == second_press.timestamp;

    // A replayed press is known already
    if (!is_latest && !is_second) {
        if (ev->timestamp >= latest_press.timestamp) {
            second_press = latest_press;
            latest_press.position = ev->position;
            latest_press.timestamp = ev->timestamp;
        } else if (ev->timestamp > second_press.timestamp) {
            second_press.position = ev->position;
            second_press.timestamp = ev->timestamp;
        }
    }

    if (ev->position != quick_tap.position && ev->timestamp >= quick_tap.press_time) {
        quick_tap.first_other_press = MIN(quick_tap.first_other_press, ev->timestamp);
    }

    // A held key that another key is pressed under gives no retro tap
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_HELD; i++) {
        if (active_hold_taps[i].position != ev->position) {
            active_hold_taps[i].retro_eligible = false;
        }
    }
}

#else

static inline bool is_runtime(const struct active_hold_tap *hold_tap) { return false; }

static inline bool is_runtime_quick_tap(const struct active_hold_tap *hold_tap) { return false; }

static inline void mark_quick_tap(const struct active_hold_tap *hold_tap) {}

static inline void note_quick_tap_release(const struct active_hold_tap *hold_tap,
                                          int64_t timestamp) {}

static inline void runtime_note_press(const struct zmk_position_state_changed *ev) {}

#endif // IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)

static bool is_quick_tap(struct active_hold_tap *hold_tap) {
    if (is_runtime(hold_tap)) {
        return is_runtime_quick_tap(hold_tap);
    }

    if ((last_tapped.timestamp + hold_tap->press.require_prior_idle_ms) > hold_tap->timestamp) {
        return true;
    } else {
        return (last_tapped.position == hold_tap->position) &&
               (last_tapped.timestamp + hold_tap->press.quick_tap_ms) > hold_tap->timestamp;
    }
}

static int capture_event(struct captured_event *data) {
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_CAPTURED_EVENTS; i++) {
        if (captured_events[i].tag == ET_NONE) {
            captured_events[i] = *data;
            return 0;
        }
    }
    return -ENOMEM;
}

static bool have_captured_keydown_event(uint32_t position) {
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_CAPTURED_EVENTS; i++) {
        struct captured_event *ev = &captured_events[i];
        if (ev->tag == ET_NONE) {
            return false;
        }

        if (ev->tag != ET_POS_CHANGED) {
            continue;
        }

        if (ev->data.position.data.position == position && ev->data.position.data.state) {
            return true;
        }
    }
    return false;
}

const struct zmk_listener zmk_listener_behavior_hold_tap;

// Pass on a modifier release that was held back. Kept out of line, so its copy is not on the stack
// of every nested replay.
static __attribute__((noinline)) void
raise_captured_keycode_release(const struct zmk_keycode_state_changed_event *captured) {
    // Raise a copy, since a key that the drain makes undecided can capture into the place it has
    struct zmk_keycode_state_changed_event ev = *captured;

    // Type the replayed keys that wait for a combo while this modifier is still down
    zmk_combo_drain_pending();
    ZMK_EVENT_RAISE_AT(ev, behavior_hold_tap);
}

#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)
// Number of replays that run inside each other
static uint8_t running_replays;

static void runtime_settle_modifier_release(void);

// Kept out of line for the stack of a nested replay
static __attribute__((noinline)) void runtime_replay_starts(void) { running_replays++; }
static __attribute__((noinline)) void runtime_replay_ends(void) { running_replays--; }
#else
static inline void runtime_settle_modifier_release(void) {}
static inline void runtime_replay_starts(void) {}
static inline void runtime_replay_ends(void) {}
#endif // IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)

static void release_captured_events() {
    if (undecided_hold_tap != NULL) {
        return;
    }

    // We use a trick to prevent copying the captured_events array.
    //
    // Events for different mod-tap instances are separated by a NULL pointer.
    //
    // The first event popped will never be caught by the next active hold-tap
    // because to start capturing a mod-tap-key-down event must first completely
    // go through the events queue.
    //
    // Example of this release process;
    // [mt2_down, k1_down, k1_up, mt2_up, null, ...]
    //  ^
    // mt2_down position event isn't captured because no hold-tap is active.
    // mt2_down behavior event is handled, now we have an undecided hold-tap
    // [null, k1_down, k1_up, mt2_up, null, ...]
    //        ^
    // k1_down  is captured by the mt2 mod-tap
    // !note that searches for find_captured_keydown_event by the mt2 behavior will stop at the
    // first null encountered [mt1_down, null, k1_up, mt2_up, null, ...]
    //                  ^
    // k1_up event is captured by the new hold-tap:
    // [k1_down, k1_up, null, mt2_up, null, ...]
    //                        ^
    // mt2_up event is not captured but causes release of mt2 behavior
    // [k1_down, k1_up, null, null, null, ...]
    // now mt2 will start releasing it's own captured positions.
    runtime_replay_starts();
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_CAPTURED_EVENTS; i++) {
        struct captured_event *captured_event = &captured_events[i];
        enum captured_event_tag tag = captured_event->tag;

        if (tag == ET_NONE) {
            break;
        }

        captured_events[i].tag = ET_NONE;

        switch (tag) {
        case ET_CODE_CHANGED:
            LOG_DBG("Releasing mods changed event 0x%02X %s",
                    captured_event->data.keycode.data.keycode,
                    (captured_event->data.keycode.data.state ? "pressed" : "released"));
            if (captured_event->data.keycode.data.state) {
                ZMK_EVENT_RAISE_AT(captured_event->data.keycode, behavior_hold_tap);
            } else {
                raise_captured_keycode_release(&captured_event->data.keycode);
            }
            break;
        case ET_POS_CHANGED:
            LOG_DBG("Releasing key position event for position %d %s",
                    captured_event->data.position.data.position,
                    (captured_event->data.position.data.state ? "pressed" : "released"));
            ZMK_EVENT_RAISE_AT(captured_event->data.position, behavior_hold_tap);
            break;
        default:
            LOG_ERR("Unhandled captured event type");
            break;
        }

        runtime_settle_modifier_release();
    }
    runtime_replay_ends();
}

static struct active_hold_tap *find_hold_tap(uint32_t position) {
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_HELD; i++) {
        if (active_hold_taps[i].position == position) {
            return &active_hold_taps[i];
        }
    }
    return NULL;
}

#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)

// Replace the settings of the keymap file with the options of the key position. Kept out of line,
// so the options are not on the stack of a nested replay.
static __attribute__((noinline)) void
load_runtime_press(const struct zmk_behavior_binding_event *event, struct hold_tap_press *press) {
    struct zmk_hold_tap_options options;
    zmk_hold_tap_options_resolve(event->position, &options);

    switch (options.mode) {
    case ZMK_HOLD_TAP_MODE_HOLD_ON_OTHER_KEY:
        press->flavor = FLAVOR_HOLD_PREFERRED;
        break;
    case ZMK_HOLD_TAP_MODE_TIMEOUT_ONLY:
        press->flavor = FLAVOR_TAP_PREFERRED;
        break;
    default:
        press->flavor = FLAVOR_BALANCED;
        break;
    }

    press->tapping_term_ms = options.hold_ms;
    press->quick_tap_ms = options.quick_tap_ms;
    press->require_prior_idle_ms = options.prior_idle_ms;
    press->hold_while_undecided = false;
    press->hold_while_undecided_linger = false;
    press->retro_tap = false;
    press->hold_trigger_on_release = false;
    press->hold_trigger_key_positions_len = 0;
    press->hold_class = zmk_hold_tap_classify_hold(&press->hold);
    // The result of a combo has no hand
    press->hand = zmk_hold_tap_hand_of(event->position);
    press->chordal = options.chordal && press->hand != ZMK_HOLD_TAP_HAND_NONE;
    // Only a modifier can go down on trial, and a tap that is a modifier would get it as well
    press->speculative = options.speculative && press->hold_class == ZMK_HOLD_TAP_HOLD_MOD &&
                         !zmk_hold_tap_is_modifier_key(&press->tap);
    press->flow_ms = options.flow_ms;
    press->retro = options.retro && press->hold_class != ZMK_HOLD_TAP_HOLD_OTHER;
}

// Take the modifier of Speculative Hold out of the report again
static void take_back_speculation(struct active_hold_tap *hold_tap, bool send_report) {
    if (hold_tap->speculative_mods == 0) {
        return;
    }

    zmk_hid_unregister_mods(hold_tap->speculative_mods);
    hold_tap->speculative_mods = 0;

    if (send_report) {
        zmk_endpoints_send_report(HID_USAGE_KEY);
    }
}

// Take it back for a key that follows the options, if there is one
static inline void runtime_take_back(struct active_hold_tap *hold_tap, bool send_report) {
    if (hold_tap != NULL) {
        take_back_speculation(hold_tap, send_report);
    }
}

static inline void runtime_cancel_retro(struct active_hold_tap *hold_tap) {
    hold_tap->retro_eligible = false;
}

void zmk_hold_tap_take_back_speculation(void) { runtime_take_back(undecided_hold_tap, true); }

// Put the modifier of the hold into the report while the key is undecided, so a click or a scroll
// gets it at once. No event is raised, so sticky keys, key repeat, caps word and implicit
// modifiers see nothing of it.
static void grant_speculation(struct active_hold_tap *hold_tap) {
    const struct hold_tap_press *press = &hold_tap->press;

    hold_tap->speculative_mods = 0;

    if (!press->speculative || hold_tap->status != STATUS_UNDECIDED) {
        return;
    }

    // A step of a macro that is on its way would meet the modifier
    if (zmk_behavior_queue_is_busy()) {
        return;
    }

    zmk_mod_flags_t mods = zmk_hold_tap_modifier_flags(press->hold.param1);

    if (zmk_hid_get_explicit_mods() & mods) {
        return;
    }

    if ((uint32_t)hold_tap->position < ZMK_KEYMAP_LEN) {
        // Stay off when a later key waits behind this one, and while typing
        if (latest_press.position != hold_tap->position ||
            latest_press.timestamp != hold_tap->timestamp ||
            (press->flow_ms > 0 &&
             latest_press.timestamp - second_press.timestamp < press->flow_ms)) {
            return;
        }
    } else if (press->flow_ms > 0 && hold_tap->timestamp - last_tapped.timestamp < press->flow_ms) {
        // The result of a combo goes by the last typed key
        return;
    }

    zmk_hid_register_mods(mods);
    zmk_endpoints_send_report(HID_USAGE_KEY);
    hold_tap->speculative_mods = mods;
}

#else

static inline void runtime_take_back(struct active_hold_tap *hold_tap, bool send_report) {}

static inline void runtime_cancel_retro(struct active_hold_tap *hold_tap) {}

static inline void grant_speculation(struct active_hold_tap *hold_tap) {}

#endif // IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)

// Take the actions from a slot. Kept out of line, so they are not on the stack of a nested replay.
static __attribute__((noinline)) bool load_key_actions(uint32_t slot,
                                                       struct hold_tap_press *press) {
    struct zmk_key_actions key;
    if (zmk_key_actions_get(slot, &key) < 0) {
        return false;
    }

    press->tap = key.actions[ZMK_KEY_ACTIONS_TAP];
    press->hold = key.actions[ZMK_KEY_ACTIONS_HOLD];

    return true;
}

#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)

static inline bool is_key_actions(const struct behavior_hold_tap_config *cfg) {
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
    return cfg->key_actions;
#else
    return false;
#endif
}

// Copy what the press uses. False means that the key has nothing to do.
static bool load_press(const struct behavior_hold_tap_config *cfg,
                       const struct zmk_behavior_binding *binding,
                       const struct zmk_behavior_binding_event *event,
                       struct hold_tap_press *press) {
    // Set each field in place, since a whole value would be built on the stack first
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_LOCAL_IDS_IN_BINDINGS)
    press->hold.local_id = 0;
    press->tap.local_id = 0;
#endif
    press->hold.behavior_dev = cfg->hold_behavior_dev;
    press->hold.param1 = binding->param1;
    press->hold.param2 = 0;
    press->tap.behavior_dev = cfg->tap_behavior_dev;
    press->tap.param1 = binding->param2;
    press->tap.param2 = 0;
    press->tapping_term_ms = cfg->tapping_term_ms;
    press->quick_tap_ms = cfg->quick_tap_ms;
    press->require_prior_idle_ms = cfg->require_prior_idle_ms;
    press->flavor = cfg->flavor;
    press->hold_while_undecided = cfg->hold_while_undecided;
    press->hold_while_undecided_linger = cfg->hold_while_undecided_linger;
    press->retro_tap = cfg->retro_tap;
    press->hold_trigger_on_release = cfg->hold_trigger_on_release;
    press->hold_trigger_key_positions = cfg->hold_trigger_key_positions;
    press->hold_trigger_key_positions_len = cfg->hold_trigger_key_positions_len;

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
    if (cfg->key_actions && !load_key_actions(binding->param1, press)) {
        LOG_DBG("%d has an empty slot %d", event->position, binding->param1);
        return false;
    }
#endif

#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)
    press->runtime = cfg->runtime_options;
    if (press->runtime) {
        load_runtime_press(event, press);
    }
#endif

    return true;
}

// Take a free place for the press. The caller fills in its settings.
static struct active_hold_tap *store_hold_tap(struct zmk_behavior_binding_event *event) {
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_HELD; i++) {
        if (active_hold_taps[i].position != ZMK_BHV_HOLD_TAP_POSITION_NOT_USED) {
            continue;
        }
        active_hold_taps[i].position = event->position;
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        active_hold_taps[i].source = event->source;
#endif
        active_hold_taps[i].status = STATUS_UNDECIDED;
        active_hold_taps[i].timestamp = event->timestamp;
        active_hold_taps[i].position_of_first_other_key_pressed = -1;
        return &active_hold_taps[i];
    }
    return NULL;
}

static void clear_hold_tap(struct active_hold_tap *hold_tap) {
    hold_tap->position = ZMK_BHV_HOLD_TAP_POSITION_NOT_USED;
    hold_tap->status = STATUS_UNDECIDED;
    hold_tap->work_is_cancelled = false;
}

static void decide_balanced(struct active_hold_tap *hold_tap, enum decision_moment event) {
    switch (event) {
    case HT_KEY_UP:
        hold_tap->status = STATUS_TAP;
        return;
    case HT_OTHER_KEY_UP:
        hold_tap->status = STATUS_HOLD_INTERRUPT;
        return;
    case HT_TIMER_EVENT:
        hold_tap->status = STATUS_HOLD_TIMER;
        return;
    case HT_QUICK_TAP:
        hold_tap->status = STATUS_TAP;
        return;
    default:
        return;
    }
}

static void decide_tap_preferred(struct active_hold_tap *hold_tap, enum decision_moment event) {
    switch (event) {
    case HT_KEY_UP:
        hold_tap->status = STATUS_TAP;
        return;
    case HT_TIMER_EVENT:
        hold_tap->status = STATUS_HOLD_TIMER;
        return;
    case HT_QUICK_TAP:
        hold_tap->status = STATUS_TAP;
        return;
    default:
        return;
    }
}

static void decide_tap_unless_interrupted(struct active_hold_tap *hold_tap,
                                          enum decision_moment event) {
    switch (event) {
    case HT_KEY_UP:
        hold_tap->status = STATUS_TAP;
        return;
    case HT_OTHER_KEY_DOWN:
        hold_tap->status = STATUS_HOLD_INTERRUPT;
        return;
    case HT_TIMER_EVENT:
        hold_tap->status = STATUS_TAP;
        return;
    case HT_QUICK_TAP:
        hold_tap->status = STATUS_TAP;
        return;
    default:
        return;
    }
}

static void decide_hold_preferred(struct active_hold_tap *hold_tap, enum decision_moment event) {
    switch (event) {
    case HT_KEY_UP:
        hold_tap->status = STATUS_TAP;
        return;
    case HT_OTHER_KEY_DOWN:
        hold_tap->status = STATUS_HOLD_INTERRUPT;
        return;
    case HT_TIMER_EVENT:
        hold_tap->status = STATUS_HOLD_TIMER;
        return;
    case HT_QUICK_TAP:
        hold_tap->status = STATUS_TAP;
        return;
    default:
        return;
    }
}

static inline const char *flavor_str(enum flavor flavor) {
    switch (flavor) {
    case FLAVOR_HOLD_PREFERRED:
        return "hold-preferred";
    case FLAVOR_BALANCED:
        return "balanced";
    case FLAVOR_TAP_PREFERRED:
        return "tap-preferred";
    case FLAVOR_TAP_UNLESS_INTERRUPTED:
        return "tap-unless-interrupted";
    default:
        return "UNKNOWN FLAVOR";
    }
}

static inline const char *status_str(enum status status) {
    switch (status) {
    case STATUS_UNDECIDED:
        return "undecided";
    case STATUS_HOLD_TIMER:
        return "hold-timer";
    case STATUS_HOLD_INTERRUPT:
        return "hold-interrupt";
    case STATUS_TAP:
        return "tap";
    default:
        return "UNKNOWN STATUS";
    }
}

static inline const char *decision_moment_str(enum decision_moment decision_moment) {
    switch (decision_moment) {
    case HT_KEY_UP:
        return "key-up";
    case HT_OTHER_KEY_DOWN:
        return "other-key-down";
    case HT_OTHER_KEY_UP:
        return "other-key-up";
    case HT_QUICK_TAP:
        return "quick-tap";
    case HT_TIMER_EVENT:
        return "timer";
    case HT_QUEUE_FULL:
        return "queue-full";
    case HT_INTERRUPT_TAP:
        return "interrupt-tap";
    case HT_CHORDAL_TAP:
        return "chordal-tap";
    case HT_STACKED_TAP:
        return "stacked-tap";
    default:
        return "UNKNOWN STATUS";
    }
}

static int press_hold_binding(struct active_hold_tap *hold_tap) {
    struct zmk_behavior_binding_event event = {
        .position = hold_tap->position,
        .timestamp = hold_tap->timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = hold_tap->source,
#endif
    };

    return zmk_behavior_invoke_binding(&hold_tap->press.hold, event, true);
}

static int press_tap_binding(struct active_hold_tap *hold_tap) {
    struct zmk_behavior_binding_event event = {
        .position = hold_tap->position,
        .timestamp = hold_tap->timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = hold_tap->source,
#endif
    };

    store_last_hold_tapped(hold_tap);
    return zmk_behavior_invoke_binding(&hold_tap->press.tap, event, true);
}

static int release_hold_binding(struct active_hold_tap *hold_tap, int64_t timestamp) {
    struct zmk_behavior_binding_event event = {
        .position = hold_tap->position,
        .timestamp = timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = hold_tap->source,
#endif
    };

    return zmk_behavior_invoke_binding(&hold_tap->press.hold, event, false);
}

static int release_tap_binding(struct active_hold_tap *hold_tap, int64_t timestamp) {
    struct zmk_behavior_binding_event event = {
        .position = hold_tap->position,
        .timestamp = timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = hold_tap->source,
#endif
    };

    return zmk_behavior_invoke_binding(&hold_tap->press.tap, event, false);
}

static int press_binding(struct active_hold_tap *hold_tap) {
    if (hold_tap->press.retro_tap && hold_tap->status == STATUS_HOLD_TIMER) {
        return 0;
    }

    if (hold_tap->status == STATUS_HOLD_TIMER || hold_tap->status == STATUS_HOLD_INTERRUPT) {
        if (hold_tap->press.hold_while_undecided) {
            // the hold is already active, so we don't need to press it again
            return 0;
        } else {
            int ret = press_hold_binding(hold_tap);
            // The hold has the modifier down now, so the report stays as it is
            runtime_take_back(hold_tap, false);
            return ret;
        }
    } else {
        if (hold_tap->press.hold_while_undecided && !hold_tap->press.hold_while_undecided_linger) {
            // time to release the hold before pressing the tap
            release_hold_binding(hold_tap, hold_tap->timestamp);
        }
        if (is_runtime(hold_tap)) {
            runtime_take_back(hold_tap, true);
            mark_quick_tap(hold_tap);
        }
        return press_tap_binding(hold_tap);
    }
}

// Release the output with the time of the key release, so a sticky key counts from there
static int release_binding(struct active_hold_tap *hold_tap, int64_t timestamp) {
    if (hold_tap->press.retro_tap && hold_tap->status == STATUS_HOLD_TIMER) {
        return 0;
    }

    if (hold_tap->status == STATUS_HOLD_TIMER || hold_tap->status == STATUS_HOLD_INTERRUPT) {
        return release_hold_binding(hold_tap, timestamp);
    } else {
        return release_tap_binding(hold_tap, timestamp);
    }
}

static bool is_first_other_key_pressed_trigger_key(struct active_hold_tap *hold_tap) {
    for (int i = 0; i < hold_tap->press.hold_trigger_key_positions_len; i++) {
        if (hold_tap->press.hold_trigger_key_positions[i] ==
            hold_tap->position_of_first_other_key_pressed) {
            return true;
        }
    }
    return false;
}

// Force a tap decision if the positional conditions for a hold decision are not met.
static void decide_positional_hold(struct active_hold_tap *hold_tap) {
    // Only force a tap decision if the positional hold/tap feature is enabled.
    if (!(hold_tap->press.hold_trigger_key_positions_len > 0)) {
        return;
    }

    // Only force a tap decision if another key was pressed after
    // the hold/tap key.
    if (hold_tap->position_of_first_other_key_pressed == -1) {
        return;
    }

    // Only force a tap decision if the first other key to be pressed
    // (after the hold/tap key) is not one of the trigger keys.
    if (is_first_other_key_pressed_trigger_key(hold_tap)) {
        return;
    }

    // Since the positional key conditions have failed, force a TAP decision.
    hold_tap->status = STATUS_TAP;
}

static void decide_hold_tap(struct active_hold_tap *hold_tap,
                            enum decision_moment decision_moment) {
    if (hold_tap->status != STATUS_UNDECIDED) {
        return;
    }

    if (hold_tap != undecided_hold_tap) {
        LOG_DBG("ERROR found undecided tap hold that is not the active tap hold");
        return;
    }

    if (hold_tap->press.hold_while_undecided && decision_moment == HT_KEY_DOWN) {
        LOG_DBG("%d hold behavior pressed while undecided", hold_tap->position);
        press_hold_binding(hold_tap);
        return;
    }

    switch (decision_moment) {
    case HT_QUEUE_FULL:
        // Give the tap, so the held back keys go on and the next one has room
    case HT_INTERRUPT_TAP:
    case HT_CHORDAL_TAP:
    case HT_STACKED_TAP:
        hold_tap->status = STATUS_TAP;
        break;
    default:
        // If the hold-tap behavior is still undecided, attempt to decide it.
        switch (hold_tap->press.flavor) {
        case FLAVOR_HOLD_PREFERRED:
            decide_hold_preferred(hold_tap, decision_moment);
            break;
        case FLAVOR_BALANCED:
            decide_balanced(hold_tap, decision_moment);
            break;
        case FLAVOR_TAP_PREFERRED:
            decide_tap_preferred(hold_tap, decision_moment);
            break;
        case FLAVOR_TAP_UNLESS_INTERRUPTED:
            decide_tap_unless_interrupted(hold_tap, decision_moment);
            break;
        }
        break;
    }

    if (hold_tap->status == STATUS_UNDECIDED) {
        return;
    }

    decide_positional_hold(hold_tap);

    // Since the hold-tap has been decided, clean up undecided_hold_tap and
    // execute the decided behavior.
    LOG_DBG("%d decided %s (%s decision moment %s)", hold_tap->position,
            status_str(hold_tap->status), flavor_str(hold_tap->press.flavor),
            decision_moment_str(decision_moment));
    undecided_hold_tap = NULL;
    press_binding(hold_tap);
    release_captured_events();
}

#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)

static const struct behavior_driver_api behavior_hold_tap_driver_api;
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
static const struct behavior_driver_api behavior_key_actions_driver_api;
#endif

// The state of Chordal Hold belongs to the undecided key. It is static and used on the key thread
// only, so it is not on the stack of a nested replay.

// Number of keys that became the undecided key, to tell a key from a later one in the same place
static uint32_t admissions;

// Held back presses of the undecided key that can still become a combo, in press order
static struct zmk_combo_peek_key unresolved[ZMK_COMBO_PEEK_MAX_KEYS];
static uint8_t unresolved_count;
static bool unresolved_same_hand;
static int64_t unresolved_expires_at;
// Time of the last of these presses that was passed on as a key of its own
static int64_t unresolved_typed_at;

// Positions whose press became a combo, until their release
static uint32_t exempt[DIV_ROUND_UP(ZMK_KEYMAP_LEN, 32)];

// Time of the last chordal tap of each hand, for the keys stacked behind it
static int64_t chordal_tap_time[ZMK_HOLD_TAP_HAND_RIGHT + 1];

static inline int64_t deadline(const struct active_hold_tap *hold_tap) {
    return hold_tap->timestamp + hold_tap->press.tapping_term_ms;
}

// Whether the key is still the undecided one that the caller started with. A decision replays
// keys, which can release the key and put another one in its place.
static inline bool is_head(const struct active_hold_tap *hold_tap, uint32_t admission) {
    return undecided_hold_tap == hold_tap && admissions == admission;
}

static void runtime_admit(struct active_hold_tap *hold_tap) {
    admissions++;
    hold_tap->speculative_mods = 0;
    hold_tap->retro_eligible = hold_tap->press.runtime && hold_tap->press.retro;
    unresolved_count = 0;
    unresolved_same_hand = false;
    unresolved_typed_at = INT64_MIN;
    memset(exempt, 0, sizeof(exempt));
}

static bool same_hand(const struct active_hold_tap *hold_tap, uint32_t position) {
    enum zmk_hold_tap_hand hand = zmk_hold_tap_hand_of(position);

    return hand != ZMK_HOLD_TAP_HAND_NONE && hand == hold_tap->press.hand;
}

static bool is_dual_function(const struct zmk_behavior_binding *binding) {
    if (binding == NULL || binding->behavior_dev == NULL) {
        return false;
    }

    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    if (dev == NULL) {
        return false;
    }

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)
    if (dev->api == &behavior_key_actions_driver_api) {
        return true;
    }
#endif

    return dev->api == &behavior_hold_tap_driver_api;
}

// Whether a press of the binding counts as typing for the idle time of a combo. A plain modifier
// and a layer do not.
static bool is_typed_key(const struct zmk_behavior_binding *binding) {
    return binding != NULL && binding->behavior_dev != NULL &&
           zmk_hold_tap_classify_hold(binding) == ZMK_HOLD_TAP_HOLD_OTHER;
}

static void note_chordal_tap(uint8_t hand, int64_t timestamp) {
    chordal_tap_time[hand] = MAX(chordal_tap_time[hand], timestamp);
}

// A key that was held back by a key of its hand that became a chordal tap is a tap too, when it
// was pressed before the key that gave that tap
static bool is_stacked_chordal_tap(const struct active_hold_tap *hold_tap) {
    return hold_tap->press.chordal && hold_tap->status == STATUS_UNDECIDED &&
           hold_tap->timestamp < chordal_tap_time[hold_tap->press.hand] &&
           chordal_tap_time[hold_tap->press.hand] < deadline(hold_tap);
}

static void drop_unresolved(uint8_t count) {
    unresolved_count -= count;
    memmove(&unresolved[0], &unresolved[count], unresolved_count * sizeof(unresolved[0]));

    unresolved_same_hand = false;
    for (int i = 0; i < unresolved_count; i++) {
        if (same_hand(undecided_hold_tap, unresolved[i].position)) {
            unresolved_same_hand = true;
        }
    }
}

static void set_exempt(int32_t position, bool value) {
    if (position >= 0 && position < ZMK_KEYMAP_LEN) {
        WRITE_BIT(exempt[position / 32], position % 32, value);
    }
}

static bool is_exempt(int32_t position) {
    return position >= 0 && position < ZMK_KEYMAP_LEN &&
           (exempt[position / 32] & BIT(position % 32));
}

// Results of next_unresolved_moment that are no decision moment
#define UNRESOLVED_WAIT -1
#define UNRESOLVED_NEXT -2

// Give the first unresolved presses their role, as the combos will when the presses reach them,
// and get the decision moment that this is for the undecided key. UNRESOLVED_WAIT means that the
// rest can still become a combo, and UNRESOLVED_NEXT that the press decides nothing. Kept out of
// line, so nothing of it is on the stack when the decision replays keys.
static __attribute__((noinline)) int next_unresolved_moment(struct active_hold_tap *hold_tap,
                                                            int64_t now, bool flush) {
    struct zmk_combo_peek_result result;
    zmk_combo_peek(unresolved, unresolved_count, unresolved_typed_at, &result);

    // A window that ends at the hold time or later stays open, so the hold time decides
    if (!flush && result.pending &&
        (now < result.expires_at || result.expires_at >= deadline(hold_tap))) {
        unresolved_expires_at = result.expires_at;
        return UNRESOLVED_WAIT;
    }

    if (result.complete_len > 0) {
        // A combo fires for these presses, so none of them is a key of a hand
        for (int i = 0; i < result.complete_len; i++) {
            set_exempt(unresolved[i].position, true);
        }

        drop_unresolved(result.complete_len);
        return HT_OTHER_KEY_DOWN;
    }

    // The first press is a key of its own
    struct zmk_combo_peek_key front = unresolved[0];
    drop_unresolved(1);

    const struct zmk_behavior_binding *binding = zmk_keymap_peek_binding(front.position);
    bool is_dual = is_dual_function(binding);

    // A dual-function key waits undecided behind this key, so it types nothing yet
    if (!is_dual && is_typed_key(binding)) {
        unresolved_typed_at = MAX(unresolved_typed_at, front.timestamp);
    }

    if (!same_hand(hold_tap, front.position)) {
        return HT_OTHER_KEY_DOWN;
    }

    // A dual-function key of the same hand stacks behind this key
    if (is_dual) {
        return UNRESOLVED_NEXT;
    }

    note_chordal_tap(hold_tap->press.hand, front.timestamp);
    return HT_CHORDAL_TAP;
}

// The time and the mode of the classifier, kept off the stack. A nested call only comes after a
// decision, and nothing reads them after that.
static int64_t classify_now;
static bool classify_flush;

// Classify the unresolved presses, the first one first, until the rest can still become a combo.
// A release or a full list ends that wait with flush. True means that the key got decided.
static bool classify_unresolved(struct active_hold_tap *hold_tap, int64_t now, bool flush) {
    uint32_t admission = admissions;

    classify_now = now;
    classify_flush = flush;

    while (unresolved_count > 0) {
        int moment = next_unresolved_moment(hold_tap, classify_now, classify_flush);

        if (moment == UNRESOLVED_WAIT) {
            return false;
        }

        if (moment == UNRESOLVED_NEXT) {
            continue;
        }

        decide_hold_tap(hold_tap, moment);

        // Touch nothing after a decision, since the replay can have made another key undecided
        if (!is_head(hold_tap, admission)) {
            return true;
        }
    }

    return false;
}

// End a combo window that closed at the given time or before. True means that the key got decided.
static inline __attribute__((always_inline)) bool settle_window(struct active_hold_tap *hold_tap,
                                                                int64_t timestamp) {
    if (unresolved_count == 0 || unresolved_expires_at > timestamp ||
        unresolved_expires_at >= deadline(hold_tap)) {
        return false;
    }

    return classify_unresolved(hold_tap, timestamp, false);
}

// End the open combo windows at the release of the undecided key itself, whose timer stays off
static inline __attribute__((always_inline)) void
flush_before_release(struct active_hold_tap *hold_tap, int64_t timestamp) {
    if (unresolved_count > 0) {
        classify_unresolved(hold_tap, timestamp, true);
    }
}

// Wake the undecided key at the end of an open combo window, else at its hold time
static void arm_timer(struct active_hold_tap *hold_tap) {
    int64_t wake_at = deadline(hold_tap);

    if (unresolved_count > 0 && unresolved_expires_at < wake_at) {
        wake_at = unresolved_expires_at;
    }

    k_work_reschedule(&hold_tap->work, K_MSEC(MAX(wake_at - k_uptime_get(), 0)));
}

static void chordal_other_key_down(struct active_hold_tap *hold_tap,
                                   const struct zmk_position_state_changed *ev) {
    uint32_t admission = admissions;

    if (unresolved_count == ARRAY_SIZE(unresolved) &&
        classify_unresolved(hold_tap, ev->timestamp, true)) {
        return;
    }

    bool is_same_hand = same_hand(hold_tap, ev->position);

    if (!is_same_hand && !unresolved_same_hand) {
        // Whatever its role turns out to be, the mode treats it the same
        decide_hold_tap(hold_tap, HT_OTHER_KEY_DOWN);
        if (!is_head(hold_tap, admission)) {
            return;
        }
    }

    unresolved[unresolved_count].position = ev->position;
    unresolved[unresolved_count].timestamp = ev->timestamp;
    unresolved_count++;
    unresolved_same_hand |= is_same_hand;

    if (!classify_unresolved(hold_tap, ev->timestamp, false)) {
        arm_timer(hold_tap);
    }
}

// Classify every unresolved press at a release, which ends every combo that is still possible, as
// the combos do. A key that is still undecided waits for its hold time then. True means that the
// key got decided.
static inline __attribute__((always_inline)) bool flush_unresolved(struct active_hold_tap *hold_tap,
                                                                   int64_t timestamp) {
    if (unresolved_count == 0) {
        return false;
    }

    if (classify_unresolved(hold_tap, timestamp, true)) {
        return true;
    }

    arm_timer(hold_tap);

    return false;
}

static void chordal_other_key_up(struct active_hold_tap *hold_tap,
                                 const struct zmk_position_state_changed *ev) {
    if (flush_unresolved(hold_tap, ev->timestamp)) {
        return;
    }

    // The release of a key that became a combo is no key of a hand, and its next press is one
    bool was_exempt = is_exempt(ev->position);
    set_exempt(ev->position, false);

    if (same_hand(hold_tap, ev->position) && !was_exempt) {
        note_chordal_tap(hold_tap->press.hand, ev->timestamp);
        decide_hold_tap(hold_tap, HT_CHORDAL_TAP);
        return;
    }

    decide_hold_tap(hold_tap, HT_OTHER_KEY_UP);
}

// Decide on another key whose event was just held back, before the hold time
static void runtime_other_key(struct active_hold_tap *hold_tap,
                              const struct zmk_position_state_changed *ev) {
    if (ev->state && hold_tap->press.hold_class == ZMK_HOLD_TAP_HOLD_OTHER) {
        // Only a modifier or a layer can wait for the other key
        decide_hold_tap(hold_tap, HT_INTERRUPT_TAP);
        return;
    }

    if (!hold_tap->press.chordal) {
        decide_hold_tap(hold_tap, ev->state ? HT_OTHER_KEY_DOWN : HT_OTHER_KEY_UP);
        return;
    }

    if (ev->state) {
        chordal_other_key_down(hold_tap, ev);
    } else {
        chordal_other_key_up(hold_tap, ev);
    }
}

// A modifier release that a key held back during a replay, and that still has to end the combos of
// that key
static struct {
    bool waits;
    uint32_t admission;
    int64_t timestamp;
} modifier_release;

// End the open combos at a modifier release that was just held back, since the replay types the
// keys that wait for a combo before that release. The hold time decides when the release came after
// it. Kept out of line for the stack of a nested replay.
static __attribute__((noinline)) void runtime_modifier_released(struct active_hold_tap *hold_tap,
                                                                int64_t timestamp) {
    if (unresolved_count == 0 || !is_runtime(hold_tap) || timestamp > deadline(hold_tap)) {
        return;
    }

    if (running_replays == 0) {
        flush_unresolved(hold_tap, timestamp);
        return;
    }

    // Leave it to the replay that raised the release, since a decision in here would put the whole
    // way of the release through the keymap on the stack of the next replay
    modifier_release.waits = true;
    modifier_release.admission = admissions;
    modifier_release.timestamp = timestamp;
}

// End the open combos for a modifier release that the last replayed event brought
static __attribute__((noinline)) void runtime_settle_modifier_release(void) {
    if (!modifier_release.waits) {
        return;
    }

    modifier_release.waits = false;

    if (undecided_hold_tap != NULL && admissions == modifier_release.admission) {
        flush_unresolved(undecided_hold_tap, modifier_release.timestamp);
    }
}

// Whether the release of a key that was held past its hold time gives its tap after the hold. The
// hold was pressed at the hold time, so a click with it works. Kept out of line for the stack of
// a nested replay.
static __attribute__((noinline)) bool is_retro_tap_due(const struct active_hold_tap *hold_tap) {
    if (!is_runtime(hold_tap) || hold_tap->status != STATUS_HOLD_TIMER ||
        !hold_tap->retro_eligible) {
        return false;
    }

    // A touchpad that was used since the press had the hold, also when the press waited in the
    // queue. The difference of the wrapping times is right as long as both are younger than
    // 49 days.
    uint32_t now = k_uptime_get_32();
    uint32_t last_use = (uint32_t)atomic_get(&zmk_hold_tap_pointer_use_time);

    return (uint32_t)(now - last_use) > (uint32_t)(now - (uint32_t)hold_tap->timestamp);
}

// Release the hold and tap the tap, with the time of the key release. No quick tap follows it.
// Kept out of line, so its event is not on the stack of a nested replay.
static __attribute__((noinline)) void retro_tap(struct active_hold_tap *hold_tap,
                                                int64_t timestamp) {
    LOG_DBG("%d retro tap after the hold", hold_tap->position);
    release_hold_binding(hold_tap, timestamp);

    struct zmk_behavior_binding_event event = {
        .position = hold_tap->position,
        .timestamp = timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = hold_tap->source,
#endif
    };

    zmk_behavior_invoke_binding(&hold_tap->press.tap, event, true);
    zmk_behavior_invoke_binding(&hold_tap->press.tap, event, false);
}

// Run the timer of a key that follows the options. False means that the timer was set again.
static bool runtime_timer_due(struct active_hold_tap *hold_tap) {
    if (!is_runtime(hold_tap) || hold_tap != undecided_hold_tap) {
        return true;
    }

    if (settle_window(hold_tap, k_uptime_get())) {
        return false;
    }

    if (k_uptime_get() < deadline(hold_tap)) {
        LOG_DBG("%d waits on after a combo window", hold_tap->position);
        arm_timer(hold_tap);
        return false;
    }

    return true;
}

#else

static inline void runtime_admit(struct active_hold_tap *hold_tap) {}

static inline bool is_stacked_chordal_tap(const struct active_hold_tap *hold_tap) { return false; }

static inline bool settle_window(struct active_hold_tap *hold_tap, int64_t timestamp) {
    return false;
}

static inline void runtime_modifier_released(struct active_hold_tap *hold_tap, int64_t timestamp) {}

static inline void flush_before_release(struct active_hold_tap *hold_tap, int64_t timestamp) {}

static inline void runtime_other_key(struct active_hold_tap *hold_tap,
                                     const struct zmk_position_state_changed *ev) {}

static inline bool runtime_timer_due(struct active_hold_tap *hold_tap) { return true; }

static inline bool is_retro_tap_due(const struct active_hold_tap *hold_tap) { return false; }

static inline void retro_tap(struct active_hold_tap *hold_tap, int64_t timestamp) {}

#endif // IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)

static void decide_retro_tap(struct active_hold_tap *hold_tap, int64_t timestamp) {
    if (!hold_tap->press.retro_tap) {
        return;
    }
    if (hold_tap->status == STATUS_HOLD_TIMER) {
        release_binding(hold_tap, timestamp);
        LOG_DBG("%d retro tap", hold_tap->position);
        hold_tap->status = STATUS_TAP;
        press_binding(hold_tap);
        return;
    }
}

static void update_hold_status_for_retro_tap(uint32_t ignore_position) {
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_HELD; i++) {
        struct active_hold_tap *hold_tap = &active_hold_taps[i];
        if (hold_tap->position == ignore_position ||
            hold_tap->position == ZMK_BHV_HOLD_TAP_POSITION_NOT_USED ||
            hold_tap->press.retro_tap == false) {
            continue;
        }
        if (hold_tap->status == STATUS_HOLD_TIMER) {
            LOG_DBG("Update hold tap %d status to hold-interrupt", hold_tap->position);
            hold_tap->status = STATUS_HOLD_INTERRUPT;
            press_binding(hold_tap);
        }
    }
}

// Press and release the tap of a key that got no place in the list of held keys, so the key is
// not lost and nothing stays down. Kept out of line, so its copy is on the stack only here.
static __attribute__((noinline)) void tap_at_once(const struct behavior_hold_tap_config *cfg,
                                                  const struct zmk_behavior_binding *binding,
                                                  const struct zmk_behavior_binding_event *event) {
    struct hold_tap_press press;
    if (!load_press(cfg, binding, event, &press)) {
        return;
    }

    last_tapped.position = event->position;
    last_tapped.timestamp = event->timestamp;
    zmk_behavior_invoke_binding(&press.tap, *event, true);
    zmk_behavior_invoke_binding(&press.tap, *event, false);
}

static int on_hold_tap_binding_pressed(struct zmk_behavior_binding *binding,
                                       struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct behavior_hold_tap_config *cfg = dev->config;

    if (undecided_hold_tap != NULL) {
        LOG_DBG("ERROR another hold-tap behavior is undecided.");
        // if this happens, make sure the behavior events occur AFTER other position events.
        return ZMK_BEHAVIOR_OPAQUE;
    }

    struct active_hold_tap *hold_tap = store_hold_tap(&event);

    if (hold_tap == NULL) {
        LOG_ERR("unable to store hold-tap info, did you press more than %d hold-taps?",
                ZMK_BHV_HOLD_TAP_MAX_HELD);
        tap_at_once(cfg, binding, &event);
        return ZMK_BEHAVIOR_OPAQUE;
    }

    // Fill the place itself, since a copy on the stack would deepen every nested replay
    if (!load_press(cfg, binding, &event, &hold_tap->press)) {
        clear_hold_tap(hold_tap);
        return ZMK_BEHAVIOR_OPAQUE;
    }

    LOG_DBG("%d new undecided hold_tap", event.position);
    undecided_hold_tap = hold_tap;
    runtime_admit(hold_tap);

    if (is_quick_tap(hold_tap)) {
        decide_hold_tap(hold_tap, HT_QUICK_TAP);
    }

    if (is_runtime(hold_tap) && is_stacked_chordal_tap(hold_tap)) {
        decide_hold_tap(hold_tap, HT_STACKED_TAP);
    }

    if (is_runtime(hold_tap)) {
        grant_speculation(hold_tap);
    }

    decide_hold_tap(hold_tap, HT_KEY_DOWN);

    // if this behavior was queued we have to adjust the timer to only
    // wait for the remaining time.
    int32_t tapping_term_ms_left =
        (hold_tap->timestamp + hold_tap->press.tapping_term_ms) - k_uptime_get();
    k_work_schedule(&hold_tap->work, K_MSEC(tapping_term_ms_left));

    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_hold_tap_binding_released(struct zmk_behavior_binding *binding,
                                        struct zmk_behavior_binding_event event) {
    struct active_hold_tap *hold_tap = find_hold_tap(event.position);
    if (hold_tap == NULL) {
        const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
        if (is_key_actions(dev->config)) {
            LOG_DBG("%d had an empty slot at its press", event.position);
            return ZMK_BEHAVIOR_OPAQUE;
        }

        LOG_ERR("ACTIVE_HOLD_TAP_CLEANED_UP_TOO_EARLY");
        return ZMK_BEHAVIOR_OPAQUE;
    }

    bool was_undecided = hold_tap->status == STATUS_UNDECIDED;

    // If these events were queued, the timer event may be queued too late or not at all.
    // We insert a timer event before the TH_KEY_UP event to verify.
    int work_cancel_result = k_work_cancel_delayable(&hold_tap->work);
    if (was_undecided && is_runtime(hold_tap)) {
        // End a combo window that closed before this release. The timer stays off.
        settle_window(hold_tap, event.timestamp);
    }

    if (event.timestamp > (hold_tap->timestamp + hold_tap->press.tapping_term_ms)) {
        decide_hold_tap(hold_tap, HT_TIMER_EVENT);
    } else if (hold_tap->status == STATUS_UNDECIDED && is_runtime(hold_tap)) {
        // This release ends the open combos too, so the keys that wait for them get their role
        flush_before_release(hold_tap, event.timestamp);
    }

    decide_hold_tap(hold_tap, HT_KEY_UP);

    if (was_undecided) {
        // Type the replayed keys that wait for a combo while the output of this key is still down
        zmk_combo_drain_pending();
    }

    decide_retro_tap(hold_tap, event.timestamp);

    if (is_retro_tap_due(hold_tap)) {
        retro_tap(hold_tap, event.timestamp);
    } else {
        release_binding(hold_tap, event.timestamp);
        note_quick_tap_release(hold_tap, event.timestamp);
    }

    if (hold_tap->press.hold_while_undecided && hold_tap->press.hold_while_undecided_linger) {
        release_hold_binding(hold_tap, event.timestamp);
    }

    if (work_cancel_result == -EINPROGRESS) {
        // let the timer handler clean up
        // if we'd clear now, the timer may call back for an uninitialized active_hold_tap.
        LOG_DBG("%d hold-tap timer work in event queue", event.position);
        hold_tap->work_is_cancelled = true;
    } else {
        LOG_DBG("%d cleaning up hold-tap", event.position);
        clear_hold_tap(hold_tap);
    }

    return ZMK_BEHAVIOR_OPAQUE;
}

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
static int hold_tap_parameter_metadata(const struct device *hold_tap,
                                       struct behavior_parameter_metadata *param_metadata) {
    const struct behavior_hold_tap_config *cfg = hold_tap->config;
    struct behavior_hold_tap_data *data = hold_tap->data;
    int err;
    struct behavior_parameter_metadata child_meta;

    err = behavior_get_parameter_metadata(zmk_behavior_get_binding(cfg->hold_behavior_dev),
                                          &child_meta);
    if (err < 0) {
        LOG_WRN("Failed to get the hold behavior parameter: %d", err);
        return err;
    }

    if (child_meta.sets_len > 0) {
        data->set.param1_values = child_meta.sets[0].param1_values;
        data->set.param1_values_len = child_meta.sets[0].param1_values_len;
    }

    err = behavior_get_parameter_metadata(zmk_behavior_get_binding(cfg->tap_behavior_dev),
                                          &child_meta);
    if (err < 0) {
        LOG_WRN("Failed to get the tap behavior parameter: %d", err);
        return err;
    }

    if (child_meta.sets_len > 0) {
        data->set.param2_values = child_meta.sets[0].param1_values;
        data->set.param2_values_len = child_meta.sets[0].param1_values_len;
    }

    param_metadata->sets = &data->set;
    param_metadata->sets_len = 1;

    return 0;
}

#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

static const struct behavior_driver_api behavior_hold_tap_driver_api = {
    .binding_pressed = on_hold_tap_binding_pressed,
    .binding_released = on_hold_tap_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = hold_tap_parameter_metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

static int position_state_changed_listener(const zmk_event_t *eh) {
    struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    runtime_note_press(ev);
    update_hold_status_for_retro_tap(ev->position);

    if (undecided_hold_tap == NULL) {
        LOG_DBG("%d bubble (no undecided hold_tap active)", ev->position);
        return ZMK_EV_EVENT_BUBBLE;
    }

    // Handle the event against each key that a replay leaves undecided. Every round but the last
    // decides a key that is still held, so the list of held keys bounds them.
    for (int attempt = 0; attempt <= ZMK_BHV_HOLD_TAP_MAX_HELD; attempt++) {
        if (undecided_hold_tap == NULL) {
            return ZMK_EV_EVENT_BUBBLE;
        }

        // Store the position of pressed key for positional hold-tap purposes. A key that a replay
        // left undecided gets the event as its first other key too.
        if ((undecided_hold_tap->press.hold_trigger_on_release !=
             ev->state) // key has been pressed and hold_trigger_on_release is not set, or key
                        // has been released and hold_trigger_on_release is set
            && (undecided_hold_tap->position_of_first_other_key_pressed ==
                -1) // no other key has been pressed yet
        ) {
            undecided_hold_tap->position_of_first_other_key_pressed = ev->position;
        }

        if (undecided_hold_tap->position == ev->position) {
            if (ev->state) { // keydown
                LOG_ERR("hold-tap listener should be called before before most other listeners!");
                return ZMK_EV_EVENT_BUBBLE;
            } else { // keyup
                LOG_DBG("%d bubble undecided hold-tap keyrelease event",
                        undecided_hold_tap->position);
                return ZMK_EV_EVENT_BUBBLE;
            }
        }

        if (ev->state) {
            // Count this press also against a key that an earlier round made the undecided one
            runtime_cancel_retro(undecided_hold_tap);
        }

        // End a combo window that closed before this event, as its timer would have
        if (is_runtime(undecided_hold_tap) && settle_window(undecided_hold_tap, ev->timestamp)) {
            continue;
        }

        // If these events were queued, the timer event may be queued too late or not at all.
        // We make a timer decision before the other key events are handled if the timer would
        // have run out.
        if (ev->timestamp >
            (undecided_hold_tap->timestamp + undecided_hold_tap->press.tapping_term_ms)) {
            decide_hold_tap(undecided_hold_tap, HT_TIMER_EVENT);
            if (ev->state) {
                // Start the hold of a retro-tap key that was just decided, since this press is
                // its other key
                update_hold_status_for_retro_tap(ev->position);
            }
            continue;
        }

        if (!ev->state && !have_captured_keydown_event(ev->position)) {
            // no keydown event has been captured, let it bubble.
            // we'll catch modifiers later in modifier_state_changed_listener
            LOG_DBG("%d bubbling %d %s event", undecided_hold_tap->position, ev->position,
                    ev->state ? "down" : "up");
            return ZMK_EV_EVENT_BUBBLE;
        }

        LOG_DBG("%d capturing %d %s event", undecided_hold_tap->position, ev->position,
                ev->state ? "down" : "up");
        struct captured_event capture = {
            .tag = ET_POS_CHANGED,
            .data = {.position = copy_raised_zmk_position_state_changed(ev)},
        };
        if (capture_event(&capture) == 0) {
            if (is_runtime(undecided_hold_tap)) {
                runtime_other_key(undecided_hold_tap, ev);
            } else {
                decide_hold_tap(undecided_hold_tap,
                                ev->state ? HT_OTHER_KEY_DOWN : HT_OTHER_KEY_UP);
            }
            return ZMK_EV_EVENT_CAPTURED;
        }

        LOG_WRN("%d has no room to hold back position %d", undecided_hold_tap->position,
                ev->position);
        decide_hold_tap(undecided_hold_tap, HT_QUEUE_FULL);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

static int keycode_state_changed_listener(const zmk_event_t *eh) {
    // we want to catch layer-up events too... how?
    struct zmk_keycode_state_changed *ev = as_zmk_keycode_state_changed(eh);

    if (ev->state && !is_mod(ev->usage_page, ev->keycode)) {
        store_last_tapped(ev->timestamp);
        // A key that something else than the user types must not get the modifier of
        // Speculative Hold
        runtime_take_back(undecided_hold_tap, true);
    }

    if (undecided_hold_tap == NULL) {
        // LOG_DBG("0x%02X bubble (no undecided hold_tap active)", ev->keycode);
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (!is_mod(ev->usage_page, ev->keycode)) {
        // LOG_DBG("0x%02X bubble (not a mod)", ev->keycode);
        return ZMK_EV_EVENT_BUBBLE;
    }

    for (int attempt = 0; attempt <= ZMK_BHV_HOLD_TAP_MAX_HELD; attempt++) {
        if (attempt > 0 && !ev->state) {
            // Type the keys that the full queue replayed and that wait for a combo, while this
            // modifier is still down. One of them can be a hold-tap that holds the release back.
            zmk_combo_drain_pending();
        }

        if (undecided_hold_tap == NULL) {
            return ZMK_EV_EVENT_BUBBLE;
        }

        // hold-while-undecided can produce a mod, but we don't want to capture it.
        if (undecided_hold_tap->press.hold_while_undecided &&
            undecided_hold_tap->status == STATUS_UNDECIDED) {
            return ZMK_EV_EVENT_BUBBLE;
        }

        // only key-up events will bubble through position_state_changed_listener
        // if a undecided_hold_tap is active.
        LOG_DBG("%d capturing 0x%02X %s event", undecided_hold_tap->position, ev->keycode,
                ev->state ? "down" : "up");
        struct captured_event capture = {
            .tag = ET_CODE_CHANGED, .data = {.keycode = copy_raised_zmk_keycode_state_changed(ev)}};
        if (capture_event(&capture) == 0) {
            if (!ev->state) {
                // This can decide the key and pass on the release, so do nothing after it
                runtime_modifier_released(undecided_hold_tap, ev->timestamp);
            }

            return ZMK_EV_EVENT_CAPTURED;
        }

        LOG_WRN("%d has no room to hold back 0x%02X", undecided_hold_tap->position, ev->keycode);
        decide_hold_tap(undecided_hold_tap, HT_QUEUE_FULL);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

int behavior_hold_tap_listener(const zmk_event_t *eh) {
    if (as_zmk_position_state_changed(eh) != NULL) {
        return position_state_changed_listener(eh);
    } else if (as_zmk_keycode_state_changed(eh) != NULL) {
        return keycode_state_changed_listener(eh);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(behavior_hold_tap, behavior_hold_tap_listener);
ZMK_SUBSCRIPTION(behavior_hold_tap, zmk_position_state_changed);
// this should be modifiers_state_changed, but unfrotunately that's not implemented yet.
ZMK_SUBSCRIPTION(behavior_hold_tap, zmk_keycode_state_changed);

void behavior_hold_tap_timer_work_handler(struct k_work *item) {
    struct k_work_delayable *d_work = k_work_delayable_from_work(item);
    struct active_hold_tap *hold_tap = CONTAINER_OF(d_work, struct active_hold_tap, work);

    if (hold_tap->work_is_cancelled) {
        clear_hold_tap(hold_tap);
    } else if (runtime_timer_due(hold_tap)) {
        decide_hold_tap(hold_tap, HT_TIMER_EVENT);
    }
}

static int behavior_hold_tap_init(const struct device *dev) {
    static bool init_first_run = true;

    if (init_first_run) {
        for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_HELD; i++) {
            k_work_init_delayable(&active_hold_taps[i].work, behavior_hold_tap_timer_work_handler);
            active_hold_taps[i].position = ZMK_BHV_HOLD_TAP_POSITION_NOT_USED;
        }
    }
    init_first_run = false;
    return 0;
}

#if IS_ENABLED(CONFIG_ZMK_HOLD_TAP_RUNTIME)
#define RUNTIME_OPTIONS(n) .runtime_options = DT_INST_PROP(n, runtime_options),
#else
#define RUNTIME_OPTIONS(n)
#endif

#define KP_INST(n)                                                                                 \
    static const struct behavior_hold_tap_config behavior_hold_tap_config_##n = {                  \
        .tapping_term_ms = DT_INST_PROP(n, tapping_term_ms),                                       \
        .hold_behavior_dev = DEVICE_DT_NAME(DT_INST_PHANDLE_BY_IDX(n, bindings, 0)),               \
        .tap_behavior_dev = DEVICE_DT_NAME(DT_INST_PHANDLE_BY_IDX(n, bindings, 1)),                \
        .quick_tap_ms = DT_INST_PROP(n, quick_tap_ms),                                             \
        .require_prior_idle_ms = DT_INST_PROP(n, global_quick_tap)                                 \
                                     ? DT_INST_PROP(n, quick_tap_ms)                               \
                                     : DT_INST_PROP(n, require_prior_idle_ms),                     \
        .flavor = DT_ENUM_IDX(DT_DRV_INST(n), flavor),                                             \
        .hold_while_undecided = DT_INST_PROP(n, hold_while_undecided),                             \
        .hold_while_undecided_linger = DT_INST_PROP(n, hold_while_undecided_linger),               \
        .retro_tap = DT_INST_PROP(n, retro_tap),                                                   \
        .hold_trigger_on_release = DT_INST_PROP(n, hold_trigger_on_release),                       \
        .hold_trigger_key_positions = DT_INST_PROP(n, hold_trigger_key_positions),                 \
        .hold_trigger_key_positions_len = DT_INST_PROP_LEN(n, hold_trigger_key_positions),         \
        RUNTIME_OPTIONS(n)};                                                                       \
    static struct behavior_hold_tap_data behavior_hold_tap_data_##n = {};                          \
    BEHAVIOR_DT_INST_DEFINE(n, behavior_hold_tap_init, NULL, &behavior_hold_tap_data_##n,          \
                            &behavior_hold_tap_config_##n, POST_KERNEL,                            \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_hold_tap_driver_api);

DT_INST_FOREACH_STATUS_OKAY(KP_INST)

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)

#define KEY_ACTIONS_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zmk_behavior_key_actions)

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(zmk_behavior_key_actions) == 1,
             "All dual-function keys share one behavior");

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

static const struct behavior_parameter_value_metadata key_actions_param1_values[] = {
    {
        .display_name = "Slot",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_RANGE,
        .range = {.min = 0, .max = CONFIG_ZMK_KEY_ACTIONS_SLOTS - 1},
    },
};

static const struct behavior_parameter_metadata_set key_actions_metadata_set = {
    .param1_values = key_actions_param1_values,
    .param1_values_len = ARRAY_SIZE(key_actions_param1_values),
};

static const struct behavior_parameter_metadata key_actions_metadata = {
    .sets = &key_actions_metadata_set,
    .sets_len = 1,
};

#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

static const struct behavior_driver_api behavior_key_actions_driver_api = {
    .binding_pressed = on_hold_tap_binding_pressed,
    .binding_released = on_hold_tap_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .parameter_metadata = &key_actions_metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

// The slot gives the actions and the options that change at runtime give the rest
static const struct behavior_hold_tap_config behavior_key_actions_config = {
    .runtime_options = true,
    .key_actions = true,
};

BEHAVIOR_DT_DEFINE(KEY_ACTIONS_NODE, behavior_hold_tap_init, NULL, NULL,
                   &behavior_key_actions_config, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                   &behavior_key_actions_driver_api);

#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_KEY_ACTIONS)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
