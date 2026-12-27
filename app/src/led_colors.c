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

#include <zmk/keymap.h>
#include <zmk/led_colors.h>
#include <zmk/matrix.h>
#include <zmk/settings_store.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define LED_MAP_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zmk_led_map)

// A stored layer counts its keys in one byte, and 0xFF is no key position of the options
BUILD_ASSERT(ZMK_KEYMAP_LEN < UINT8_MAX, "The LED colors have no room for this many keys");

static const struct zmk_led_rgb stock_palette[ZMK_LED_PALETTE_COLORS] = {
    {0, 0, 0},     {255, 255, 255}, {255, 0, 0},    {255, 96, 0},  {255, 200, 0}, {128, 255, 0},
    {0, 255, 0},   {0, 255, 128},   {0, 255, 255},  {0, 128, 255}, {0, 0, 255},   {128, 0, 255},
    {255, 0, 255}, {255, 0, 128},   {255, 160, 64}, {64, 64, 64},
};

static const struct zmk_led_options stock_options = {
    .timeout_s = 30,
    .digit_positions = DT_PROP(LED_MAP_NODE, digit_keys),
    .tens_color = 10,
    .ones_color = 6,
    .both_color = 4,
    .background_color = ZMK_LED_NO_COLOR,
};

static uint8_t layer_colors[ZMK_KEYMAP_LAYERS_LEN][ZMK_KEYMAP_LEN];
static struct zmk_led_rgb palette[ZMK_LED_PALETTE_COLORS];
static struct zmk_led_options options;

// The layers with a color on any key, so the LEDs know without a search whether there is any
static uint32_t colored_layers;

// What was edited since the last load or save
static uint32_t changed_layers;
static bool palette_changed;
static bool options_changed;

BUILD_ASSERT(ZMK_KEYMAP_LAYERS_LEN <= 32, "The changed layers need a bit for each layer");

static bool is_color(uint8_t value) {
    return value < ZMK_LED_PALETTE_COLORS || value == ZMK_LED_NO_COLOR;
}

static void note_layer_colors(zmk_keymap_layer_id_t layer_id) {
    bool is_colored = false;
    for (int k = 0; k < ZMK_KEYMAP_LEN && !is_colored; k++) {
        is_colored = layer_colors[layer_id][k] != ZMK_LED_NO_COLOR;
    }

    WRITE_BIT(colored_layers, layer_id, is_colored);
}

bool zmk_led_colors_has_colors(void) {
    // A removed layer keeps its colors for an undo and shows none
    for (int layer_id = 0; layer_id < ZMK_KEYMAP_LAYERS_LEN; layer_id++) {
        if ((colored_layers & BIT(layer_id)) && zmk_keymap_layer_in_order(layer_id)) {
            return true;
        }
    }

    return false;
}

const uint8_t *zmk_led_colors_get_layer(zmk_keymap_layer_id_t layer_id) {
    return layer_id < ZMK_KEYMAP_LAYERS_LEN ? layer_colors[layer_id] : NULL;
}

bool zmk_led_colors_check_layer(const uint8_t *colors, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (!is_color(colors[i])) {
            return false;
        }
    }

    return true;
}

static void put_layer(zmk_keymap_layer_id_t layer_id, const uint8_t *colors) {
    if (memcmp(layer_colors[layer_id], colors, ZMK_KEYMAP_LEN) == 0) {
        return;
    }

    memcpy(layer_colors[layer_id], colors, ZMK_KEYMAP_LEN);
    note_layer_colors(layer_id);
    WRITE_BIT(changed_layers, layer_id, 1);
}

int zmk_led_colors_set_layer(zmk_keymap_layer_id_t layer_id, const uint8_t *colors) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (layer_id >= ZMK_KEYMAP_LAYERS_LEN || !zmk_keymap_layer_in_order(layer_id)) {
        return -ENOENT;
    }

    if (!zmk_led_colors_check_layer(colors, ZMK_KEYMAP_LEN)) {
        return -EINVAL;
    }

    put_layer(layer_id, colors);

    return 0;
}

