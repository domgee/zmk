/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zmk/rgb_underglow.h>
#include <zmk/split/transport/types.h>

/*
 * The half that runs the keymap sends the other half what its LEDs show. The display travels in
 * parts that fit a Bluetooth write and a command over the cable.
 *
 * Byte 0     Kind
 * Byte 1     Number of the part
 * Byte 2-3   Generation of this kind, little-endian, 1 to 65535
 * Byte 4...  At most 16 bytes of data
 *
 * The state is one part.
 * Byte 4      Mode
 * Byte 5      Flags
 * Byte 6      Effect
 * Byte 7-8    Hue, little-endian
 * Byte 9      Saturation
 * Byte 10     Brightness
 * Byte 11     Speed
 * Byte 12-13  Generation of the palette that a picture needs, little-endian
 * Byte 14-15  Generation of the picture, little-endian
 *
 * The palette is 16 colors as red, green and blue, in 3 parts of 16 bytes.
 *
 * The picture is one byte per LED of the peripheral, in the order of its strip, with part n from
 * byte 16n on. A value is a palette index. 0xFF is a dark LED, and so is any other value.
 *
 * A state with a picture is shown once the palette and the picture of the generations it names are
 * complete. Until then the LEDs stay as they are. Any other state is shown at once.
 */

#define ZMK_LED_LINK_HEAD_SIZE 4
#define ZMK_LED_LINK_DATA_SIZE 16
#define ZMK_LED_LINK_PART_SIZE (ZMK_LED_LINK_HEAD_SIZE + ZMK_LED_LINK_DATA_SIZE)

BUILD_ASSERT(ZMK_LED_LINK_PART_SIZE == ZMK_SPLIT_TRANSPORT_LED_PART_SIZE,
             "A part of the display needs to fit the command of the split");

/** Kinds 4 and up are kept for effects, and a half that does not know a kind drops its parts */
enum zmk_led_link_kind {
    ZMK_LED_LINK_KIND_STATE = 1,
    ZMK_LED_LINK_KIND_PALETTE = 2,
    ZMK_LED_LINK_KIND_PICTURE = 3,
};

/** Modes 3 and up are kept for effects, and a half that does not know a mode goes dark */
enum zmk_led_link_mode {
    ZMK_LED_LINK_MODE_DARK = 0,
    /** The built-in effect of the state */
    ZMK_LED_LINK_MODE_EFFECT = 1,
    ZMK_LED_LINK_MODE_PICTURE = 2,
};

/** Show the picture also with a low battery */
#define ZMK_LED_LINK_FLAG_FORCED BIT(0)

/** Bytes of data in a state */
#define ZMK_LED_LINK_STATE_SIZE 12
#define ZMK_LED_LINK_PALETTE_SIZE (3 * ZMK_LED_PALETTE_COLORS)
#define ZMK_LED_LINK_PALETTE_PARTS (ZMK_LED_LINK_PALETTE_SIZE / ZMK_LED_LINK_DATA_SIZE)
/** The most LEDs of a half, which is 4 parts of a picture */
#define ZMK_LED_LINK_MAX_LEDS 64

/** Battery level in an LED status of a half that has no sample yet */
#define ZMK_LED_LINK_BATTERY_UNKNOWN 0xFF

struct zmk_led_link_part {
    uint8_t len;
    uint8_t data[ZMK_LED_LINK_PART_SIZE];
};

#if IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)

/*
 * The store of the half that runs the keymap. It keeps the newest display of the peripheral and
 * which of its parts the peripheral still needs. A spinlock protects all of it, so every function
 * can be called from any context.
 */

/** What carries the parts. One peripheral is served, over one of them at a time. */
enum zmk_led_link_transport {
    ZMK_LED_LINK_TRANSPORT_NONE,
    ZMK_LED_LINK_TRANSPORT_BLE,
    ZMK_LED_LINK_TRANSPORT_WIRED,
};

/** Names a part that a sender took, so the store knows what was sent when the content changed */
struct zmk_led_link_ticket {
    uint32_t session;
    uint16_t generation;
    uint8_t kind;
    uint8_t part;
};

/**
 * @brief Take the display that the peripheral shows from now on. Nothing is sent for a dark display
 *        that follows a dark one.
 *
 * @param display A picture and a palette when it shows a picture, and always the effect.
 * @param led_count Number of LEDs in the picture.
 */
void zmk_led_link_central_set_display(const struct zmk_led_display *display, size_t led_count);

/**
 * @brief Tell whether the peripheral shows light from a picture now, which decides how fast the
 *        Bluetooth link to it answers.
 */
void zmk_led_link_central_set_lit(bool is_lit);

/**
 * @brief Start to send over a transport, to a peripheral that has nothing of the display. Ends the
 *        session before, also the one of another transport.
 */
void zmk_led_link_central_session_start(enum zmk_led_link_transport transport);

/**
 * @brief Stop sending over a transport. Does nothing when the session belongs to another one.
 */
void zmk_led_link_central_session_end(enum zmk_led_link_transport transport);

/**
 * @brief Copy the next part to send. It stays marked until zmk_led_link_central_part_sent.
 *
 * @retval false if nothing is to send over this transport.
 */
bool zmk_led_link_central_take_part(enum zmk_led_link_transport transport,
                                    struct zmk_led_link_part *part,
                                    struct zmk_led_link_ticket *ticket);

