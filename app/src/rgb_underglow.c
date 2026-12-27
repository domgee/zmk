/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>

#include <math.h>
#include <stdlib.h>

#include <zmk/battery.h>
#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/keymap.h>
#include <zmk/hid_indicators.h>
#include <zmk/usb.h>

#include <zephyr/logging/log.h>

#include <zephyr/drivers/led_strip.h>
#include <drivers/ext_power.h>

#include <zmk/ext_power_generic.h>
#include <zmk/matrix.h>
#include <zmk/rgb_underglow.h>

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
#include <zmk/led_display.h>
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)

#include <zmk/activity.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/split_transport_changed.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/workqueue.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
#include <zmk/split/central.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED) && CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX_WIRED > 0 &&            \
    CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX_WIRED < CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/split/central.h>
#else
#include <zmk/split/peripheral.h>
#endif

BUILD_ASSERT(CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX_WIRED >= CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN,
             "ERROR: RGB underglow wired maximum brightness is less than minimum brightness");
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if !DT_HAS_CHOSEN(zmk_underglow)

#error "A zmk,underglow chosen node must be declared"

#endif

#define STRIP_CHOSEN DT_CHOSEN(zmk_underglow)
#define STRIP_NUM_PIXELS DT_PROP(STRIP_CHOSEN, chain_length)

#define HUE_MAX 360
#define SAT_MAX 100
#define BRT_MAX 100
#define SPD_MAX 5

#define FRAME_MILLIS 25

#define STATUS_DWELL_MILLIS 10000
#define STATUS_DWELL_STEPS (STATUS_DWELL_MILLIS / FRAME_MILLIS)
#define STATUS_FADE_IN_MILLIS 500
#define STATUS_FADE_IN_STEPS (STATUS_FADE_IN_MILLIS / FRAME_MILLIS)
#define STATUS_FADE_OUT_MILLIS 2000
#define STATUS_FADE_OUT_STEPS (STATUS_FADE_OUT_MILLIS / FRAME_MILLIS)
#define STATUS_FADE_OUT_START (STATUS_DWELL_STEPS - STATUS_FADE_OUT_STEPS)

#define HALF_BRIGHTNESS_THRESHOLD 20

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
// Below the low battery threshold, underglow is suppressed
#define LOW_BATTERY_THRESHOLD 10
#define LOW_BATTERY_HYSTERESIS 2

// Emit a warning on attempting to enable underglow when suppressed by low battery.
// The warning animation is three short, dim red pulses.
#define LOW_BATTERY_WARNING_FADE_MILLIS 100
#define LOW_BATTERY_WARNING_PULSE_MILLIS 400
#define LOW_BATTERY_WARNING_DURATION_MILLIS (3 * LOW_BATTERY_WARNING_PULSE_MILLIS)
#define LOW_BATTERY_WARNING_BRT 10
#endif

BUILD_ASSERT(CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN <= CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX,
             "ERROR: RGB underglow maximum brightness is less than minimum brightness");

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)

#define LED_MAP_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zmk_led_map)

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)
#define OWN_LEDS_LEN DT_PROP_LEN_OR(LED_MAP_NODE, peripheral_leds, 0)
#else
#define OWN_LEDS_LEN DT_PROP_LEN(LED_MAP_NODE, central_leds)
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)

// The picture of a half travels over the split link in parts for at most this many LEDs
#define MAX_LEDS_PER_HALF 64

BUILD_ASSERT(OWN_LEDS_LEN == STRIP_NUM_PIXELS,
             "The LED map needs one key position for each LED of the strip");
BUILD_ASSERT(DT_PROP_LEN(LED_MAP_NODE, central_leds) <= MAX_LEDS_PER_HALF &&
                 DT_PROP_LEN_OR(LED_MAP_NODE, peripheral_leds, 0) <= MAX_LEDS_PER_HALF,
             "The LED map has too many LEDs for one half");
BUILD_ASSERT(DT_PROP_LEN(LED_MAP_NODE, digit_keys) == 10,
             "The LED map needs a key for each digit from 0 to 9");

#define LED_MAP_ASSERT_KEY(n, prop, idx)                                                           \
    BUILD_ASSERT(DT_PROP_BY_IDX(n, prop, idx) < ZMK_KEYMAP_LEN,                                    \
                 "The LED map names a key position that is not on the keyboard");

DT_FOREACH_PROP_ELEM(LED_MAP_NODE, central_leds, LED_MAP_ASSERT_KEY)
DT_FOREACH_PROP_ELEM(LED_MAP_NODE, digit_keys, LED_MAP_ASSERT_KEY)
#if DT_NODE_HAS_PROP(LED_MAP_NODE, peripheral_leds)
DT_FOREACH_PROP_ELEM(LED_MAP_NODE, peripheral_leds, LED_MAP_ASSERT_KEY)
#endif // DT_NODE_HAS_PROP(LED_MAP_NODE, peripheral_leds)

#define STRIP_HAS_SPI_BUS DT_ON_BUS(STRIP_CHOSEN, spi)

#if STRIP_HAS_SPI_BUS
#define COUNT_CHILD(node_id) +1
BUILD_ASSERT((0 DT_FOREACH_CHILD_STATUS_OKAY(DT_BUS(STRIP_CHOSEN), COUNT_CHILD)) == 1,
             "The bus of the strip is suspended while the LEDs are dark, so it needs to be the "
             "only device there");
#endif // STRIP_HAS_SPI_BUS

// Send a frame again this long after the power came on, since the LEDs can miss the first one
#define POWER_ON_REDRAW_1_MILLIS 30
#define POWER_ON_REDRAW_2_MILLIS 120

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

enum rgb_underglow_effect {
    UNDERGLOW_EFFECT_SOLID,
    UNDERGLOW_EFFECT_BREATHE,
    UNDERGLOW_EFFECT_SPECTRUM,
    UNDERGLOW_EFFECT_SWIRL,
    UNDERGLOW_EFFECT_NUMBER // Used to track number of underglow effects
};

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
BUILD_ASSERT(ZMK_LED_EFFECT_LAYERS == UNDERGLOW_EFFECT_NUMBER,
             "The value for the layer colors is taken by an effect");
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

struct rgb_underglow_state {
    struct zmk_led_hsb color;
    uint8_t animation_speed;
    uint8_t current_effect;
    uint16_t animation_step;
    bool on;
    // Formerly status state; keep the size of the struct the same so that saved
    // settings still load
    uint8_t reserved[3];
};

BUILD_ASSERT(sizeof(struct rgb_underglow_state) == 12,
             "Persisted RGB underglow state size changed");

struct rgb_status_state {
    bool active;
    uint16_t animation_step;
    int64_t started_at;
};

static const struct device *led_strip;

static struct led_rgb pixels[STRIP_NUM_PIXELS];
static struct led_rgb status_pixels[STRIP_NUM_PIXELS];

