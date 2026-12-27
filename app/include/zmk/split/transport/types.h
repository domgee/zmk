/*
 * Copyright (c) 2025 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zmk/hid_indicators_types.h>
#include <zmk/sensors.h>
#include <zephyr/sys/util.h>

enum zmk_split_transport_connections_status {
    ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_DISCONNECTED = 0,
    ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_SOME_CONNECTED,
    ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_ALL_CONNECTED,
};

struct zmk_split_transport_status {
    bool available;
    bool enabled;
    enum zmk_split_transport_connections_status connections;
};

typedef struct zmk_split_transport_status (*zmk_split_transport_get_status_t)(void);
typedef int (*zmk_split_transport_set_enabled_t)(bool enabled);

enum zmk_split_transport_peripheral_event_type {
    ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_KEY_POSITION_EVENT,
    ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_SENSOR_EVENT,
    ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_INPUT_EVENT,
    ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_BATTERY_EVENT,

    // Set the values below by hand, since they are apart from those of upstream.
    // The display that the peripheral shows, see zmk/led_link.h. Only sent over the cable.
    ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_LED_STATUS = 0x40,
    // Sent first after the cable was out, so the central releases what the peripheral held.
    ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_SESSION_START = 0x41,
};

// Bytes of a part of the display for the LEDs of the peripheral, see zmk/led_link.h
#define ZMK_SPLIT_TRANSPORT_LED_PART_SIZE 20

struct zmk_split_transport_peripheral_event {
    enum zmk_split_transport_peripheral_event_type type;

    union {
        struct {
            uint8_t position;
            uint8_t pressed;
        } key_position_event;

        struct {
            struct zmk_sensor_channel_data channel_data;

            uint8_t sensor_index;
        } sensor_event;

        struct {
            uint8_t reg;
            uint8_t sync;
            uint8_t type;
            uint16_t code;
            int32_t value;
        } input_event;

        struct {
            uint8_t level;
        } battery_event;

        struct {
            // Generation of the state that is shown, 0 when the peripheral has none
            uint16_t generation;
            // 0 to 100, or 0xFF before the first sample
            uint8_t battery;
        } led_status;
    } data;
} __packed;

// An older half takes a message only when it is no longer than the ones it knows
BUILD_ASSERT(sizeof(((struct zmk_split_transport_peripheral_event *)0)->data.led_status) <=
                 sizeof(((struct zmk_split_transport_peripheral_event *)0)->data.input_event),
             "The LED status makes the events of the peripheral longer");

enum zmk_split_transport_central_command_type {
    ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_POLL_EVENTS,
    ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_INVOKE_BEHAVIOR,
    ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_SET_PHYSICAL_LAYOUT,
    ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_SET_HID_INDICATORS,

    // Set the values below by hand, since they are apart from those of upstream.
    ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_LED_PART = 0x40,
} __packed;

struct zmk_split_transport_central_command {
    enum zmk_split_transport_central_command_type type;

    union {
        struct {
            char behavior_dev[16];
            uint32_t param1, param2;
            uint32_t position;
            uint8_t event_source;
            uint8_t state;
        } invoke_behavior;

        struct {
            uint8_t layout_idx;
        } set_physical_layout;

        struct {
            zmk_hid_indicators_t indicators;
        } set_hid_indicators;

        struct {
            uint8_t len;
            uint8_t data[ZMK_SPLIT_TRANSPORT_LED_PART_SIZE];
        } led_part;
    } data;
} __packed;

BUILD_ASSERT(sizeof(((struct zmk_split_transport_central_command *)0)->data.led_part) <=
                 sizeof(((struct zmk_split_transport_central_command *)0)->data.invoke_behavior),
             "The LED part makes the commands of the central longer");
