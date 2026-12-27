/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <zmk/led_link.h>
#include <zmk/rgb_underglow.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

// Sends of the whole display over the cable that get no answer before the store stops
#define MAX_ATTEMPTS 3
// Polls of the cable to wait for the answer to a display
#define ANSWER_POLLS 10
// Failed Bluetooth writes in a row before the store stops
#define MAX_FAILURES 3

#define KIND_COUNT 3

// Parts of one whole display
#define DISPLAY_PARTS (ZMK_LED_LINK_PALETTE_PARTS + part_count(ZMK_LED_LINK_KIND_PICTURE) + 1)

BUILD_ASSERT(sizeof(struct zmk_led_rgb) == 3 &&
                 sizeof(struct zmk_led_rgb[ZMK_LED_PALETTE_COLORS]) == ZMK_LED_LINK_PALETTE_SIZE,
             "The palette is sent as it is kept");
BUILD_ASSERT(ZMK_LED_LINK_PALETTE_SIZE % ZMK_LED_LINK_DATA_SIZE == 0,
             "The palette needs to fill its parts");

// The content of one kind and what the peripheral still needs of it
struct content {
    // Of the content below, 0 until it is marked for the first time
    uint16_t generation;
    // A bit for each part to send
    uint8_t dirty;
    // Every part of this generation was sent in this session
    bool is_complete;
    // The peripheral has no whole copy, so the next picture sends every part
    bool needs_all;
};

// Everything below is read and written under the lock. The key thread writes the display, the
// senders and the Bluetooth callbacks write the marks and the sessions.
static struct k_spinlock lock;

static bool has_display;
static uint8_t state[ZMK_LED_LINK_STATE_SIZE];
static uint8_t palette[ZMK_LED_LINK_PALETTE_SIZE];
static uint8_t picture[ZMK_LED_LINK_MAX_LEDS];
static uint8_t picture_len;
// Indexed by the kind minus 1
static struct content contents[KIND_COUNT];
static uint16_t last_generation;

// Counts the sessions, so a part of an earlier one is told apart
static uint32_t session;
static enum zmk_led_link_transport link;
// Nothing more is sent until the next change, session or report
static bool is_stopped;
// Failed Bluetooth writes in a row
static uint8_t failures;

// The cable. Sends of the whole display since the last answer.
static uint8_t attempts;
// Polls since the last part without an answer to the state
static uint8_t silent_polls;
// The peripheral sent an LED status in this session, so it has this feature
static bool has_peer_report;
// Parts sent in this session to a peripheral that has not reported
static uint8_t unanswered_parts;
// The display changed while the store was stopped or the store stopped with parts left to send, so
// the peripheral has an older display or half of one
static bool is_stale;
// The state that the peripheral reported as shown
static uint16_t shown_generation;

static struct content *content_of(enum zmk_led_link_kind kind) { return &contents[kind - 1]; }

static uint8_t part_count(enum zmk_led_link_kind kind) {
    switch (kind) {
    case ZMK_LED_LINK_KIND_PALETTE:
        return ZMK_LED_LINK_PALETTE_PARTS;
    case ZMK_LED_LINK_KIND_PICTURE:
        return DIV_ROUND_UP(picture_len, ZMK_LED_LINK_DATA_SIZE);
    default:
        return 1;
    }
}

static bool shows_picture(void) { return state[0] == ZMK_LED_LINK_MODE_PICTURE; }

static void mark(enum zmk_led_link_kind kind) {
    struct content *content = content_of(kind);

    content->generation = ++last_generation;
    content->dirty = BIT_MASK(part_count(kind));
    content->is_complete = false;
    content->needs_all = false;
}

// Leave out what a display without a picture does not need, also a part that waits
static void drop_picture_parts(void) {
    for (int kind = ZMK_LED_LINK_KIND_PALETTE; kind <= ZMK_LED_LINK_KIND_PICTURE; kind++) {
        struct content *content = content_of(kind);

        if (!content->is_complete) {
            content->needs_all = true;
        }

        content->dirty = 0;
    }
}