// Hold the lock to read or write state and restart_animation, and never over a call into a driver
// or the settings. The tick and the save work on copies.
static struct k_spinlock state_lock;
// The values until the settings are loaded. Set here and not at init, which would undo a display
// that came in before it.
static struct rgb_underglow_state state = {
    .color =
        {
            .h = CONFIG_ZMK_RGB_UNDERGLOW_HUE_START,
            .s = CONFIG_ZMK_RGB_UNDERGLOW_SAT_START,
            .b = CONFIG_ZMK_RGB_UNDERGLOW_BRT_START,
        },
    .animation_speed = CONFIG_ZMK_RGB_UNDERGLOW_SPD_START,
    .current_effect = CONFIG_ZMK_RGB_UNDERGLOW_EFF_START,
    .on = IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_ON_START),
};
static bool restart_animation;

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)

// What this half shows, under the same lock as the state
struct led_input {
    enum zmk_led_show show;
    bool forced;
    // The effect key chose the layer colors instead of a built-in effect
    bool layers;
    // An owner of the LEDs set the effect, so the saved one no longer counts
    bool has_effect;
    uint8_t picture[STRIP_NUM_PIXELS];
    struct zmk_led_rgb palette[ZMK_LED_PALETTE_COLORS];
};

static struct led_input input = {.show = ZMK_LED_SHOW_LEGACY, .layers = true};

// Set once the settings are loaded. No tick draws before.
static atomic_t is_started;

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

// Step of the running animation, only touched by the tick
static uint16_t animation_step;

static struct rgb_status_state status_state;

enum rgb_inhibit {
    RGB_INHIBIT_LOW_BATTERY,
    RGB_INHIBIT_IDLE,
    RGB_INHIBIT_USB,
    RGB_INHIBIT_SLEEP,
};

static atomic_t inhibit;

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
static atomic_t low_battery_warning_requested;
#endif

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
static const struct device *const ext_power = DEVICE_DT_GET(DT_INST(0, zmk_ext_power_generic));
#endif

static void zmk_rgb_set_ext_power(bool wanted);
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
static bool zmk_rgb_has_ext_power(void);
static int64_t get_millis_since_power_on(void);
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
static uint8_t get_battery_level(void) {
    // Take a level that is not known yet for a full one, so it neither stops nor dims the LEDs
    if (IS_ENABLED(CONFIG_ZMK_LED_COLORS) && !zmk_battery_has_sample()) {
        return 100;
    }

    return zmk_battery_state_of_charge();
}
#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)

static struct rgb_underglow_state get_state(void) {
    k_spinlock_key_t key = k_spin_lock(&state_lock);
    struct rgb_underglow_state copy = state;
    k_spin_unlock(&state_lock, key);

    return copy;
}

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED) && CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX_WIRED > 0 &&            \
    CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX_WIRED < CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX
static uint8_t effective_brt_max = CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX;

static uint8_t get_brt_max(void) {
    return zmk_split_wired_is_selected() ? CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX_WIRED
                                         : CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX;
}

// Updated once per frame so brightness cannot change mid-frame
static void zmk_led_update_brt_max(void) { effective_brt_max = get_brt_max(); }

#else

static const uint8_t effective_brt_max = CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX;
#define zmk_led_update_brt_max() ((void)0)

static inline uint8_t get_brt_max(void) { return CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX; }

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED) && CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX_WIRED

static struct zmk_led_hsb hsb_scale_min_max(struct zmk_led_hsb hsb) {
    hsb.b = CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN +
            (effective_brt_max - CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN) * hsb.b / BRT_MAX;
    return hsb;
}

static struct zmk_led_hsb hsb_scale_zero_max(struct zmk_led_hsb hsb) {
    hsb.b = hsb.b * effective_brt_max / BRT_MAX;
    return hsb;
}

static struct led_rgb hsb_to_rgb(struct zmk_led_hsb hsb) {
    float r = 0, g = 0, b = 0;

    uint8_t i = hsb.h / 60;
    float v = hsb.b / ((float)BRT_MAX);
    float s = hsb.s / ((float)SAT_MAX);
    float f = hsb.h / ((float)HUE_MAX) * 6 - i;
    float p = v * (1 - s);
    float q = v * (1 - f * s);
    float t = v * (1 - (1 - f) * s);

    switch (i % 6) {
    case 0:
        r = v;
        g = t;
        b = p;
        break;
    case 1:
        r = q;
        g = v;
        b = p;
        break;
    case 2:
        r = p;
        g = v;
        b = t;
        break;
    case 3:
        r = p;
        g = q;
        b = v;
        break;
    case 4:
        r = t;
        g = p;
        b = v;
        break;
    case 5:
        r = v;
        g = p;
        b = q;
        break;
    }

    struct led_rgb rgb = {r : r * 255, g : g * 255, b : b * 255};

    return rgb;
}

static void zmk_rgb_underglow_effect_solid(const struct rgb_underglow_state *from) {
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        pixels[i] = hsb_to_rgb(hsb_scale_min_max(from->color));
    }
}

static void zmk_rgb_underglow_effect_breathe(const struct rgb_underglow_state *from) {
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        struct zmk_led_hsb hsb = from->color;
        hsb.b = abs(animation_step - 1200) / 12;

        pixels[i] = hsb_to_rgb(hsb_scale_zero_max(hsb));
    }

    animation_step += from->animation_speed * 10;

    if (animation_step > 2400) {
        animation_step = 0;
    }
}

static void zmk_rgb_underglow_effect_spectrum(const struct rgb_underglow_state *from) {
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        struct zmk_led_hsb hsb = from->color;
        hsb.h = animation_step;

        pixels[i] = hsb_to_rgb(hsb_scale_min_max(hsb));
    }

    animation_step += from->animation_speed;
    animation_step = animation_step % HUE_MAX;
}

static void zmk_rgb_underglow_effect_swirl(const struct rgb_underglow_state *from) {
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        struct zmk_led_hsb hsb = from->color;
        hsb.h = (HUE_MAX / STRIP_NUM_PIXELS * i + animation_step) % HUE_MAX;

        pixels[i] = hsb_to_rgb(hsb_scale_min_max(hsb));
    }

    animation_step += from->animation_speed * 2;
    animation_step = animation_step % HUE_MAX;
}

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
static bool zmk_rgb_underglow_update_low_battery_warning(bool is_wanted, int64_t *elapsed) {
    static int64_t started_at = -1;

    // Automatic recovery and settings restoration must not start a warning.
    bool requested = atomic_set(&low_battery_warning_requested, 0);
    int64_t now = k_uptime_get();
    if (!is_wanted || !atomic_test_bit(&inhibit, RGB_INHIBIT_LOW_BATTERY)) {
        started_at = -1;
    } else if (requested && started_at < 0) {
        started_at = now;
    }
    *elapsed = now - started_at;
    if (*elapsed >= LOW_BATTERY_WARNING_DURATION_MILLIS) {
        started_at = -1;
    }
    return started_at >= 0;
}

