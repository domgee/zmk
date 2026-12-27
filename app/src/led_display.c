/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <zmk/activity.h>
#include <zmk/battery.h>
#include <zmk/combo_pending.h>
#include <zmk/event_manager.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/led_colors.h>
#include <zmk/led_display.h>
#include <zmk/matrix.h>
#include <zmk/rgb_underglow.h>
#include <zmk/settings_store.h>

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
#include <zmk/events/battery_state_changed.h>
#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)
#include <zmk/split/central.h>
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)

#if IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)
#include <zmk/led_link.h>
#endif // IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)

#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)
#include <zmk/studio/core.h>
#include <zmk/studio/rpc.h>
#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)

#if IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)
#include "test_leds.h"
#endif // IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define LED_MAP_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zmk_led_map)
#define HAS_PERIPHERAL_LEDS DT_NODE_HAS_PROP(LED_MAP_NODE, peripheral_leds)

// The key position that each LED lights, in the order of the strip
static const uint16_t central_leds[] = DT_PROP(LED_MAP_NODE, central_leds);
#if HAS_PERIPHERAL_LEDS
static const uint16_t peripheral_leds[] = DT_PROP(LED_MAP_NODE, peripheral_leds);
#endif // HAS_PERIPHERAL_LEDS

#define BATTERY_HALF_CENTRAL 0

// Battery keys that can be held at once. One more shows nothing.
#define MAX_BATTERY_KEYS 4
// Presses of other keys that are remembered while a battery key is held. A battery key that comes
// from a combo takes all keys of the combo out again, so there is room for the longest combo.
#define MAX_OTHER_PRESSES (ZMK_COMBO_PEEK_MAX_KEYS + 4)

struct key_press {
    uint32_t position;
    int64_t timestamp;
};

struct battery_key {
    uint32_t position;
    uint8_t half;
};

// Everything below belongs to the key thread, apart from the atomic values

// The LEDs went dark after the time without use
static bool timed_out;

// The key press that turned the LEDs back on
static struct key_press wake_press;
static bool has_wake_press;

// The held battery keys in the order of their presses. The last one shows its level.
static struct battery_key battery_keys[MAX_BATTERY_KEYS];
static uint8_t battery_key_count;
// The first battery key found the LEDs timed out, so its release returns them to that
static bool returns_to_timed_out;
// Presses of other keys since the first battery key went down, which keep the LEDs on
static struct key_press other_presses[MAX_OTHER_PRESSES];
static uint8_t other_press_count;

// The layer colors are lit, so a change of the layers changes the picture
static bool follows_layers;

#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)

// Time between two looks at the serial port of a client on USB, which can close without a notice
#define PREVIEW_PORT_CHECK_MILLIS 2000

static struct {
    bool active;
    zmk_keymap_layer_id_t layer_id;
    enum zmk_transport transport;
    uint32_t client;
} preview;

// Tells other threads whether there is a preview to end
static atomic_t has_preview;

#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)

static void resolve_cb(struct k_work *work);

static K_WORK_DEFINE(resolve_work, resolve_cb);

void zmk_led_display_request(void) { k_work_submit(&resolve_work); }

static bool is_same_press(const struct key_press *a, const struct key_press *b) {
    return a->position == b->position && a->timestamp == b->timestamp;
}

static bool is_restore_pending(void) {
    return battery_key_count > 0 && returns_to_timed_out && other_press_count == 0;
}

static void remember_other_press(const struct key_press *press) {
    // A press that a combo held back comes by again
    for (int i = 0; i < other_press_count; i++) {
        if (is_same_press(&other_presses[i], press)) {
            return;
        }
    }

    const bool was_pending = is_restore_pending();

    if (other_press_count == ARRAY_SIZE(other_presses)) {
        // Too many to tell which of them are battery keys, so take them for other keys
        returns_to_timed_out = false;
    } else {
        other_presses[other_press_count++] = *press;
    }

    if (was_pending) {
        zmk_led_display_request();
    }
}