// Name the palette and the picture that the state needs, and mark it
static void mark_state(void) {
    const bool is_picture = shows_picture();

    sys_put_le16(is_picture ? content_of(ZMK_LED_LINK_KIND_PALETTE)->generation : 0, &state[8]);
    sys_put_le16(is_picture ? content_of(ZMK_LED_LINK_KIND_PICTURE)->generation : 0, &state[10]);
    mark(ZMK_LED_LINK_KIND_STATE);
}

// Send the whole display again, to a peripheral that may have nothing of it
static void mark_all(void) {
    if (!has_display) {
        return;
    }

    for (int kind = ZMK_LED_LINK_KIND_PALETTE; kind <= ZMK_LED_LINK_KIND_PICTURE; kind++) {
        if (shows_picture()) {
            mark(kind);
        } else {
            // Not needed now, and sent in full with the next picture
            *content_of(kind) =
                (struct content){.generation = content_of(kind)->generation, .needs_all = true};
        }
    }

    mark_state();
    silent_polls = 0;
    is_stale = false;
}

static bool is_dirty(void) {
    return (contents[0].dirty | contents[1].dirty | contents[2].dirty) != 0;
}

static bool can_send(enum zmk_led_link_transport transport) {
    return transport != ZMK_LED_LINK_TRANSPORT_NONE && link == transport && !is_stopped;
}

// Start the generations again before they run out, with room for one whole display
static bool wrap_generations(void) {
    if (last_generation <= UINT16_MAX - KIND_COUNT) {
        return false;
    }

    last_generation = 0;
    return true;
}

static void kick_sender(bool is_needed) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
    if (is_needed) {
        zmk_led_link_central_ble_kick();
    }
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
}

void zmk_led_link_central_set_display(const struct zmk_led_display *display, size_t led_count) {
    __ASSERT(led_count <= ZMK_LED_LINK_MAX_LEDS, "Too many LEDs for the parts of a picture");
    __ASSERT(display->effect, "The display of the peripheral needs the values of the RGB state");

    const bool is_picture = display->show == ZMK_LED_SHOW_PICTURE;
    const struct zmk_led_effect *effect = display->effect;
    uint8_t new_state[ZMK_LED_LINK_STATE_SIZE] = {
        display->show == ZMK_LED_SHOW_DARK
            ? ZMK_LED_LINK_MODE_DARK
            : (is_picture ? ZMK_LED_LINK_MODE_PICTURE : ZMK_LED_LINK_MODE_EFFECT),
        is_picture && display->forced ? ZMK_LED_LINK_FLAG_FORCED : 0,
        effect->effect,
        effect->color.h & 0xFF,
        effect->color.h >> 8,
        effect->color.s,
        effect->color.b,
        effect->speed,
    };

    k_spinlock_key_t key = k_spin_lock(&lock);

    // A dark peripheral needs no new values, so nothing is sent while the LEDs stay dark
    const bool stays_dark =
        has_display && state[0] == ZMK_LED_LINK_MODE_DARK && new_state[0] == ZMK_LED_LINK_MODE_DARK;
    // The generations are compared apart from the values
    const bool is_new_state = !has_display || (!stays_dark && memcmp(state, new_state, 8) != 0);
    bool is_new_palette = false;
    bool is_new_picture = false;

    if (is_picture) {
        is_new_palette = memcmp(palette, display->palette, sizeof(palette)) != 0;
        is_new_picture =
            picture_len != led_count || memcmp(picture, display->picture, led_count) != 0;
        memcpy(palette, display->palette, sizeof(palette));
        memcpy(picture, display->picture, led_count);
        picture_len = led_count;
    }

    if (!stays_dark) {
        memcpy(state, new_state, 8);
    }

    has_display = true;

    const bool is_changed = is_new_state || is_new_palette || is_new_picture;
    bool marks_all = false;

    // A change starts a stopped store again, unless it is a cable whose other end never answered
    if (is_stopped && is_changed && (link != ZMK_LED_LINK_TRANSPORT_WIRED || has_peer_report)) {
        is_stopped = false;
        failures = 0;
        marks_all = true;
    }

    if (is_stopped && is_changed) {
        is_stale = true;
    }

    if (can_send(link) && is_changed) {
        if (wrap_generations() || marks_all) {
            mark_all();
        } else {
            if (!is_picture) {
                drop_picture_parts();
            } else {
                if (is_new_palette || content_of(ZMK_LED_LINK_KIND_PALETTE)->needs_all) {
                    mark(ZMK_LED_LINK_KIND_PALETTE);
                }

                if (is_new_picture || content_of(ZMK_LED_LINK_KIND_PICTURE)->needs_all) {
                    mark(ZMK_LED_LINK_KIND_PICTURE);
                }
            }

            mark_state();
            silent_polls = 0;
        }

        // Count the sends of this display from its first one, when the other end is known to
        // answer. Else the count goes on, so the sends end also while the display keeps changing.
        if (has_peer_report) {
            attempts = 1;
        }
    }

    const bool is_ble_waiting = can_send(ZMK_LED_LINK_TRANSPORT_BLE) && is_dirty();

    k_spin_unlock(&lock, key);

    kick_sender(is_ble_waiting);
}