static void zmk_rgb_underglow_low_battery_warning(int64_t elapsed) {
    int phase = elapsed % LOW_BATTERY_WARNING_PULSE_MILLIS;
    int brightness =
        MAX(0, LOW_BATTERY_WARNING_FADE_MILLIS - abs(phase - LOW_BATTERY_WARNING_FADE_MILLIS));
    int peak = 255 * MIN(LOW_BATTERY_WARNING_BRT, effective_brt_max) / BRT_MAX;
    struct led_rgb color = {.r = peak * brightness / LOW_BATTERY_WARNING_FADE_MILLIS};

    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        pixels[i] = color;
    }
}
#endif

static int zmk_led_generate_status(void);

static void zmk_led_write_pixels(int status_blend) {
    static struct led_rgb led_buffer[STRIP_NUM_PIXELS];
    int bat0;

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    bat0 = get_battery_level();
#else
    bat0 = 100;
#endif

    // fast paths: all underglow or all status, battery level OK
    if (bat0 >= HALF_BRIGHTNESS_THRESHOLD) {
        if (status_blend == 0) {
            int err = led_strip_update_rgb(led_strip, pixels, STRIP_NUM_PIXELS);
            if (err < 0) {
                LOG_ERR("Failed to update the RGB strip (%d)", err);
            }
            return;
        }
        if (status_blend >= 256) {
            int err = led_strip_update_rgb(led_strip, status_pixels, STRIP_NUM_PIXELS);
            if (err < 0) {
                LOG_ERR("Failed to update the RGB strip (%d)", err);
            }
            return;
        }
    }

    // slow path: either status blend or low-battery
    if (status_blend == 0) {
        for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
            led_buffer[i] = pixels[i];
        }
    } else if (status_blend >= 256) {
        for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
            led_buffer[i] = status_pixels[i];
        }
    } else if (status_blend < 256) {
        uint16_t blend_l = status_blend;
        uint16_t blend_r = 256 - status_blend;
        for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
            led_buffer[i].r =
                ((status_pixels[i].r * blend_l) >> 8) + ((pixels[i].r * blend_r) >> 8);
            led_buffer[i].g =
                ((status_pixels[i].g * blend_l) >> 8) + ((pixels[i].g * blend_r) >> 8);
            led_buffer[i].b =
                ((status_pixels[i].b * blend_l) >> 8) + ((pixels[i].b * blend_r) >> 8);
        }
    }

    // battery below 20%, reduce LED brightness
    if (bat0 < HALF_BRIGHTNESS_THRESHOLD) {
        for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
            led_buffer[i].r = led_buffer[i].r >> 1;
            led_buffer[i].g = led_buffer[i].g >> 1;
            led_buffer[i].b = led_buffer[i].b >> 1;
        }
    }

    int err = led_strip_update_rgb(led_strip, led_buffer, STRIP_NUM_PIXELS);
    if (err < 0) {
        LOG_ERR("Failed to update the RGB strip (%d)", err);
    }
}

#define UNDERGLOW_INDICATORS DT_PATH(underglow_indicators)

#if defined(DT_N_S_underglow_indicators_EXISTS)
#define UNDERGLOW_INDICATORS_ENABLED 1
#else
#define UNDERGLOW_INDICATORS_ENABLED 0
#endif

#if !UNDERGLOW_INDICATORS_ENABLED
static int zmk_led_generate_status(void) { return 0; }
#else

const uint8_t underglow_layer_state[] = DT_PROP(UNDERGLOW_INDICATORS, layer_state);
const uint8_t underglow_ble_state[] = DT_PROP(UNDERGLOW_INDICATORS, ble_state);
const uint8_t underglow_bat_lhs[] = DT_PROP(UNDERGLOW_INDICATORS, bat_lhs);
const uint8_t underglow_bat_rhs[] = DT_PROP(UNDERGLOW_INDICATORS, bat_rhs);

#define HEXRGB(R, G, B)                                                                            \
    ((struct led_rgb){                                                                             \
        r : (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX * (R)) / 0xff,                                       \
        g : (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX * (G)) / 0xff,                                       \
        b : (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX * (B)) / 0xff                                        \
    })
const struct led_rgb red = HEXRGB(0xff, 0x00, 0x00);
const struct led_rgb yellow = HEXRGB(0xff, 0xff, 0x00);
const struct led_rgb green = HEXRGB(0x00, 0xff, 0x00);
const struct led_rgb dull_green = HEXRGB(0x00, 0xff, 0x68);
const struct led_rgb magenta = HEXRGB(0xff, 0x00, 0xff);
const struct led_rgb white = HEXRGB(0xff, 0xff, 0xff);
const struct led_rgb lilac = HEXRGB(0x6b, 0x1f, 0xce);

static void zmk_led_battery_level(int bat_level, const uint8_t *addresses, size_t addresses_len) {
    struct led_rgb bat_colour;

    if (bat_level >= 40) {
        bat_colour = green;
    } else if (bat_level >= 20) {
        bat_colour = yellow;
    } else {
        bat_colour = red;
    }

    // originally, six levels, 0 .. 100

    for (int i = 0; i < addresses_len; i++) {
        int min_level = (i * 100) / (addresses_len - 1);
        if (bat_level >= min_level) {
            status_pixels[addresses[i]] = bat_colour;
        }
    }
}

static void zmk_led_fill(struct led_rgb color, const uint8_t *addresses, size_t addresses_len) {
    for (int i = 0; i < addresses_len; i++) {
        status_pixels[addresses[i]] = color;
    }
}

#define ZMK_LED_NUMLOCK_BIT BIT(0)
#define ZMK_LED_CAPSLOCK_BIT BIT(1)
#define ZMK_LED_SCROLLLOCK_BIT BIT(2)

static int zmk_led_generate_status(void) {
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        status_pixels[i] = (struct led_rgb){r : 0, g : 0, b : 0};
    }

    // BATTERY STATUS
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    zmk_led_battery_level(zmk_battery_state_of_charge(), underglow_bat_lhs,
                          DT_PROP_LEN(UNDERGLOW_INDICATORS, bat_lhs));
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
    uint8_t peripheral_level = 0;
    int rc = zmk_split_central_get_peripheral_battery_level(0, &peripheral_level);

    if (rc == 0) {
        zmk_led_battery_level(peripheral_level, underglow_bat_rhs,
                              DT_PROP_LEN(UNDERGLOW_INDICATORS, bat_rhs));
    } else if (rc == -ENODEV || rc == -ENOTCONN) {
        zmk_led_fill(red, underglow_bat_rhs, DT_PROP_LEN(UNDERGLOW_INDICATORS, bat_rhs));
    } else if (rc == -EINVAL) {
        LOG_ERR("Invalid peripheral index requested for battery level read: 0");
    }