int zmk_led_colors_clear_layer(zmk_keymap_layer_id_t layer_id) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (layer_id >= ZMK_KEYMAP_LAYERS_LEN) {
        return -ENOENT;
    }

    uint8_t none[ZMK_KEYMAP_LEN];
    memset(none, ZMK_LED_NO_COLOR, sizeof(none));
    put_layer(layer_id, none);

    return 0;
}

void zmk_led_colors_layer_changed(zmk_keymap_layer_id_t layer_id) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (layer_id < ZMK_KEYMAP_LAYERS_LEN) {
        WRITE_BIT(changed_layers, layer_id, 1);
    }
}

const struct zmk_led_rgb *zmk_led_colors_get_palette(void) { return palette; }

int zmk_led_colors_set_palette(const struct zmk_led_rgb *colors) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (memcmp(palette, colors, sizeof(palette)) != 0) {
        memcpy(palette, colors, sizeof(palette));
        palette_changed = true;
    }

    return 0;
}

int zmk_led_colors_reset_palette(void) { return zmk_led_colors_set_palette(stock_palette); }

const struct zmk_led_options *zmk_led_colors_get_options(void) { return &options; }

uint32_t zmk_led_colors_check_options(const struct zmk_led_options *checked) {
    uint32_t invalid = 0;

    if (checked->timeout_s != 0 &&
        !IN_RANGE(checked->timeout_s, ZMK_LED_TIMEOUT_MIN_S, ZMK_LED_TIMEOUT_MAX_S)) {
        invalid |= ZMK_LED_INVALID_TIMING;
    }

    for (int i = 0; i < ZMK_LED_DIGIT_COUNT; i++) {
        if (checked->digit_positions[i] >= ZMK_KEYMAP_LEN) {
            invalid |= ZMK_LED_INVALID_KEYS;
        }

        // A key that shows two digits could not tell them apart
        for (int k = 0; k < i; k++) {
            if (checked->digit_positions[k] == checked->digit_positions[i]) {
                invalid |= ZMK_LED_INVALID_KEYS;
            }
        }
    }

    if (checked->tens_color >= ZMK_LED_PALETTE_COLORS ||
        checked->ones_color >= ZMK_LED_PALETTE_COLORS ||
        checked->both_color >= ZMK_LED_PALETTE_COLORS || !is_color(checked->background_color)) {
        invalid |= ZMK_LED_INVALID_PARAMETERS;
    }

    return invalid;
}

static bool is_same_options(const struct zmk_led_options *a, const struct zmk_led_options *b) {
    return a->timeout_s == b->timeout_s &&
           memcmp(a->digit_positions, b->digit_positions, sizeof(a->digit_positions)) == 0 &&
           a->tens_color == b->tens_color && a->ones_color == b->ones_color &&
           a->both_color == b->both_color && a->background_color == b->background_color;
}

int zmk_led_colors_set_options(const struct zmk_led_options *changed) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    if (zmk_led_colors_check_options(changed) != 0) {
        return -EINVAL;
    }

    if (!is_same_options(&options, changed)) {
        options = *changed;
        options_changed = true;
    }

    return 0;
}

int zmk_led_colors_reset_options(void) { return zmk_led_colors_set_options(&stock_options); }

// Stored records. Each starts with its format version, and integers are little-endian.
#define STORED_VERSION 1

// Colors of a layer. The number of keys, then a palette index or ZMK_LED_NO_COLOR for each key.
#define STORED_LAYER_KEY_COUNT 1
#define STORED_LAYER_COLORS 2
#define STORED_LAYER_SIZE (STORED_LAYER_COLORS + ZMK_KEYMAP_LEN)

// Palette. Red, green and blue of each color.
#define STORED_PALETTE_COLORS 1
#define STORED_PALETTE_SIZE (STORED_PALETTE_COLORS + 3 * ZMK_LED_PALETTE_COLORS)

// Options. The bytes at the end are zero.
#define STORED_OPTIONS_TIMEOUT 1
#define STORED_OPTIONS_DIGITS 3
#define STORED_OPTIONS_TENS 13
#define STORED_OPTIONS_ONES 14
#define STORED_OPTIONS_BOTH 15
#define STORED_OPTIONS_BACKGROUND 16
#define STORED_OPTIONS_RESERVED 17
#define STORED_OPTIONS_SIZE 20