void zmk_led_link_central_set_lit(bool is_lit) {
    static bool was_lit;

    // Only the key thread calls this
    if (was_lit == is_lit) {
        return;
    }

    was_lit = is_lit;
    LOG_DBG("LED link: %s", is_lit ? "fast" : "slow");

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
    zmk_led_link_central_ble_set_fast(is_lit);
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
}

void zmk_led_link_central_session_start(enum zmk_led_link_transport transport) {
    k_spinlock_key_t key = k_spin_lock(&lock);

    session++;
    link = transport;
    is_stopped = false;
    failures = 0;
    attempts = 1;
    has_peer_report = false;
    unanswered_parts = 0;
    is_stale = false;
    shown_generation = 0;

    for (int i = 0; i < KIND_COUNT; i++) {
        contents[i].dirty = 0;
        contents[i].is_complete = false;
        contents[i].needs_all = true;
    }

    wrap_generations();
    mark_all();

    const bool is_ble_waiting = can_send(ZMK_LED_LINK_TRANSPORT_BLE) && is_dirty();

    k_spin_unlock(&lock, key);

    LOG_DBG("LED link: session over %s",
            transport == ZMK_LED_LINK_TRANSPORT_WIRED ? "the cable" : "Bluetooth");
    kick_sender(is_ble_waiting);
}

void zmk_led_link_central_session_end(enum zmk_led_link_transport transport) {
    k_spinlock_key_t key = k_spin_lock(&lock);

    if (link == transport) {
        session++;
        link = ZMK_LED_LINK_TRANSPORT_NONE;

        for (int i = 0; i < KIND_COUNT; i++) {
            contents[i].dirty = 0;
        }
    }

    k_spin_unlock(&lock, key);
}

// Copy the first part to send, the state last, since it names the others
static bool take_part_locked(struct zmk_led_link_part *part, struct zmk_led_link_ticket *ticket) {
    static const enum zmk_led_link_kind order[] = {
        ZMK_LED_LINK_KIND_PALETTE, ZMK_LED_LINK_KIND_PICTURE, ZMK_LED_LINK_KIND_STATE};

    for (int i = 0; i < ARRAY_SIZE(order); i++) {
        const enum zmk_led_link_kind kind = order[i];
        const struct content *content = content_of(kind);

        if (content->dirty == 0) {
            continue;
        }

        const uint8_t index = __builtin_ctz(content->dirty);
        const size_t offset = index * ZMK_LED_LINK_DATA_SIZE;
        const uint8_t *data;
        size_t len;

        switch (kind) {
        case ZMK_LED_LINK_KIND_PALETTE:
            data = &palette[offset];
            len = ZMK_LED_LINK_DATA_SIZE;
            break;
        case ZMK_LED_LINK_KIND_PICTURE:
            data = &picture[offset];
            len = MIN(picture_len - offset, ZMK_LED_LINK_DATA_SIZE);
            break;
        default:
            data = state;
            len = sizeof(state);
            break;
        }

        part->data[0] = kind;
        part->data[1] = index;
        sys_put_le16(content->generation, &part->data[2]);
        memcpy(&part->data[ZMK_LED_LINK_HEAD_SIZE], data, len);
        part->len = ZMK_LED_LINK_HEAD_SIZE + len;

        *ticket = (struct zmk_led_link_ticket){
            .session = session, .generation = content->generation, .kind = kind, .part = index};

        return true;
    }

    return false;
}