static void forget_other_press(const struct key_press *press) {
    for (int i = 0; i < other_press_count; i++) {
        if (is_same_press(&other_presses[i], press)) {
            other_presses[i] = other_presses[--other_press_count];
            zmk_led_display_request();
            return;
        }
    }
}

void zmk_led_display_note_activity(enum zmk_led_activity kind, uint32_t position,
                                   int64_t timestamp) {
    if (kind == ZMK_LED_ACTIVITY_KEY_RELEASE) {
        return;
    }

    const bool is_press = kind == ZMK_LED_ACTIVITY_KEY_PRESS;
    const struct key_press press = {.position = position, .timestamp = timestamp};

    if (battery_key_count > 0) {
        if (is_press) {
            // It may turn out to be a battery key, which takes it out again
            remember_other_press(&press);
        } else if (returns_to_timed_out) {
            returns_to_timed_out = false;
            zmk_led_display_request();
        }
    }

    if (!timed_out) {
        return;
    }

    timed_out = false;
    has_wake_press = is_press;
    wake_press = press;
    zmk_led_display_request();
}

void zmk_led_display_battery_key_pressed(uint8_t half, uint32_t position, int64_t timestamp) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    // The key presses that this battery key came from. A combo has one for each of its keys.
    struct zmk_combo_peek_key keys[ZMK_COMBO_PEEK_MAX_KEYS];
    uint8_t key_count = zmk_combo_get_pressed_keys(position, keys, ARRAY_SIZE(keys));

    if (key_count == 0) {
        keys[0] = (struct zmk_combo_peek_key){.position = position, .timestamp = timestamp};
        key_count = 1;
    }

    bool woke_leds = false;
    for (int i = 0; i < key_count; i++) {
        const struct key_press press = {.position = keys[i].position,
                                        .timestamp = keys[i].timestamp};

        forget_other_press(&press);
        woke_leds = woke_leds || (has_wake_press && is_same_press(&press, &wake_press));
    }

    // A battery key that found the LEDs timed out returns them to that, also when the timeout came
    // during the hold of another battery key
    if (woke_leds) {
        returns_to_timed_out = true;
        has_wake_press = false;
    } else if (battery_key_count == 0) {
        returns_to_timed_out = false;
        has_wake_press = false;
    }

    if (battery_key_count < ARRAY_SIZE(battery_keys)) {
        battery_keys[battery_key_count++] =
            (struct battery_key){.position = position, .half = half};
    }

    zmk_led_display_request();
}

static void timeout_cb(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(timeout_work, timeout_cb);

void zmk_led_display_battery_key_released(uint32_t position) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    int index = 0;
    while (index < battery_key_count && battery_keys[index].position != position) {
        index++;
    }

    if (index == battery_key_count) {
        return;
    }

    battery_key_count--;
    memmove(&battery_keys[index], &battery_keys[index + 1],
            (battery_key_count - index) * sizeof(battery_keys[0]));

    if (battery_key_count == 0) {
        if (returns_to_timed_out && other_press_count == 0) {
            timed_out = true;
            k_work_cancel_delayable(&timeout_work);
        }

        returns_to_timed_out = false;
        other_press_count = 0;
    }

    zmk_led_display_request();
}

static void timeout_cb(struct k_work *work) {
    const uint32_t timeout_ms = zmk_led_colors_get_options()->timeout_s * MSEC_PER_SEC;
    if (timed_out || timeout_ms == 0) {
        return;
    }

    // Count from the last use, so the work runs once per period and not at every key
    const uint32_t idle_ms = k_uptime_get_32() - zmk_activity_last_uptime();
    if (idle_ms < timeout_ms) {
        k_work_reschedule(&timeout_work, K_MSEC(timeout_ms - idle_ms));
        return;
    }

    timed_out = true;
    has_wake_press = false;
    // The keys used during the hold of a battery key kept the LEDs on until now, and no longer
    other_press_count = 0;
    zmk_led_display_request();
}

