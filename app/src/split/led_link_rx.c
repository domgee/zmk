/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <zmk/led_link.h>
#include <zmk/rgb_underglow.h>

#define LED_MAP_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zmk_led_map)
#define LED_COUNT DT_PROP_LEN_OR(LED_MAP_NODE, peripheral_leds, 0)
#define PICTURE_PARTS DIV_ROUND_UP(LED_COUNT, ZMK_LED_LINK_DATA_SIZE)

BUILD_ASSERT(LED_COUNT <= ZMK_LED_LINK_MAX_LEDS, "Too many LEDs for the parts of a picture");
BUILD_ASSERT(sizeof(struct zmk_led_rgb) == 3, "The palette is kept as it is sent");

// Polls between two reports that this half has nothing, while no part comes
#define REPORT_POLLS 16
// Reports per session that this half has nothing
#define REPORT_COUNT 3
// Time that an RGB command to turn the LEDs on waits for the state that lights them
#define WARNING_MILLIS 1000

// The parts of a palette or picture that came in so far
struct collection {
    // 0 while there is none
    uint16_t generation;
    uint8_t parts;
    bool is_complete;
};

// Everything below is read and written under the lock, from the Bluetooth thread, the callback of
// the UART and the system work queue
static struct k_spinlock lock;

static struct zmk_led_rgb palette[ZMK_LED_PALETTE_COLORS];
static uint8_t picture[MAX(LED_COUNT, 1)];
static struct collection palette_parts;
static struct collection picture_parts;

// The newest state, which waits for its palette and picture when it is not shown yet
static uint8_t state[ZMK_LED_LINK_STATE_SIZE];
static uint16_t state_generation;
static bool is_state_waiting;

// The other half has sent a state in this session, so it decides what the LEDs show
static bool has_authority;
static enum zmk_led_show shown = ZMK_LED_SHOW_LEGACY;
// The link showed light over the cable, which the polls keep alive
static bool is_lit_wired;

// The session of the cable
static bool has_poll;
static int64_t last_poll;
static bool has_part;
static uint8_t polls_since_report;
static uint8_t reports_left;

static bool is_status_waiting;
static uint16_t status_generation;

// An RGB command to turn the LEDs on came while they were dark
static bool is_warning_waiting;
static int64_t warning_since;

static void forget_parts(void) {
    palette_parts = (struct collection){0};
    picture_parts = (struct collection){0};
    is_state_waiting = false;
}

static void show_dark(void) {
    shown = ZMK_LED_SHOW_DARK;
    zmk_led_link_peripheral_show(&(struct zmk_led_display){.show = ZMK_LED_SHOW_DARK});
}

static void collect(struct collection *collection, uint8_t *content, uint8_t part_count,
                    uint8_t part, uint16_t generation, const uint8_t *data, size_t len) {
    // The first part starts again also for the same generation, since the other half sends a whole
    // palette or picture from its first part
    if (collection->generation != generation || part == 0) {
        *collection = (struct collection){.generation = generation};
    }

    memcpy(&content[part * ZMK_LED_LINK_DATA_SIZE], data, len);
    collection->parts |= BIT(part);
    collection->is_complete = collection->parts == BIT_MASK(part_count);
}

// Show the newest state when all it needs is there. Returns what the caller does next.
static uint32_t show_state(bool is_wired, int64_t now) {
    const bool is_picture = state[0] == ZMK_LED_LINK_MODE_PICTURE;

    if (!is_state_waiting) {
        return 0;
    }

    // Leave the LEDs as they are until the palette and the picture of this state are complete
    if (is_picture && !(palette_parts.is_complete && picture_parts.is_complete &&
                        palette_parts.generation == sys_get_le16(&state[8]) &&
                        picture_parts.generation == sys_get_le16(&state[10]))) {
        return 0;
    }

    const struct zmk_led_effect effect = {
        .color = {.h = sys_get_le16(&state[3]), .s = state[5], .b = state[6]},
        .effect = state[2],
        .speed = state[7],
    };
    struct zmk_led_display display = {
        .show = is_picture ? ZMK_LED_SHOW_PICTURE : ZMK_LED_SHOW_EFFECT,
        .forced = is_picture && (state[1] & ZMK_LED_LINK_FLAG_FORCED),
        .picture = is_picture ? picture : NULL,
        .palette = is_picture ? palette : NULL,
        .effect = &effect,
    };

    is_state_waiting = false;

    // Go dark for a mode or a value of later firmware
    if (state[0] == ZMK_LED_LINK_MODE_DARK || state[0] > ZMK_LED_LINK_MODE_PICTURE ||
        zmk_led_link_peripheral_show(&display) < 0) {
        show_dark();
    } else {
        shown = display.show;
    }

    uint32_t actions = 0;
    const bool is_lit = shown != ZMK_LED_SHOW_DARK;

    is_lit_wired = is_wired && is_lit;
    if (is_lit_wired) {
        actions |= ZMK_LED_LINK_RX_WATCH_POLLS;
    }

    if (is_wired) {
        is_status_waiting = true;
        status_generation = state_generation;
        actions |= ZMK_LED_LINK_RX_SEND_STATUS;
    }

    if (is_lit && is_warning_waiting) {
        is_warning_waiting = false;

        if (now - warning_since <= WARNING_MILLIS) {
            actions |= ZMK_LED_LINK_RX_WARN;
        }
    }

    return actions;
}