#endif // CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING
#endif // CONFIG_ZMK_BATTERY_REPORTING

    // CAPSLOCK/NUMLOCK/SCROLLOCK STATUS
    zmk_hid_indicators_t led_flags = zmk_hid_indicators_get_current_profile();

    if (led_flags & ZMK_LED_CAPSLOCK_BIT)
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, capslock)] = red;
    if (led_flags & ZMK_LED_NUMLOCK_BIT)
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, numlock)] = red;
    if (led_flags & ZMK_LED_SCROLLLOCK_BIT)
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, scrolllock)] = red;

    // LAYER STATUS
    for (uint8_t i = 0; i < DT_PROP_LEN(UNDERGLOW_INDICATORS, layer_state); i++) {
        if (zmk_keymap_layer_active(i))
            status_pixels[underglow_layer_state[i]] = magenta;
    }

    struct zmk_endpoint_instance active_endpoint = zmk_endpoints_selected();

    if (!zmk_endpoints_preferred_transport_is_active())
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, output_fallback)] = red;

#if IS_ENABLED(CONFIG_ZMK_BLE)
    int active_ble_profile_index = zmk_ble_active_profile_index();
    for (uint8_t i = 0;
         i < MIN(ZMK_BLE_PROFILE_COUNT, DT_PROP_LEN(UNDERGLOW_INDICATORS, ble_state)); i++) {
        int8_t status = zmk_ble_profile_status(i);
        int ble_pixel = underglow_ble_state[i];
        if (status == 2 && active_endpoint.transport == ZMK_TRANSPORT_BLE &&
            active_ble_profile_index == i) { // connected AND active
            status_pixels[ble_pixel] = white;
        } else if (status == 2) { // connected
            status_pixels[ble_pixel] = dull_green;
        } else if (status == 1) { // paired
            status_pixels[ble_pixel] = red;
        } else if (status == 0) { // unused
            status_pixels[ble_pixel] = lilac;
        }
    }
#endif

    enum zmk_usb_conn_state usb_state = zmk_usb_get_conn_state();
    if (usb_state == ZMK_USB_CONN_HID &&
        active_endpoint.transport == ZMK_TRANSPORT_USB) { // connected AND active
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, usb_state)] = white;
    } else if (usb_state == ZMK_USB_CONN_HID) { // connected
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, usb_state)] = dull_green;
    } else if (usb_state == ZMK_USB_CONN_POWERED) { // powered
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, usb_state)] = red;
    } else if (usb_state == ZMK_USB_CONN_NONE) { // disconnected
        status_pixels[DT_PROP(UNDERGLOW_INDICATORS, usb_state)] = lilac;
    }

    int16_t blend = 256;
    if (status_state.animation_step < STATUS_FADE_IN_STEPS) {
        blend = ((status_state.animation_step * 256) / STATUS_FADE_IN_STEPS);
    } else if (status_state.animation_step > STATUS_FADE_OUT_START) {
        blend = 256 - (((status_state.animation_step - STATUS_FADE_OUT_START) * 256) /
                       STATUS_FADE_OUT_STEPS);
    }
    if (blend < 0)
        blend = 0;
    if (blend > 256)
        blend = 256;

    return blend;
}
#endif // underglow_indicators exists

static void zmk_rgb_underglow_update_timer(bool needed);

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)

// Whether the display asks for light, whatever keeps the LEDs dark
static bool is_light_wanted(const struct rgb_underglow_state *from,
                            const struct led_input *display) {
    switch (display->show) {
    case ZMK_LED_SHOW_LEGACY:
        return from->on && !display->layers;
    case ZMK_LED_SHOW_DARK:
        return false;
    default:
        return true;
    }
}

static bool is_warning_wanted(const struct rgb_underglow_state *from,
                              const struct led_input *display) {
    return display->show == ZMK_LED_SHOW_LEGACY ? from->on : display->show != ZMK_LED_SHOW_DARK;
}

// Draw the palette colors of the picture and return whether any LED is lit
static bool draw_picture(const struct led_input *display, uint8_t brightness) {
    const int scale = hsb_scale_min_max((struct zmk_led_hsb){.b = brightness}).b;

    // The lowest value that stays visible when a low battery halves it
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    const int visible = get_battery_level() < HALF_BRIGHTNESS_THRESHOLD ? 2 : 1;
#else
    const int visible = 1;
#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)

    bool is_lit = false;
    for (int i = 0; i < STRIP_NUM_PIXELS; i++) {
        pixels[i] = (struct led_rgb){0};
        if (display->picture[i] >= ZMK_LED_PALETTE_COLORS) {
            continue;
        }

        const struct zmk_led_rgb *color = &display->palette[display->picture[i]];
        pixels[i].r = color->r * scale / BRT_MAX;
        pixels[i].g = color->g * scale / BRT_MAX;
        pixels[i].b = color->b * scale / BRT_MAX;

        is_lit |= MAX(pixels[i].r, MAX(pixels[i].g, pixels[i].b)) >= visible;
    }

    return is_lit;
}

// The power, the bus and the redraws belong to the tick. Only the sleep handler touches them too,
// after it has stopped the tick.

#if STRIP_HAS_SPI_BUS

// Return whether the bus is in the wanted state
static bool set_bus_active(bool active) {
    // The driver of the bus starts active
    static bool is_active = true;
    if (active == is_active) {
        return true;
    }

    int err = pm_device_action_run(DEVICE_DT_GET(DT_BUS(STRIP_CHOSEN)),
                                   active ? PM_DEVICE_ACTION_RESUME : PM_DEVICE_ACTION_SUSPEND);
    // A driver without power management leaves nothing to do
    if (err < 0 && err != -EALREADY && err != -ENOSYS && err != -ENOTSUP) {
        LOG_ERR("Failed to %s the bus of the RGB strip (%d)", active ? "resume" : "suspend", err);
        return false;
    }

    is_active = active;
    return true;
}

#else

static inline bool set_bus_active(bool active) { return true; }

#endif // STRIP_HAS_SPI_BUS

// LEDs that keep their power can hold colors from before a restart
static bool needs_clear = !IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER);

// Return whether the LEDs can take a frame. Without the bus they stay dark until the next tick that
// wants light.
static bool light_up(void) {
    if (!set_bus_active(true)) {
        return false;
    }

    zmk_rgb_set_ext_power(true);
    needs_clear = true;
    return true;
}

static void go_dark(void) {
    // LEDs without power have no colors to clear
    if (needs_clear && zmk_rgb_has_ext_power()) {
        zmk_led_write_pixels(0);
    }

    needs_clear = false;
    zmk_rgb_set_ext_power(false);
    set_bus_active(false);
}