// Let the timeout run only while it has LEDs to turn off
static void update_timeout(bool wanted, uint16_t timeout_s) {
    static uint16_t scheduled_s;

    if (!wanted || timeout_s == 0) {
        k_work_cancel_delayable(&timeout_work);
        scheduled_s = 0;
        return;
    }

    if (scheduled_s == timeout_s && k_work_delayable_is_pending(&timeout_work)) {
        return;
    }

    const uint32_t timeout_ms = timeout_s * MSEC_PER_SEC;
    const uint32_t idle_ms = k_uptime_get_32() - zmk_activity_last_uptime();

    scheduled_s = timeout_s;
    k_work_reschedule(&timeout_work, K_MSEC(idle_ms < timeout_ms ? timeout_ms - idle_ms : 0));
}

static bool get_battery_level(uint8_t half, uint8_t *level) {
    if (half == BATTERY_HALF_CENTRAL) {
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
        *level = zmk_battery_state_of_charge();
        return zmk_battery_has_sample();
#else
        return false;
#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    }

#if IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)
    return zmk_split_central_get_known_peripheral_battery_level(half - 1, level) == 0;
#else
    return false;
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)
}

enum display_mode {
    MODE_DARK,
    MODE_EFFECT,
    MODE_LAYERS,
    MODE_PREVIEW,
    MODE_BATTERY,
};

// What the pictures of one run are drawn from
static struct {
    enum display_mode mode;
    // The layers that a key takes its color from, the highest first
    zmk_keymap_layer_id_t layers[ZMK_KEYMAP_LAYERS_LEN];
    uint8_t layer_count;
    // Colors of the battery level per key position, when a key has one
    uint8_t digit_colors[ZMK_LED_DIGIT_COUNT];
} source;

// Take the layers as a key press walks them, from the highest active one down to the default layer
static void take_active_layers(void) {
    const zmk_keymap_layer_id_t default_layer = zmk_keymap_layer_default();

    source.layer_count = 0;
    for (int index = ZMK_KEYMAP_LAYERS_LEN - 1; index >= 0; index--) {
        const zmk_keymap_layer_id_t layer_id = zmk_keymap_layer_index_to_id(index);
        if (layer_id >= ZMK_KEYMAP_LAYERS_LEN) {
            continue;
        }

        if (zmk_keymap_layer_active(layer_id)) {
            source.layers[source.layer_count++] = layer_id;
        }

        if (layer_id == default_layer) {
            return;
        }
    }
}

#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)

static void take_preview_layers(void) {
    const zmk_keymap_layer_id_t default_layer = zmk_keymap_layer_default();

    source.layers[0] = preview.layer_id;
    source.layer_count = 1;

    if (preview.layer_id != default_layer) {
        source.layers[source.layer_count++] = default_layer;
    }
}

#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)

// Two digits, as tens and ones on the keys of those digits. Two equal digits share a key.
static void take_battery_digits(uint8_t level) {
    const struct zmk_led_options *options = zmk_led_colors_get_options();

    memset(source.digit_colors, options->background_color, sizeof(source.digit_colors));

    if (level >= 100) {
        // Three digits do not fit, so the zeros share the color for equal digits
        source.digit_colors[1] = options->tens_color;
        source.digit_colors[0] = options->both_color;
        return;
    }

    const uint8_t tens = level / 10;
    const uint8_t ones = level % 10;

    if (tens == ones) {
        source.digit_colors[tens] = options->both_color;
    } else {
        source.digit_colors[tens] = options->tens_color;
        source.digit_colors[ones] = options->ones_color;
    }
}

static uint8_t get_battery_color(uint32_t position) {
    const struct zmk_led_options *options = zmk_led_colors_get_options();

    for (int digit = 0; digit < ZMK_LED_DIGIT_COUNT; digit++) {
        if (options->digit_positions[digit] == position) {
            return source.digit_colors[digit];
        }
    }

    return options->background_color;
}