static bool is_layer_dirty(uint16_t layer_id) { return (changed_layers & BIT(layer_id)) != 0; }

// A removed layer keeps its colors until the next load, so an undo brings them back, but no record
static bool is_layer_in_use(uint16_t layer_id) {
    return zmk_keymap_layer_in_order(layer_id) && (colored_layers & BIT(layer_id)) != 0;
}

static size_t encode_layer(uint16_t layer_id, uint8_t *buf) {
    buf[0] = STORED_VERSION;
    buf[STORED_LAYER_KEY_COUNT] = ZMK_KEYMAP_LEN;
    memcpy(&buf[STORED_LAYER_COLORS], layer_colors[layer_id], ZMK_KEYMAP_LEN);

    return STORED_LAYER_SIZE;
}

// A record of a keyboard with another number of keys is valid
static bool verify_layer(uint16_t layer_id, const uint8_t *buf, size_t len) {
    return len >= STORED_LAYER_COLORS && len == STORED_LAYER_COLORS + buf[STORED_LAYER_KEY_COUNT] &&
           zmk_led_colors_check_layer(&buf[STORED_LAYER_COLORS], buf[STORED_LAYER_KEY_COUNT]);
}

static void load_default_layer(uint16_t layer_id) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    memset(layer_colors[layer_id], ZMK_LED_NO_COLOR, ZMK_KEYMAP_LEN);
    WRITE_BIT(colored_layers, layer_id, 0);
}

static void load_layer(uint16_t layer_id, const uint8_t *buf, size_t len) {
    // Leave the keys that the record lacks without a color
    load_default_layer(layer_id);
    memcpy(layer_colors[layer_id], &buf[STORED_LAYER_COLORS],
           MIN(buf[STORED_LAYER_KEY_COUNT], ZMK_KEYMAP_LEN));
    note_layer_colors(layer_id);
}

static void mark_layers_clean(void) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    changed_layers = 0;
}

static bool is_palette_dirty(uint16_t slot) { return palette_changed; }

static bool is_palette_in_use(uint16_t slot) {
    return memcmp(palette, stock_palette, sizeof(palette)) != 0;
}

static size_t encode_palette(uint16_t slot, uint8_t *buf) {
    buf[0] = STORED_VERSION;

    for (int i = 0; i < ZMK_LED_PALETTE_COLORS; i++) {
        uint8_t *out = &buf[STORED_PALETTE_COLORS + 3 * i];
        out[0] = palette[i].r;
        out[1] = palette[i].g;
        out[2] = palette[i].b;
    }

    return STORED_PALETTE_SIZE;
}

static bool verify_palette(uint16_t slot, const uint8_t *buf, size_t len) {
    return len == STORED_PALETTE_SIZE;
}

static void load_palette(uint16_t slot, const uint8_t *buf, size_t len) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    for (int i = 0; i < ZMK_LED_PALETTE_COLORS; i++) {
        const uint8_t *in = &buf[STORED_PALETTE_COLORS + 3 * i];
        palette[i] = (struct zmk_led_rgb){.r = in[0], .g = in[1], .b = in[2]};
    }
}

static void load_default_palette(uint16_t slot) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    memcpy(palette, stock_palette, sizeof(palette));
}

static void mark_palette_clean(void) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    palette_changed = false;
}

static bool is_options_dirty(uint16_t slot) { return options_changed; }

static bool is_options_in_use(uint16_t slot) { return !is_same_options(&options, &stock_options); }

static size_t encode_options(uint16_t slot, uint8_t *buf) {
    memset(buf, 0, STORED_OPTIONS_SIZE);
    buf[0] = STORED_VERSION;
    sys_put_le16(options.timeout_s, &buf[STORED_OPTIONS_TIMEOUT]);

    for (int i = 0; i < ZMK_LED_DIGIT_COUNT; i++) {
        buf[STORED_OPTIONS_DIGITS + i] = options.digit_positions[i];
    }

    buf[STORED_OPTIONS_TENS] = options.tens_color;
    buf[STORED_OPTIONS_ONES] = options.ones_color;
    buf[STORED_OPTIONS_BOTH] = options.both_color;
    buf[STORED_OPTIONS_BACKGROUND] = options.background_color;

    return STORED_OPTIONS_SIZE;
}