bool zmk_led_link_central_take_part(enum zmk_led_link_transport transport,
                                    struct zmk_led_link_part *part,
                                    struct zmk_led_link_ticket *ticket) {
    k_spinlock_key_t key = k_spin_lock(&lock);
    const bool is_taken = can_send(transport) && take_part_locked(part, ticket);
    k_spin_unlock(&lock, key);

    return is_taken;
}

void zmk_led_link_central_part_sent(const struct zmk_led_link_ticket *ticket) {
    bool has_stopped = false;

    k_spinlock_key_t key = k_spin_lock(&lock);

    struct content *content = content_of(ticket->kind);

    // A part that was dropped or replaced since it was taken stays as it is
    if (ticket->session == session && ticket->generation == content->generation &&
        (content->dirty & BIT(ticket->part))) {
        content->dirty &= ~BIT(ticket->part);
        content->is_complete = content->dirty == 0;
        failures = 0;
        silent_polls = 0;

        // A peripheral with older firmware puts every part into the queue of its behaviors, so it
        // gets no more than three whole displays, also while the display keeps changing
        if (link == ZMK_LED_LINK_TRANSPORT_WIRED && !has_peer_report &&
            ++unanswered_parts >= MAX_ATTEMPTS * DISPLAY_PARTS) {
            is_stopped = true;
            has_stopped = true;
            // The stop can fall in the middle of a display, which the peripheral then has half of
            is_stale = is_stale || is_dirty();
        }
    }

    k_spin_unlock(&lock, key);

    if (has_stopped) {
        LOG_DBG("LED link: stopped without an answer");
    }
}

bool zmk_led_link_central_part_failed(const struct zmk_led_link_ticket *ticket) {
    bool tries_again = false;
    bool has_stopped = false;

    k_spinlock_key_t key = k_spin_lock(&lock);

    if (ticket->session == session && !is_stopped) {
        failures++;
        is_stopped = failures >= MAX_FAILURES;
        has_stopped = is_stopped;
        tries_again = !is_stopped;
    }

    k_spin_unlock(&lock, key);

    if (has_stopped) {
        LOG_WRN("LED link: stopped after %d failed writes", MAX_FAILURES);
    }

    return tries_again;
}

bool zmk_led_link_central_wired_cycle(struct zmk_led_link_part *part,
                                      struct zmk_led_link_ticket *ticket) {
    bool is_taken = false;
    bool has_stopped = false;

    k_spinlock_key_t key = k_spin_lock(&lock);

    if (can_send(ZMK_LED_LINK_TRANSPORT_WIRED) && has_display) {
        const bool is_shown = shown_generation == content_of(ZMK_LED_LINK_KIND_STATE)->generation;

        // Count the polls only while everything is sent and the answer is due
        if (!is_dirty() && !is_shown && ++silent_polls >= ANSWER_POLLS) {
            silent_polls = 0;

            if (attempts >= MAX_ATTEMPTS) {
                is_stopped = true;
                has_stopped = true;
            } else {
                attempts++;
                wrap_generations();
                mark_all();
            }
        }

        is_taken = !is_stopped && take_part_locked(part, ticket);
    }

    k_spin_unlock(&lock, key);

    if (has_stopped) {
        LOG_DBG("LED link: stopped without an answer");
    }

    return is_taken;
}

void zmk_led_link_central_status(uint16_t generation) {
    k_spinlock_key_t key = k_spin_lock(&lock);

    if (link == ZMK_LED_LINK_TRANSPORT_WIRED) {
        has_peer_report = true;

        if (generation == 0 || is_stale) {
            // The peripheral has nothing, as after its restart or a break in the polls, or it has
            // the display from before this store stopped
            is_stopped = false;
            attempts = 1;
            wrap_generations();
            mark_all();
        } else if (generation == content_of(ZMK_LED_LINK_KIND_STATE)->generation) {
            shown_generation = generation;
            is_stopped = false;
            attempts = 1;
            silent_polls = 0;
        }
    }

    k_spin_unlock(&lock, key);

    LOG_DBG("LED link: status %d", generation);
}

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

void zmk_led_link_central_test_set_generation(uint16_t generation) {
    k_spinlock_key_t key = k_spin_lock(&lock);
    last_generation = generation;
    k_spin_unlock(&lock, key);
}

#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