// A key without a color shows the next layer below when a press goes through it, else it is dark
static uint8_t get_layer_color(uint32_t position) {
    for (int i = 0; i < source.layer_count; i++) {
        const uint8_t color = zmk_led_colors_get_layer(source.layers[i])[position];

        if (color != ZMK_LED_NO_COLOR) {
            return color;
        }

        if (!zmk_keymap_position_passes_press(source.layers[i], position)) {
            return ZMK_LED_NO_COLOR;
        }
    }

    return ZMK_LED_NO_COLOR;
}

static void draw_picture(const uint16_t *leds, size_t led_count, uint8_t *picture) {
    for (size_t i = 0; i < led_count; i++) {
        picture[i] =
            source.mode == MODE_BATTERY ? get_battery_color(leds[i]) : get_layer_color(leds[i]);
    }
}

static bool is_same_effect(const struct zmk_led_effect *a, const struct zmk_led_effect *b) {
    return a->effect == b->effect && a->speed == b->speed && a->color.h == b->color.h &&
           a->color.s == b->color.s && a->color.b == b->color.b;
}

// What a half was told to show last. A display that equals it is not handed over again, so the LEDs
// are not drawn and nothing is sent for it.
struct shown_display {
    bool is_set;
    enum zmk_led_show show;
    bool forced;
    struct zmk_led_effect effect;
    struct zmk_led_rgb palette[ZMK_LED_PALETTE_COLORS];
};

// Return whether the display differs from the one before, and remember it
static bool take_display(struct shown_display *shown, uint8_t *shown_picture, size_t led_count,
                         const struct zmk_led_display *display) {
    const bool is_picture = display->show == ZMK_LED_SHOW_PICTURE;
    const bool is_same =
        shown->is_set && shown->show == display->show && shown->forced == display->forced &&
        (!display->effect || is_same_effect(&shown->effect, display->effect)) &&
        (!is_picture || (memcmp(shown_picture, display->picture, led_count) == 0 &&
                         memcmp(shown->palette, display->palette, sizeof(shown->palette)) == 0));

    if (is_same) {
        return false;
    }

    shown->is_set = true;
    shown->show = display->show;
    shown->forced = display->forced;

    if (display->effect) {
        shown->effect = *display->effect;
    }

    if (is_picture) {
        memcpy(shown_picture, display->picture, led_count);
        memcpy(shown->palette, display->palette, sizeof(shown->palette));
    }

    return true;
}

#if HAS_PERIPHERAL_LEDS

// The display of the peripheral half leaves this file here. The effect values are those of the RGB
// state of this half, which the peripheral follows.
static void hand_over_peripheral(const struct zmk_led_display *display) {
#if IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)
    zmk_test_leds_log_peripheral(display, ARRAY_SIZE(peripheral_leds));
#endif // IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)

#if IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)
    zmk_led_link_central_set_display(display, ARRAY_SIZE(peripheral_leds));
#endif // IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)
}

#if IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)

// Battery level of the peripheral from which its LEDs come back on after a low battery
#define PERIPHERAL_LIGHT_LEVEL 12
// Below this level the peripheral halves the brightness of its LEDs
#define PERIPHERAL_DIM_LEVEL 20

// Whether the peripheral half gives light from this picture. It decides by its own battery, so take
// the level it reported, and a level that is not known for a full one.
static bool is_peripheral_lit(const struct zmk_led_display *display) {
    uint8_t level = 100;
    zmk_split_central_get_known_peripheral_battery_level(0, &level);

    if (level < PERIPHERAL_LIGHT_LEVEL && !display->forced) {
        return false;
    }

    for (size_t i = 0; i < ARRAY_SIZE(peripheral_leds); i++) {
        const uint8_t color = display->picture[i];

        if (color < ZMK_LED_PALETTE_COLORS &&
            zmk_rgb_underglow_is_color_visible(&display->palette[color], display->effect->color.b,
                                               level < PERIPHERAL_DIM_LEVEL)) {
            return true;
        }
    }

    return false;
}

#endif // IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)

#endif // HAS_PERIPHERAL_LEDS