static void power_on_redraw_cb(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(power_on_redraw_work, power_on_redraw_cb);

// Send a frame that no timer repeats again soon after the power came on
static void update_power_on_redraw(bool needed) {
    const int64_t elapsed = get_millis_since_power_on();
    if (!needed || elapsed >= POWER_ON_REDRAW_2_MILLIS) {
        k_work_cancel_delayable(&power_on_redraw_work);
        return;
    }

    const int64_t due =
        elapsed < POWER_ON_REDRAW_1_MILLIS ? POWER_ON_REDRAW_1_MILLIS : POWER_ON_REDRAW_2_MILLIS;
    k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &power_on_redraw_work,
                                K_MSEC(due - elapsed));
}

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

static void zmk_rgb_underglow_tick(struct k_work *work) {
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    if (!atomic_get(&is_started)) {
        return;
    }
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

    if (atomic_test_bit(&inhibit, RGB_INHIBIT_SLEEP)) {
        return;
    }

    zmk_led_update_brt_max();

    k_spinlock_key_t key = k_spin_lock(&state_lock);
    struct rgb_underglow_state current = state;
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    // Keep the copy off the small stack of this queue
    static struct led_input display;
    display = input;
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    if (restart_animation) {
        restart_animation = false;
        animation_step = 0;
    }
    k_spin_unlock(&state_lock, key);

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    const bool is_picture = display.show == ZMK_LED_SHOW_PICTURE;
    const bool is_forced = is_picture && display.forced;
    const bool light_wanted = is_light_wanted(&current, &display);
    __maybe_unused const bool warning_wanted = is_warning_wanted(&current, &display);
#else
    const bool is_picture = false;
    const bool is_forced = false;
    const bool light_wanted = current.on;
    __maybe_unused const bool warning_wanted = current.on;
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

    if (status_state.active) {
        // Submissions to the work queue can be coalesced: recalculate the
        // current status animation step based on uptime.
        int64_t elapsed = k_uptime_get() - status_state.started_at;
        status_state.animation_step = MIN(elapsed, STATUS_DWELL_MILLIS) / FRAME_MILLIS;
        status_state.active = elapsed < STATUS_DWELL_MILLIS;
    }
    const bool status_active = status_state.active && !is_forced;

    bool warning_active = false;
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    uint8_t state_of_charge = get_battery_level();

    if (state_of_charge < LOW_BATTERY_THRESHOLD) {
        atomic_set_bit(&inhibit, RGB_INHIBIT_LOW_BATTERY);
    } else if (state_of_charge >= LOW_BATTERY_THRESHOLD + LOW_BATTERY_HYSTERESIS) {
        atomic_clear_bit(&inhibit, RGB_INHIBIT_LOW_BATTERY);
    }

    // If the underglow is inhibited by low battery but the user tried to
    // re-enable it, display a warning.
    int64_t warning_elapsed;
    warning_active =
        zmk_rgb_underglow_update_low_battery_warning(warning_wanted, &warning_elapsed) &&
        !is_forced;
#endif

    static bool pixels_dirty = false;
    bool underglow_active = light_wanted && (is_forced || atomic_get(&inhibit) == 0);
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    if (underglow_active && is_picture) {
        // An all black picture needs no power
        underglow_active = draw_picture(&display, current.color.b);
        pixels_dirty = true;
    }
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    const bool draws_effect = underglow_active && !is_picture;
    bool leds_active = underglow_active || warning_active || status_active;

    if (draws_effect) {
        switch (current.current_effect) {
        case UNDERGLOW_EFFECT_SOLID:
            zmk_rgb_underglow_effect_solid(&current);
            break;
        case UNDERGLOW_EFFECT_BREATHE:
            zmk_rgb_underglow_effect_breathe(&current);
            break;
        case UNDERGLOW_EFFECT_SPECTRUM:
            zmk_rgb_underglow_effect_spectrum(&current);
            break;
        case UNDERGLOW_EFFECT_SWIRL:
            zmk_rgb_underglow_effect_swirl(&current);
            break;
        }
        pixels_dirty = true;
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    } else if (warning_active) {
        zmk_rgb_underglow_low_battery_warning(warning_elapsed);
        pixels_dirty = true;
#endif
    } else if (pixels_dirty && !underglow_active) {
        memset(pixels, 0, sizeof(struct led_rgb) * STRIP_NUM_PIXELS);
        pixels_dirty = false;
    }

    int status_blend = status_active ? zmk_led_generate_status() : 0;

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    const bool is_lit = leds_active && light_up();
    if (is_lit) {
        zmk_led_write_pixels(status_blend);
    } else {
        go_dark();
    }

    // Repeat only what moves. Everything else is drawn again when it changes.
    const bool is_animated =
        is_lit && (warning_active || status_active ||
                   (draws_effect && current.current_effect != UNDERGLOW_EFFECT_SOLID));
    zmk_rgb_underglow_update_timer(is_animated);
    update_power_on_redraw(is_lit && !is_animated);
#else
    if (leds_active) {
        zmk_rgb_set_ext_power(true);
    }

    // Needed even when leds aren't active, to write a final zeroed pixel buffer
    zmk_led_write_pixels(status_blend);

    if (!leds_active) {
        zmk_rgb_set_ext_power(false);
    }

    zmk_rgb_underglow_update_timer(leds_active);
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)
}

K_WORK_DEFINE(underglow_tick_work, zmk_rgb_underglow_tick);

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)

static void power_on_redraw_cb(struct k_work *work) {
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
}

// Draw again after a change of something the brightness depends on
static __maybe_unused void redraw_if_light_wanted(void) {
    k_spinlock_key_t key = k_spin_lock(&state_lock);
    const bool wanted = is_light_wanted(&state, &input);
    k_spin_unlock(&state_lock, key);

    if (wanted) {
        k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
    }
}

#if IS_ENABLED(CONFIG_ZMK_SPLIT)

// The highest brightness depends on the transport
static int rgb_underglow_transport_listener(const zmk_event_t *eh) {
    redraw_if_light_wanted();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(rgb_underglow_transport, rgb_underglow_transport_listener);
ZMK_SUBSCRIPTION(rgb_underglow_transport, zmk_split_transport_changed);

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT)

void zmk_rgb_underglow_start(void) {
    atomic_set(&is_started, 1);
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
}

void zmk_rgb_underglow_get_led_state(struct zmk_led_state *led_state) {
    k_spinlock_key_t key = k_spin_lock(&state_lock);
    *led_state = (struct zmk_led_state){
        .on = state.on,
        .layers = input.layers,
        .effect = {.color = state.color,
                   .effect = state.current_effect,
                   .speed = state.animation_speed},
    };
    k_spin_unlock(&state_lock, key);
}