/**
 * @brief Note that a part is on its way. It only counts when the store still has that generation
 *        and that session.
 */
void zmk_led_link_central_part_sent(const struct zmk_led_link_ticket *ticket);

/**
 * @brief Note that a part could not be sent over Bluetooth.
 *
 * @retval true if the sender should try again a moment later. After three failures in a row the
 *         store stops until the next change or session.
 */
bool zmk_led_link_central_part_failed(const struct zmk_led_link_ticket *ticket);

/**
 * @brief Run once per poll of the cable, before the poll. Counts the polls without an answer of
 *        the peripheral and takes the next part to send with this poll.
 *
 * @retval false if nothing is to send.
 */
bool zmk_led_link_central_wired_cycle(struct zmk_led_link_part *part,
                                      struct zmk_led_link_ticket *ticket);

/**
 * @brief Take the LED status of the peripheral, which comes over the cable only.
 *
 * @param generation The state that the peripheral shows, or 0 when it has nothing.
 */
void zmk_led_link_central_status(uint16_t generation);

/**
 * @brief Send what waits over Bluetooth. The Bluetooth transport of the split has it.
 */
void zmk_led_link_central_ble_kick(void);

/**
 * @brief Ask for a Bluetooth link that the peripheral answers fast, or for the usual one.
 */
void zmk_led_link_central_ble_set_fast(bool is_fast);

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

/** Let the next generation be the one after this */
void zmk_led_link_central_test_set_generation(uint16_t generation);

#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

#endif // IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)

#if IS_ENABLED(CONFIG_ZMK_LED_LINK_PERIPHERAL)

/*
 * The receiver of the peripheral half. Its state has one spinlock, and the display is handed to the
 * LEDs under it, so a part and a lost link never overtake each other. Every function can be called
 * from any context. The time is the uptime in milliseconds.
 */

/** What the caller does after a call, as bits */
enum zmk_led_link_rx_action {
    /** An LED status waits to be sent */
    ZMK_LED_LINK_RX_SEND_STATUS = BIT(0),
    /** The LEDs are lit over the cable, so check that the polls go on */
    ZMK_LED_LINK_RX_WATCH_POLLS = BIT(1),
    /** The RGB key of the other half turned the LEDs on, so warn when the battery is too low */
    ZMK_LED_LINK_RX_WARN = BIT(2),
    /** Run the RGB command as without the link */
    ZMK_LED_LINK_RX_RUN_COMMAND = BIT(3),
};

/** Time without a poll after which the next poll starts a new session */
#define ZMK_LED_LINK_POLL_GAP_MILLIS 100
/** Time without a poll after which lit LEDs go dark */
#define ZMK_LED_LINK_POLL_LOSS_MILLIS 500

/**
 * @brief Take a part of the display, and show the display when it is complete.
 *
 * @param is_wired The part came over the cable, where the other half expects an LED status.
 */
uint32_t zmk_led_link_rx_receive(const uint8_t *data, size_t len, bool is_wired, int64_t now);

/**
 * @brief Note a poll over the cable. The first one and one after a gap start a session, in which
 *        the other half is told that this half has nothing of the display.
 */
uint32_t zmk_led_link_rx_poll_seen(int64_t now);

/**
 * @brief Take the LED status that waits to be sent.
 *
 * @retval false if none waits.
 */
bool zmk_led_link_rx_take_status(uint16_t *generation);

/**
 * @brief Put back an LED status that could not be sent, unless a newer one waits by now.
 */
void zmk_led_link_rx_return_status(uint16_t generation);

/**
 * @brief Go dark when the polls stopped while the LEDs are lit over the cable.
 *
 * @return Milliseconds until the next check, or 0 when none is needed.
 */
int32_t zmk_led_link_rx_check_polls(int64_t now);

/**
 * @brief Go dark and forget everything of the other half, which also gives the RGB commands back
 *        their effect.
 */
void zmk_led_link_rx_link_lost(void);

/**
 * @brief Decide what an RGB command of the other half does. It is ignored once that half has sent
 *        a state in this session, since the state has all values.
 *
 * @param is_on The command turns the LEDs on.
 */
uint32_t zmk_led_link_rx_rgb_command(bool is_on, int64_t now);

/*
 * The part of the peripheral half that has the work items and talks to the split and the LEDs.
 */

struct zmk_split_transport_peripheral;

/**
 * @brief Take a part of the display that came over a transport. A part of a transport that is not
 *        in use is dropped.
 */
void zmk_led_link_peripheral_receive(const struct zmk_split_transport_peripheral *transport,
                                     const uint8_t *data, size_t len);

/**
 * @brief Note a poll over the cable.
 */
void zmk_led_link_peripheral_poll_seen(void);

/**
 * @brief Go dark after the link to the other half is lost.
 */
void zmk_led_link_peripheral_link_lost(void);

/**
 * @brief Take an RGB command of the other half.
 *
 * @param command The first parameter of the RGB behavior.
 *
 * @retval true if the command is done and must not change the RGB state of this half.
 */
bool zmk_led_link_peripheral_filter_rgb_command(uint32_t command);

/**
 * @brief Hand a display to the LEDs of this half. Called by the receiver under its lock.
 *
 * @retval -EINVAL if the LEDs cannot show it. Nothing changed then.
 */
int zmk_led_link_peripheral_show(const struct zmk_led_display *display);

#endif // IS_ENABLED(CONFIG_ZMK_LED_LINK_PERIPHERAL)