static void hand_over(enum zmk_led_show show, bool forced, const struct zmk_led_effect *effect) {
    static struct shown_display central_shown;
    static uint8_t central_shown_picture[ARRAY_SIZE(central_leds)];
    uint8_t central_picture[ARRAY_SIZE(central_leds)];
    const bool is_picture = show == ZMK_LED_SHOW_PICTURE;

    struct zmk_led_display display = {
        .show = show,
        .forced = forced,
        .palette = is_picture ? zmk_led_colors_get_palette() : NULL,
    };

    if (is_picture) {
        draw_picture(central_leds, ARRAY_SIZE(central_leds), central_picture);
        display.picture = central_picture;
    }

    // The RGB keys already changed the effect of this half
    if (take_display(&central_shown, central_shown_picture, ARRAY_SIZE(central_leds), &display)) {
        zmk_rgb_underglow_set_display(&display);
    }

#if HAS_PERIPHERAL_LEDS
    static struct shown_display peripheral_shown;
    static uint8_t peripheral_shown_picture[ARRAY_SIZE(peripheral_leds)];
    uint8_t peripheral_picture[ARRAY_SIZE(peripheral_leds)];

    if (is_picture) {
        draw_picture(peripheral_leds, ARRAY_SIZE(peripheral_leds), peripheral_picture);
        display.picture = peripheral_picture;
    }

    display.effect = effect;

    if (take_display(&peripheral_shown, peripheral_shown_picture, ARRAY_SIZE(peripheral_leds),
                     &display)) {
        hand_over_peripheral(&display);
    }

#if IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)
    // Looked at in every run, since the battery of the peripheral changes it without a new display
    zmk_led_link_central_set_lit(is_picture && is_peripheral_lit(&display));
#endif // IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)
#endif // HAS_PERIPHERAL_LEDS
}

#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)

static void port_check_cb(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(port_check_work, port_check_cb);

static void stop_preview(void) {
    preview.active = false;
    atomic_set(&has_preview, 0);
    k_work_cancel_delayable(&port_check_work);
}

static bool is_ble_subscribed(void) {
#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_BLE) || IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
    return zmk_rpc_ble_is_subscribed();
#else
    return true;
#endif
}

static bool is_preview_port_open(void) {
#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_UART) && IS_ENABLED(CONFIG_UART_LINE_CTRL)
    return zmk_rpc_uart_is_port_open();
#else
    return false;
#endif
}

// An app that quits on USB closes its port without any other sign
static void port_check_cb(struct k_work *work) {
    if (!preview.active) {
        return;
    }

    if (is_preview_port_open()) {
        k_work_schedule(&port_check_work, K_MSEC(PREVIEW_PORT_CHECK_MILLIS));
        return;
    }

    stop_preview();
    zmk_led_display_request();
}

// End the preview of a client that is gone, of a locked keyboard and of a removed layer
static void end_stale_preview(void) {
    if (!preview.active) {
        return;
    }

    if (zmk_studio_core_get_lock_state() != ZMK_STUDIO_CORE_LOCK_STATE_UNLOCKED ||
        !zmk_rpc_is_client_connected(preview.transport, preview.client) ||
        !zmk_keymap_layer_in_order(preview.layer_id)) {
        stop_preview();
    }
}

int zmk_led_display_set_preview(bool active, zmk_keymap_layer_id_t layer_id,
                                enum zmk_transport transport, uint32_t client) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    // The request waited for the key thread, and its client can be gone or the keyboard locked by
    // now
    if (!zmk_rpc_is_client_connected(transport, client) ||
        zmk_studio_core_get_lock_state() != ZMK_STUDIO_CORE_LOCK_STATE_UNLOCKED) {
        return -ENOTCONN;
    }

    if (!active) {
        // Leave the preview of another client alone
        if (preview.active && preview.transport == transport && preview.client == client) {
            stop_preview();
        }

        zmk_led_display_request();
        return 0;
    }

    if (!zmk_keymap_layer_in_order(layer_id)) {
        return -ENOENT;
    }

    // A start that waited while its Bluetooth client turned the notifications off has the number
    // of the client that comes next, and nobody would end its preview
    if (transport == ZMK_TRANSPORT_BLE && !is_ble_subscribed()) {
        return -ENOTCONN;
    }

    stop_preview();
    preview.active = true;
    preview.layer_id = layer_id;
    preview.transport = transport;
    preview.client = client;
    atomic_set(&has_preview, 1);

    // Watch the port only when it tells that it is open, since not every host sets that
    if (transport == ZMK_TRANSPORT_USB && is_preview_port_open()) {
        k_work_schedule(&port_check_work, K_MSEC(PREVIEW_PORT_CHECK_MILLIS));
    }

    zmk_led_display_request();
    return 0;
}