void zmk_rgb_underglow_power_changed(void) {
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
}

bool zmk_rgb_underglow_is_color_visible(const struct zmk_led_rgb *color, uint8_t brightness,
                                        bool is_dimmed) {
    // As draw_picture scales a color, with the limit of now and not of the last frame
    const int scale = CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN +
                      (get_brt_max() - CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN) * brightness / BRT_MAX;
    const int value = MAX(color->r, MAX(color->g, color->b)) * scale / BRT_MAX;

    return value >= (is_dimmed ? 2 : 1);
}

void zmk_rgb_underglow_request_low_battery_warning(void) {
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    atomic_set(&low_battery_warning_requested, 1);
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
}

int zmk_rgb_underglow_set_display(const struct zmk_led_display *display) {
    const struct zmk_led_effect *effect = display->effect;

    if (display->show > ZMK_LED_SHOW_PICTURE) {
        return -EINVAL;
    }

    if (effect && (effect->effect >= UNDERGLOW_EFFECT_NUMBER || effect->color.h > HUE_MAX ||
                   effect->color.s > SAT_MAX || effect->color.b > BRT_MAX || effect->speed < 1 ||
                   effect->speed > SPD_MAX)) {
        return -EINVAL;
    }

    k_spinlock_key_t key = k_spin_lock(&state_lock);
    input.show = display->show;
    input.forced = display->forced;

    if (display->picture) {
        memcpy(input.picture, display->picture, sizeof(input.picture));
    }

    if (display->palette) {
        memcpy(input.palette, display->palette, sizeof(input.palette));
    }

    if (effect) {
        if (state.current_effect != effect->effect) {
            restart_animation = true;
        }

        input.has_effect = true;
        state.current_effect = effect->effect;
        state.color = effect->color;
        state.animation_speed = effect->speed;
    }
    k_spin_unlock(&state_lock, key);

    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);

    return 0;
}

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

static void zmk_rgb_underglow_tick_handler(struct k_timer *timer) {
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
}

K_TIMER_DEFINE(underglow_tick, zmk_rgb_underglow_tick_handler, NULL);

static void zmk_rgb_underglow_update_timer(bool needed) {
    static bool running = false;

    if (needed && !running) {
        k_timer_start(&underglow_tick, K_MSEC(FRAME_MILLIS), K_MSEC(FRAME_MILLIS));
    } else if (!needed && running) {
        k_timer_stop(&underglow_tick);
    }
    running = needed;
}

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
// The underglow update timer stops while underglow is disabled for low battery,
// so we need to manually wake it up by scheduling a tick if the battery level
// changes.
static int rgb_underglow_battery_listener(const zmk_event_t *eh) {
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    // Fixed colors have no timer that picks up the new level
    redraw_if_light_wanted();
#else
    if (get_state().on && atomic_test_bit(&inhibit, RGB_INHIBIT_LOW_BATTERY)) {
        k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
    }
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(rgb_underglow_battery, rgb_underglow_battery_listener);
ZMK_SUBSCRIPTION(rgb_underglow_battery, zmk_battery_state_changed);
#endif

#if IS_ENABLED(CONFIG_ZMK_SLEEP) || IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_IDLE) ||          \
    IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_USB)
// Sets or clears an inhibit reason and schedules a tick to apply it if it changed
static void zmk_rgb_underglow_set_inhibit(enum rgb_inhibit reason, bool inhibited) {
    bool changed;
    if (inhibited) {
        changed = !atomic_test_and_set_bit(&inhibit, reason);
    } else {
        changed = atomic_test_and_clear_bit(&inhibit, reason);
    }

    if (changed) {
        k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
    }
}
#endif

#if IS_ENABLED(CONFIG_ZMK_SLEEP)
// ZMK's sleep is implemented by sys_poweroff(). Because the next tick might not
// run between the activity change and poweroff, disable the timer and and cut
// power directly.
static void zmk_rgb_underglow_sleep(void) {
    struct k_work_sync sync;

    atomic_set_bit(&inhibit, RGB_INHIBIT_SLEEP);
    k_work_cancel_sync(&underglow_tick_work, &sync);

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    atomic_clear(&low_battery_warning_requested);
#endif
    zmk_rgb_underglow_update_timer(false);
    zmk_rgb_set_ext_power(false);
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    update_power_on_redraw(false);
    needs_clear = false;
    set_bus_active(false);
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)
}

// Because sleep is implemented by sys_poweroff(), we can only recover from
// sleep without a reset if sleep was aborted. If that happened, we need to
// clear the inhibit flag and resume what we were doing. This is a no-op unless
// the inhibit flag was set.
static void zmk_rgb_underglow_end_sleep(void) {
    zmk_rgb_underglow_set_inhibit(RGB_INHIBIT_SLEEP, false);
}
#endif

#if IS_ENABLED(CONFIG_ZMK_SLEEP) || IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_IDLE)
static int rgb_underglow_activity_listener(const zmk_event_t *eh) {
    const struct zmk_activity_state_changed *ev = as_zmk_activity_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (ev->state == ZMK_ACTIVITY_SLEEP) {
#if IS_ENABLED(CONFIG_ZMK_SLEEP)
        zmk_rgb_underglow_sleep();
#endif
    } else if (ev->state == ZMK_ACTIVITY_IDLE) {
#if IS_ENABLED(CONFIG_ZMK_SLEEP)
        zmk_rgb_underglow_end_sleep();
#endif
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_IDLE)
        zmk_rgb_underglow_set_inhibit(RGB_INHIBIT_IDLE, true);
#endif
    } else {
#if IS_ENABLED(CONFIG_ZMK_SLEEP)
        zmk_rgb_underglow_end_sleep();
#endif
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_IDLE)
        zmk_rgb_underglow_set_inhibit(RGB_INHIBIT_IDLE, false);
#endif
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(rgb_underglow_activity, rgb_underglow_activity_listener);
ZMK_SUBSCRIPTION(rgb_underglow_activity, zmk_activity_state_changed);
#endif

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_USB)
static int rgb_underglow_usb_listener(const zmk_event_t *eh) {
    zmk_rgb_underglow_set_inhibit(RGB_INHIBIT_USB, !zmk_usb_is_powered());
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(rgb_underglow_usb, rgb_underglow_usb_listener);
ZMK_SUBSCRIPTION(rgb_underglow_usb, zmk_usb_conn_state_changed);
#endif

#if IS_ENABLED(CONFIG_SETTINGS)

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)

// Saved beside the state, since other firmware reads the state too and has no value for the layers
struct rgb_underglow_mode {
    uint8_t version;
    uint8_t layers;
};

#define UNDERGLOW_MODE_VERSION 1