static struct zmk_led_options decode_options(const uint8_t *buf) {
    struct zmk_led_options decoded = {
        .timeout_s = sys_get_le16(&buf[STORED_OPTIONS_TIMEOUT]),
        .tens_color = buf[STORED_OPTIONS_TENS],
        .ones_color = buf[STORED_OPTIONS_ONES],
        .both_color = buf[STORED_OPTIONS_BOTH],
        .background_color = buf[STORED_OPTIONS_BACKGROUND],
    };

    for (int i = 0; i < ZMK_LED_DIGIT_COUNT; i++) {
        decoded.digit_positions[i] = buf[STORED_OPTIONS_DIGITS + i];
    }

    return decoded;
}

static bool verify_options(uint16_t slot, const uint8_t *buf, size_t len) {
    if (len != STORED_OPTIONS_SIZE) {
        return false;
    }

    for (int i = STORED_OPTIONS_RESERVED; i < STORED_OPTIONS_SIZE; i++) {
        if (buf[i] != 0) {
            return false;
        }
    }

    struct zmk_led_options decoded = decode_options(buf);

    return zmk_led_colors_check_options(&decoded) == 0;
}

static void load_options(uint16_t slot, const uint8_t *buf, size_t len) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    options = decode_options(buf);
}

static void load_default_options(uint16_t slot) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    options = stock_options;
}

static void mark_options_clean(void) {
    ZMK_SETTINGS_ASSERT_KEY_THREAD();

    options_changed = false;
}

ZMK_SETTINGS_FEATURE(led_colors_feature, ZMK_SETTINGS_FEATURE_LED_COLORS, STORED_VERSION,
                     ZMK_KEYMAP_LAYERS_LEN, STORED_LAYER_SIZE + ZMK_SETTINGS_RECORD_CRC_SIZE,
                     .slot_dirty = is_layer_dirty, .slot_in_use = is_layer_in_use,
                     .encode = encode_layer, .verify = verify_layer, .load = load_layer,
                     .apply_default = load_default_layer, .mark_clean = mark_layers_clean);

ZMK_SETTINGS_FEATURE(led_palette_feature, ZMK_SETTINGS_FEATURE_LED_PALETTE, STORED_VERSION, 1,
                     STORED_PALETTE_SIZE + ZMK_SETTINGS_RECORD_CRC_SIZE,
                     .slot_dirty = is_palette_dirty, .slot_in_use = is_palette_in_use,
                     .encode = encode_palette, .verify = verify_palette, .load = load_palette,
                     .apply_default = load_default_palette, .mark_clean = mark_palette_clean);

ZMK_SETTINGS_FEATURE(led_options_feature, ZMK_SETTINGS_FEATURE_LED_OPTIONS, STORED_VERSION, 1,
                     STORED_OPTIONS_SIZE + ZMK_SETTINGS_RECORD_CRC_SIZE,
                     .slot_dirty = is_options_dirty, .slot_in_use = is_options_in_use,
                     .encode = encode_options, .verify = verify_options, .load = load_options,
                     .apply_default = load_default_options, .mark_clean = mark_options_clean);

static int led_colors_init(void) {
    BUILD_ASSERT(DT_PROP_LEN(LED_MAP_NODE, digit_keys) == ZMK_LED_DIGIT_COUNT,
                 "The LED map needs a key for each digit from 0 to 9");

    memset(layer_colors, ZMK_LED_NO_COLOR, sizeof(layer_colors));
    memcpy(palette, stock_palette, sizeof(palette));
    options = stock_options;

    __ASSERT(zmk_led_colors_check_options(&stock_options) == 0,
             "The digit keys of the LED map are not ten different keys");

    return 0;
}

SYS_INIT(led_colors_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