void zmk_led_display_preview_client_changed(void) {
    if (atomic_get(&has_preview)) {
        zmk_led_display_request();
    }
}

// Raised on the thread that locks, which can be the RPC thread
static int led_display_lock_listener(const zmk_event_t *eh) {
    zmk_led_display_preview_client_changed();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(led_display_lock, led_display_lock_listener);
ZMK_SUBSCRIPTION(led_display_lock, zmk_studio_core_lock_state_changed);

#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)

static void resolve_cb(struct k_work *work) {
    struct zmk_led_state rgb;
    zmk_rgb_underglow_get_led_state(&rgb);

    bool has_preview_layer = false;
#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)
    end_stale_preview();
    has_preview_layer = preview.active;
#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)

    // Layer colors that nobody painted yet leave the LEDs dark, with no layer to follow and nothing
    // for the timeout to turn off
    const bool has_light = rgb.on && (!rgb.layers || zmk_led_colors_has_colors());

    uint8_t level = 0;
    const bool has_level = battery_key_count > 0 &&
                           get_battery_level(battery_keys[battery_key_count - 1].half, &level);

    // The battery level and the preview show also while the LEDs are off or timed out. A battery
    // key without a level leaves the LEDs as they were before its press.
    if (has_level) {
        source.mode = MODE_BATTERY;
        take_battery_digits(level);
    } else if (has_preview_layer) {
#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)
        source.mode = MODE_PREVIEW;
        take_preview_layers();
#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)
    } else if (!has_light || timed_out || is_restore_pending()) {
        source.mode = MODE_DARK;
    } else if (rgb.layers) {
        source.mode = MODE_LAYERS;
        take_active_layers();
    } else {
        source.mode = MODE_EFFECT;
    }

    static const char *const mode_names[] = {
        [MODE_DARK] = "dark",       [MODE_EFFECT] = "effect",   [MODE_LAYERS] = "layers",
        [MODE_PREVIEW] = "preview", [MODE_BATTERY] = "battery",
    };
    LOG_DBG("LED display: %s", mode_names[source.mode]);

    follows_layers = source.mode == MODE_LAYERS;
    update_timeout(has_light && !timed_out, zmk_led_colors_get_options()->timeout_s);

    switch (source.mode) {
    case MODE_DARK:
        hand_over(ZMK_LED_SHOW_DARK, false, &rgb.effect);
        break;
    case MODE_EFFECT:
        hand_over(ZMK_LED_SHOW_EFFECT, false, &rgb.effect);
        break;
    default:
        hand_over(ZMK_LED_SHOW_PICTURE, source.mode == MODE_BATTERY, &rgb.effect);
        break;
    }
}

static int led_display_layer_listener(const zmk_event_t *eh) {
    if (follows_layers) {
        zmk_led_display_request();
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(led_display_layer, led_display_layer_listener);
ZMK_SUBSCRIPTION(led_display_layer, zmk_layer_state_changed);

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)

// Raised on the low priority queue. A held battery key shows the new level.
static int led_display_battery_listener(const zmk_event_t *eh) {
    zmk_led_display_request();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(led_display_battery, led_display_battery_listener);
ZMK_SUBSCRIPTION(led_display_battery, zmk_battery_state_changed);

#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)

#if IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)

bool zmk_led_display_test_is_timeout_pending(void) {
    return k_work_delayable_is_pending(&timeout_work);
}

#endif // IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)