static int load_mode(size_t len, settings_read_cb read_cb, void *cb_arg) {
    struct rgb_underglow_mode mode;
    if (len != sizeof(mode)) {
        return -EINVAL;
    }

    int rc = read_cb(cb_arg, &mode, sizeof(mode));
    if (rc != sizeof(mode)) {
        return rc < 0 ? rc : -EINVAL;
    }

    if (mode.version != UNDERGLOW_MODE_VERSION) {
        return -ENOTSUP;
    }

    k_spinlock_key_t key = k_spin_lock(&state_lock);
    input.layers = mode.layers != 0;
    k_spin_unlock(&state_lock, key);

    return 0;
}

static void save_mode(void) {
    k_spinlock_key_t key = k_spin_lock(&state_lock);
    const struct rgb_underglow_mode mode = {.version = UNDERGLOW_MODE_VERSION,
                                            .layers = input.layers};
    k_spin_unlock(&state_lock, key);

    settings_save_one("rgb/underglow/mode", &mode, sizeof(mode));
}

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

static int rgb_settings_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    const char *next;
    int rc;

    if (settings_name_steq(name, "state", &next) && !next) {
        if (len != sizeof(state)) {
            return -EINVAL;
        }

        struct rgb_underglow_state loaded_state;
        rc = read_cb(cb_arg, &loaded_state, sizeof(loaded_state));
        if (rc != sizeof(loaded_state)) {
            return rc < 0 ? rc : -EINVAL;
        }

        // Start animations from the beginning, whatever earlier firmware saved
        loaded_state.animation_step = 0;

        k_spinlock_key_t key = k_spin_lock(&state_lock);
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
        if (input.has_effect) {
            loaded_state.color = state.color;
            loaded_state.current_effect = state.current_effect;
            loaded_state.animation_speed = state.animation_speed;
        }
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)
        state = loaded_state;
        k_spin_unlock(&state_lock, key);

        if (loaded_state.on) {
            k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
        }

        return 0;
    }

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    if (settings_name_steq(name, "mode", &next) && !next) {
        return load_mode(len, read_cb, cb_arg);
    }
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

    return -ENOENT;
}

SETTINGS_STATIC_HANDLER_DEFINE(rgb_underglow, "rgb/underglow", NULL, rgb_settings_set, NULL, NULL);

static void zmk_rgb_underglow_save_state_work(struct k_work *_work) {
    struct rgb_underglow_state saved_state = get_state();

    LOG_DBG("Save the underglow");
    settings_save_one("rgb/underglow/state", &saved_state, sizeof(saved_state));
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    save_mode();
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)
}

static struct k_work_delayable underglow_save_work;
#endif

static int zmk_rgb_underglow_init(void) {
    led_strip = DEVICE_DT_GET(STRIP_CHOSEN);

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
    if (!device_is_ready(ext_power)) {
        LOG_ERR("External power device \"%s\" is not ready", ext_power->name);
        return -ENODEV;
    }
#endif

#if IS_ENABLED(CONFIG_SETTINGS)
    k_work_init_delayable(&underglow_save_work, zmk_rgb_underglow_save_state_work);
#endif

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_AUTO_OFF_USB)
    if (!zmk_usb_is_powered()) {
        atomic_set_bit(&inhibit, RGB_INHIBIT_USB);
    }
#endif

    if (get_state().on) {
        k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
    }

    return 0;
}

int zmk_rgb_underglow_save_state(void) {
#if IS_ENABLED(CONFIG_SETTINGS)
    int ret = k_work_reschedule(&underglow_save_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE));
    return MIN(ret, 0);
#else
    return 0;
#endif
}

int zmk_rgb_underglow_get_state(bool *on_off) {
    if (!led_strip)
        return -ENODEV;

    *on_off = get_state().on;
    return 0;
}

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)

// Compare with the real power, and leave the saved state to the external power keys. The LEDs go
// dark far too often to write that to flash.
static int get_ext_power(void) { return zmk_ext_power_generic_is_on(ext_power); }

static int switch_ext_power(bool on) { return zmk_ext_power_generic_set_unsaved(ext_power, on); }

#else

static int get_ext_power(void) { return ext_power_get(ext_power); }

static int switch_ext_power(bool on) {
    return on ? ext_power_enable(ext_power) : ext_power_disable(ext_power);
}

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

#endif // IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)

static bool zmk_rgb_has_ext_power(void) {
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
    return get_ext_power() > 0;
#else
    return true;
#endif // IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
}

static int64_t get_millis_since_power_on(void) {
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
    return k_uptime_get() - zmk_ext_power_generic_on_since(ext_power);
#else
    // The LEDs have had their power since before this start
    return POWER_ON_REDRAW_2_MILLIS;
#endif // IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
}

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

static void zmk_rgb_set_ext_power(bool wanted) {
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER)
    static int last_rc = 0;

    if (ext_power == NULL)
        return;

    int current_power = get_ext_power();
    if (current_power < 0) {
        LOG_ERR("Unable to examine EXT_POWER: %d", current_power);
        current_power = 0;
    }

    // Called every frame, so only log errors once
    int rc = 0;
    if (wanted && !current_power) {
        rc = switch_ext_power(true);
        if (rc != 0 && rc != last_rc) {
            LOG_ERR("Unable to enable EXT_POWER: %d", rc);
        }
    } else if (!wanted && current_power) {
        rc = switch_ext_power(false);
        if (rc != 0 && rc != last_rc) {
            LOG_ERR("Unable to disable EXT_POWER: %d", rc);
        }
    }
    last_rc = rc;
#endif // CONFIG_ZMK_RGB_UNDERGLOW_EXT_POWER
}

// Let the owner of the LEDs work out what both halves show after a change of the RGB state
static void request_display(void) {
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
    zmk_led_display_request();
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
}

int zmk_rgb_underglow_on(void) {
    if (!led_strip)
        return -ENODEV;

    k_spinlock_key_t key = k_spin_lock(&state_lock);
    __maybe_unused const bool was_on = state.on;
    state.on = true;
    restart_animation = true;
    k_spin_unlock(&state_lock, key);

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    if (!was_on) {
        atomic_set(&low_battery_warning_requested, 1);
    }
#endif
    // Turning underglow on manually overrides USB auto-off until the next USB change.
    atomic_clear_bit(&inhibit, RGB_INHIBIT_USB);

    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
    request_display();

    return zmk_rgb_underglow_save_state();
}

int zmk_rgb_underglow_off(void) {
    if (!led_strip)
        return -ENODEV;

    k_spinlock_key_t key = k_spin_lock(&state_lock);
    state.on = false;
    k_spin_unlock(&state_lock, key);

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    atomic_clear(&low_battery_warning_requested);
#endif
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
    request_display();

    return zmk_rgb_underglow_save_state();
}

// Without the feature the frame timer runs as long as the LEDs are lit and picks up the change
static void redraw_after_change(void) {
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    request_display();
}