static uint32_t receive_locked(const uint8_t *data, size_t len, bool is_wired, int64_t now) {
    const uint8_t part = data[1];
    const uint16_t generation = sys_get_le16(&data[2]);
    const uint8_t *content = &data[ZMK_LED_LINK_HEAD_SIZE];
    const size_t content_len = len - ZMK_LED_LINK_HEAD_SIZE;

    if (generation == 0) {
        return 0;
    }

    switch (data[0]) {
    case ZMK_LED_LINK_KIND_STATE:
        // A longer state of later firmware has the known values first
        if (part != 0 || content_len < ZMK_LED_LINK_STATE_SIZE) {
            return 0;
        }

        memcpy(state, content, sizeof(state));
        state_generation = generation;
        is_state_waiting = true;
        has_authority = true;
        break;
    case ZMK_LED_LINK_KIND_PALETTE:
        if (part >= ZMK_LED_LINK_PALETTE_PARTS || content_len != ZMK_LED_LINK_DATA_SIZE) {
            return 0;
        }

        collect(&palette_parts, (uint8_t *)palette, ZMK_LED_LINK_PALETTE_PARTS, part, generation,
                content, content_len);
        break;
    case ZMK_LED_LINK_KIND_PICTURE:
        if (part >= PICTURE_PARTS ||
            content_len != MIN(LED_COUNT - part * ZMK_LED_LINK_DATA_SIZE, ZMK_LED_LINK_DATA_SIZE)) {
            return 0;
        }

        collect(&picture_parts, picture, PICTURE_PARTS, part, generation, content, content_len);
        break;
    default:
        return 0;
    }

    has_part = true;

    return show_state(is_wired, now);
}

uint32_t zmk_led_link_rx_receive(const uint8_t *data, size_t len, bool is_wired, int64_t now) {
    if (len < ZMK_LED_LINK_HEAD_SIZE || len > ZMK_LED_LINK_PART_SIZE) {
        return 0;
    }

    k_spinlock_key_t key = k_spin_lock(&lock);
    const uint32_t actions = receive_locked(data, len, is_wired, now);
    k_spin_unlock(&lock, key);

    return actions;
}

uint32_t zmk_led_link_rx_poll_seen(int64_t now) {
    k_spinlock_key_t key = k_spin_lock(&lock);

    const bool is_new_session = !has_poll || now - last_poll >= ZMK_LED_LINK_POLL_GAP_MILLIS;
    bool reports_nothing = false;

    has_poll = true;
    last_poll = now;

    if (is_new_session) {
        // The other half may have restarted, so what was collected can be of another display. The
        // LEDs stay as they are until it sends that again.
        forget_parts();
        has_part = false;
        reports_left = REPORT_COUNT - 1;
        polls_since_report = 0;
        reports_nothing = true;
    } else if (!has_part && reports_left > 0 && ++polls_since_report >= REPORT_POLLS) {
        // The report was lost on its way, or the other half does not know it
        reports_left--;
        polls_since_report = 0;
        reports_nothing = true;
    }

    if (reports_nothing) {
        is_status_waiting = true;
        status_generation = 0;
    }

    const uint32_t actions = is_status_waiting ? ZMK_LED_LINK_RX_SEND_STATUS : 0;

    k_spin_unlock(&lock, key);

    return actions;
}

bool zmk_led_link_rx_take_status(uint16_t *generation) {
    k_spinlock_key_t key = k_spin_lock(&lock);

    const bool is_taken = is_status_waiting;
    is_status_waiting = false;
    *generation = status_generation;

    k_spin_unlock(&lock, key);

    return is_taken;
}

void zmk_led_link_rx_return_status(uint16_t generation) {
    k_spinlock_key_t key = k_spin_lock(&lock);

    // Only while the link that it belongs to is still there
    if (!is_status_waiting && has_poll) {
        is_status_waiting = true;
        status_generation = generation;
    }

    k_spin_unlock(&lock, key);
}

static void lose_link(void) {
    forget_parts();
    has_authority = false;
    is_lit_wired = false;
    has_poll = false;
    has_part = false;
    is_status_waiting = false;
    is_warning_waiting = false;
    show_dark();
}

int32_t zmk_led_link_rx_check_polls(int64_t now) {
    int32_t next = 0;

    k_spinlock_key_t key = k_spin_lock(&lock);

    if (is_lit_wired) {
        const int64_t silence = now - last_poll;

        if (!has_poll || silence >= ZMK_LED_LINK_POLL_LOSS_MILLIS) {
            lose_link();
        } else {
            next = ZMK_LED_LINK_POLL_LOSS_MILLIS - silence;
        }
    }

    k_spin_unlock(&lock, key);

    return next;
}

void zmk_led_link_rx_link_lost(void) {
    k_spinlock_key_t key = k_spin_lock(&lock);
    lose_link();
    k_spin_unlock(&lock, key);
}

uint32_t zmk_led_link_rx_rgb_command(bool is_on, int64_t now) {
    uint32_t actions = 0;

    k_spinlock_key_t key = k_spin_lock(&lock);

    if (!has_authority) {
        // The other half has older firmware or has not sent a state yet. Show the RGB state of
        // this half, which the command changes.
        if (shown != ZMK_LED_SHOW_LEGACY) {
            shown = ZMK_LED_SHOW_LEGACY;
            zmk_led_link_peripheral_show(&(struct zmk_led_display){.show = ZMK_LED_SHOW_LEGACY});
        }

        actions = ZMK_LED_LINK_RX_RUN_COMMAND;
    } else if (is_on) {
        // The command can come before the state that lights the LEDs, and the warning needs lit
        // LEDs to start
        if (shown != ZMK_LED_SHOW_DARK) {
            actions = ZMK_LED_LINK_RX_WARN;
        } else {
            is_warning_waiting = true;
            warning_since = now;
        }
    }

    k_spin_unlock(&lock, key);

    return actions;
}