static void set_color(struct zmk_led_hsb color) {
    k_spinlock_key_t key = k_spin_lock(&state_lock);
    state.color = color;
    k_spin_unlock(&state_lock, key);

    redraw_after_change();
}

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)

// Step through the layer colors and then the effects in their own order
int zmk_rgb_underglow_calc_effect(int direction) {
    const int choices = UNDERGLOW_EFFECT_NUMBER + 1;

    k_spinlock_key_t key = k_spin_lock(&state_lock);
    const int current = input.layers ? 0 : state.current_effect + 1;
    k_spin_unlock(&state_lock, key);

    const int next = (current + choices + direction) % choices;

    return next == 0 ? ZMK_LED_EFFECT_LAYERS : next - 1;
}

#else

int zmk_rgb_underglow_calc_effect(int direction) {
    return (get_state().current_effect + UNDERGLOW_EFFECT_NUMBER + direction) %
           UNDERGLOW_EFFECT_NUMBER;
}

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

int zmk_rgb_underglow_select_effect(int effect) {
    if (!led_strip)
        return -ENODEV;

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    const bool is_layers = effect == ZMK_LED_EFFECT_LAYERS;
#else
    const bool is_layers = false;
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

    if (!is_layers && (effect < 0 || effect >= UNDERGLOW_EFFECT_NUMBER)) {
        return -EINVAL;
    }

    k_spinlock_key_t key = k_spin_lock(&state_lock);
    if (!is_layers) {
        state.current_effect = effect;
        restart_animation = true;
    }
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    input.layers = is_layers;
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    k_spin_unlock(&state_lock, key);

    redraw_after_change();

    return zmk_rgb_underglow_save_state();
}

int zmk_rgb_underglow_cycle_effect(int direction) {
    return zmk_rgb_underglow_select_effect(zmk_rgb_underglow_calc_effect(direction));
}

// Returns whether a toggle should result in a turn-on or turn-off action
int zmk_rgb_underglow_calc_toggle(bool *turn_on) {
    if (!led_strip)
        return -ENODEV;

    *turn_on = !get_state().on || atomic_test_bit(&inhibit, RGB_INHIBIT_USB);
    return 0;
}

int zmk_rgb_underglow_toggle(void) {
    bool turn_on;
    int err = zmk_rgb_underglow_calc_toggle(&turn_on);
    if (err) {
        return err;
    }

    return turn_on ? zmk_rgb_underglow_on() : zmk_rgb_underglow_off();
}

static void zmk_rgb_underglow_status_start(struct k_work *work) {
    int64_t now = k_uptime_get();
    int64_t elapsed = now - status_state.started_at;
    if (!status_state.active || elapsed >= STATUS_DWELL_MILLIS) {
        // start a new fade-in
        elapsed = 0;
    } else {
        // continue fade-in if fading, otherwise reset to the end of the fade-in
        // period.
        elapsed = MIN(elapsed, STATUS_FADE_IN_MILLIS);
    }
    status_state.started_at = now - elapsed;
    status_state.animation_step = elapsed / FRAME_MILLIS;
    status_state.active = true;
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_tick_work);
}

K_WORK_DEFINE(underglow_status_start_work, zmk_rgb_underglow_status_start);

int zmk_rgb_underglow_status(void) {
    if (!led_strip) {
        return -ENODEV;
    }

    // Leave the LEDs of a half without indicators alone
    if (IS_ENABLED(CONFIG_ZMK_LED_COLORS) && !UNDERGLOW_INDICATORS_ENABLED) {
        return 0;
    }

    // restart in the low priority workqueue to avoid racing an in-progress frame
    int ret = k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &underglow_status_start_work);
    return MIN(ret, 0);
}

int zmk_rgb_underglow_set_hsb(struct zmk_led_hsb color) {
    if (color.h > HUE_MAX || color.s > SAT_MAX || color.b > BRT_MAX) {
        return -ENOTSUP;
    }

    set_color(color);

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    // The color and brightness keys end up here and not in the functions below, which do save
    return zmk_rgb_underglow_save_state();
#else
    return 0;
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)
}

struct zmk_led_hsb zmk_rgb_underglow_calc_hue(int direction) {
    struct zmk_led_hsb color = get_state().color;

    color.h += HUE_MAX + (direction * CONFIG_ZMK_RGB_UNDERGLOW_HUE_STEP);
    color.h %= HUE_MAX;

    return color;
}

struct zmk_led_hsb zmk_rgb_underglow_calc_sat(int direction) {
    struct zmk_led_hsb color = get_state().color;

    int s = color.s + (direction * CONFIG_ZMK_RGB_UNDERGLOW_SAT_STEP);
    if (s < 0) {
        s = 0;
    } else if (s > SAT_MAX) {
        s = SAT_MAX;
    }
    color.s = s;

    return color;
}

struct zmk_led_hsb zmk_rgb_underglow_calc_brt(int direction) {
    struct zmk_led_hsb color = get_state().color;

    int b = color.b + (direction * CONFIG_ZMK_RGB_UNDERGLOW_BRT_STEP);
    color.b = CLAMP(b, 0, BRT_MAX);

    return color;
}

int zmk_rgb_underglow_change_hue(int direction) {
    if (!led_strip)
        return -ENODEV;

    set_color(zmk_rgb_underglow_calc_hue(direction));

    return zmk_rgb_underglow_save_state();
}

int zmk_rgb_underglow_change_sat(int direction) {
    if (!led_strip)
        return -ENODEV;

    set_color(zmk_rgb_underglow_calc_sat(direction));

    return zmk_rgb_underglow_save_state();
}

int zmk_rgb_underglow_change_brt(int direction) {
    if (!led_strip)
        return -ENODEV;

    set_color(zmk_rgb_underglow_calc_brt(direction));

    return zmk_rgb_underglow_save_state();
}

int zmk_rgb_underglow_change_spd(int direction) {
    if (!led_strip)
        return -ENODEV;

    k_spinlock_key_t key = k_spin_lock(&state_lock);
    if (state.animation_speed == 1 && direction < 0) {
        k_spin_unlock(&state_lock, key);
        return 0;
    }

    state.animation_speed += direction;

    if (state.animation_speed > SPD_MAX) {
        state.animation_speed = SPD_MAX;
    }
    k_spin_unlock(&state_lock, key);

    redraw_after_change();

    return zmk_rgb_underglow_save_state();
}

SYS_INIT(zmk_rgb_underglow_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

#if IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)

bool zmk_rgb_underglow_test_is_timer_running(void) {
    return k_timer_remaining_ticks(&underglow_tick) > 0;
}

bool zmk_rgb_underglow_test_is_tick_pending(void) {
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    if (k_work_delayable_is_pending(&power_on_redraw_work)) {
        return true;
    }
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)

    return k_work_is_pending(&underglow_tick_work);
}

#endif // IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)
