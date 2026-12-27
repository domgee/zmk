/*
 * Copyright (c) 2025 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>

#include <zmk/stdlib.h>
#include <zmk/split/transport/central.h>
#include <zmk/split/central.h>
#include <zmk/hid_indicators_types.h>
#include <zmk/pointing/input_split.h>

#include <zephyr/logging/log.h>

#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/sensor_event.h>
#include <zmk/events/split_transport_changed.h>

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
#include <zmk/led_display.h>
#include <zmk/led_link.h>
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

const struct zmk_split_transport_central *active_transport;

static bool is_available_source(const struct zmk_split_transport_central *transport,
                                uint8_t source) {
    if (!transport->api->get_available_source_ids) {
        return false;
    }

    uint8_t source_ids[ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT];
    int count = transport->api->get_available_source_ids(source_ids);

    for (int i = 0; i < count; i++) {
        if (source_ids[i] == source) {
            return true;
        }
    }

    return false;
}

// One bit for each key position of a peripheral whose press was passed on and whose release was
// not yet. Only the key thread uses it. The transports keep no such state, so a key is released
// once, whichever transport its events come over and whichever one is in use by then.
static uint8_t held_positions[ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT][(UINT8_MAX + 1) / 8];

static int raise_position(uint8_t source, uint8_t position, bool pressed) {
    return raise_zmk_position_state_changed((struct zmk_position_state_changed){
        .source = source, .position = position, .state = pressed, .timestamp = k_uptime_get()});
}

// Pass a key event on, unless it is a release of a key that is not held or a press of a peripheral
// that is gone
static int handle_position(const struct zmk_split_transport_central *transport, uint8_t source,
                           uint8_t position, bool pressed) {
    if (source >= ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT) {
        return -EINVAL;
    }

    const bool was_held = held_positions[source][position / 8] & BIT(position % 8);

    // The release was passed on already, when the peripheral or its transport went away
    if (!pressed && !was_held) {
        return 0;
    }

    // A press that waited in a queue while its peripheral went away would never be released
    if (pressed && !is_available_source(transport, source)) {
        return 0;
    }

    WRITE_BIT(held_positions[source][position / 8], position % 8, pressed);

    return raise_position(source, position, pressed);
}

static void release_held_positions(uint8_t source) {
    for (int position = 0; position <= UINT8_MAX; position++) {
        if (!(held_positions[source][position / 8] & BIT(position % 8))) {
            continue;
        }

        // Clear it first, since the release can run a behavior that ends up here again
        WRITE_BIT(held_positions[source][position / 8], position % 8, 0);
        raise_position(source, position, false);
    }
}

void zmk_split_transport_central_release_positions(
    const struct zmk_split_transport_central *transport, uint8_t source) {
    if (transport == active_transport && source < ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT) {
        release_held_positions(source);
    }
}

// A bit for each peripheral that its transport lost since the key thread last looked. The transport
// sets it on its own thread, since the peripheral can be back before the key thread runs.
static atomic_t lost_sources;

BUILD_ASSERT(ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT <= ATOMIC_BITS,
             "The lost peripherals need a bit for each peripheral");

void zmk_split_transport_central_peripheral_lost(
    const struct zmk_split_transport_central *transport, uint8_t source) {
    if (transport == active_transport && source < ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT) {
        atomic_set_bit(&lost_sources, source);
    }
}

// Release the keys of the peripherals that the transport in use has lost
static void release_lost_peripherals(bool all) {
    for (int source = 0; source < ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT; source++) {
        // Look at the bit in every case, so it is cleared
        const bool was_lost = atomic_test_and_clear_bit(&lost_sources, source);

        if (all || was_lost || !is_available_source(active_transport, source)) {
            release_held_positions(source);
        }
    }
}

#if IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)

static uint8_t peripheral_battery_levels[ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT] = {0};

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)

// A bit for each peripheral whose level was reported since it connected. The level alone does not
// tell, since 0 is a level too and also what a lost connection leaves behind.
static atomic_t known_battery_levels;

BUILD_ASSERT(ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT <= ATOMIC_BITS,
             "The known battery levels need a bit for each peripheral");

// A report of a connected peripheral is a real level. The 0 that a lost Bluetooth connection queues
// is handled after its peripheral is gone, so it does not count.
static void note_battery_report(const struct zmk_split_transport_central *transport,
                                uint8_t source) {
    atomic_set_bit_to(&known_battery_levels, source, is_available_source(transport, source));
    zmk_led_display_request();
}

static void forget_battery_levels(void) {
    if (atomic_clear(&known_battery_levels) != 0) {
        zmk_led_display_request();
    }
}

void zmk_split_central_forget_peripheral_battery_level(uint8_t source) {
    if (source < ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT &&
        atomic_test_and_clear_bit(&known_battery_levels, source)) {
        zmk_led_display_request();
    }
}

int zmk_split_central_get_known_peripheral_battery_level(uint8_t source, uint8_t *level) {
    if (source >= ARRAY_SIZE(peripheral_battery_levels) ||
        !atomic_test_bit(&known_battery_levels, source)) {
        return -ENODATA;
    }

    *level = peripheral_battery_levels[source];
    return 0;
}

#else

static inline void note_battery_report(const struct zmk_split_transport_central *transport,
                                       uint8_t source) {}

static inline void forget_battery_levels(void) {}

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)

static int handle_battery_level(const struct zmk_split_transport_central *transport, uint8_t source,
                                uint8_t level) {
    if (source >= ARRAY_SIZE(peripheral_battery_levels)) {
        return -EINVAL;
    }

    peripheral_battery_levels[source] = level;
    note_battery_report(transport, source);

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    struct zmk_peripheral_battery_state_changed battery_ev = {
        .source = source,
        .state_of_charge = level,
    };
    return raise_zmk_peripheral_battery_state_changed(battery_ev);
#else
    // The event only exists with a battery of this half
    return 0;
#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
}

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)

int zmk_split_transport_central_peripheral_event_handler(
    const struct zmk_split_transport_central *transport, uint8_t source,
    struct zmk_split_transport_peripheral_event ev) {
    if (transport != active_transport) {
        // Ignoring events from non-active transport
        LOG_WRN("Ignoring peripheral event from non-active transport");
        return -EINVAL;
    }

    // Release the keys of a peripheral that was lost before anything else of it is handled. Its
    // transport passes on no event from before the loss after this.
    if (source < ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT &&
        atomic_test_and_clear_bit(&lost_sources, source)) {
        release_held_positions(source);
    }
    switch (ev.type) {
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_KEY_POSITION_EVENT:
        return handle_position(transport, source, ev.data.key_position_event.position,
                               ev.data.key_position_event.pressed);
#if IS_ENABLED(CONFIG_ZMK_INPUT_SPLIT)
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_INPUT_EVENT: {
        return zmk_input_split_report_peripheral_event(
            ev.data.input_event.reg, ev.data.input_event.type, ev.data.input_event.code,
            ev.data.input_event.value, ev.data.input_event.sync);
    }
#endif // IS_ENABLED(CONFIG_ZMK_POINTING)
#if IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_BATTERY_EVENT:
        return handle_battery_level(transport, source, ev.data.battery_event.level);
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)
#if IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_LED_STATUS:
        // The link serves the first peripheral
        if (source != 0) {
            return -EINVAL;
        }

        zmk_led_link_central_status(ev.data.led_status.generation);

        // The cable carries the level only when it changes, so the status has it for a peripheral
        // that came over from another transport. One that has no level yet has restarted, so the
        // level from before no longer counts.
        if (ev.data.led_status.battery > 100) {
            zmk_split_central_forget_peripheral_battery_level(source);
            return 0;
        }

        return handle_battery_level(transport, source, ev.data.led_status.battery);
#endif // IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_SENSOR_EVENT: {
        struct zmk_sensor_event sensor_ev = {.sensor_index = ev.data.sensor_event.sensor_index,
                                             .channel_data_size = 1,
                                             .timestamp = k_uptime_get()};

        sensor_ev.channel_data[0] = ev.data.sensor_event.channel_data;

        return raise_zmk_sensor_event(sensor_ev);
    }
    default:
        LOG_WRN("GOT AN UNKNOWN EVENT TYPE %d", ev.type);
        return -ENOTSUP;
    }
}

int zmk_split_central_invoke_behavior(uint8_t source, struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event, bool state) {
    if (!active_transport || !active_transport->api || !active_transport->api->send_command) {
        return -ENODEV;
    }

    struct zmk_split_transport_central_command command =
        (struct zmk_split_transport_central_command){
            .type = ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_INVOKE_BEHAVIOR,
            .data =
                {
                    .invoke_behavior =
                        {
                            .param1 = binding->param1,
                            .param2 = binding->param2,
                            .position = event.position,
                            .event_source = event.source,
                            .state = state ? 1 : 0,
                        },
                },
        };

    const size_t payload_dev_size = sizeof(command.data.invoke_behavior.behavior_dev);
    if (strlcpy(command.data.invoke_behavior.behavior_dev, binding->behavior_dev,
                payload_dev_size) >= payload_dev_size) {
        LOG_ERR("Truncated behavior label %s to %s before invoking peripheral behavior",
                binding->behavior_dev, command.data.invoke_behavior.behavior_dev);
    }

    return active_transport->api->send_command(source, command);
};

bool zmk_split_central_peripheral_connected(uint8_t source) {
    // Read it once, since the key thread can switch the transport
    const struct zmk_split_transport_central *transport = active_transport;
    if (!transport || !transport->api || !transport->api->get_available_source_ids) {
        return false;
    }

    if (transport->api->get_status && transport->api->get_status().connections ==
                                          ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_DISCONNECTED) {
        return false;
    }

    if (transport->api->can_invoke_behavior && !transport->api->can_invoke_behavior(source)) {
        return false;
    }

    uint8_t source_ids[ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT];
    int count = transport->api->get_available_source_ids(source_ids);

    for (int i = 0; i < count; i++) {
        if (source_ids[i] == source) {
            return true;
        }
    }

    return false;
}

void zmk_split_central_peripheral_restarting(uint8_t source) {
    if (active_transport && active_transport->api && active_transport->api->peripheral_restarting) {
        active_transport->api->peripheral_restarting(source);
    }
}

#if IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_HID_INDICATORS)

int zmk_split_central_update_hid_indicator(zmk_hid_indicators_t indicators) {
    if (!active_transport || !active_transport->api ||
        !active_transport->api->get_available_source_ids || !active_transport->api->send_command) {
        return -ENODEV;
    }

    uint8_t source_ids[ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT];

    int ret = active_transport->api->get_available_source_ids(source_ids);

    if (ret < 0) {
        return ret;
    }

    struct zmk_split_transport_central_command command =
        (struct zmk_split_transport_central_command){
            .type = ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_SET_HID_INDICATORS,
            .data =
                {
                    .set_hid_indicators =
                        {
                            .indicators = indicators,
                        },
                },
        };

    for (size_t i = 0; i < ret; i++) {
        ret = active_transport->api->send_command(source_ids[i], command);
        if (ret < 0) {
            return ret;
        }
    }

    return 0;
}

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_HID_INDICATORS)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)

int zmk_split_central_get_peripheral_battery_level(uint8_t source, uint8_t *level) {
    if (!active_transport || !active_transport->api) {
        return -ENODEV;
    }
    if (active_transport->api->get_status &&
        active_transport->api->get_status().connections !=
            ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_ALL_CONNECTED) {
        return -ENOTCONN;
    }
    if (source >= ARRAY_SIZE(peripheral_battery_levels)) {
        return -EINVAL;
    }

    *level = peripheral_battery_levels[source];
    return 0;
}

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_CENTRAL_BATTERY_LEVELS)

const struct zmk_split_transport_central *zmk_split_central_get_active_transport(void) {
    return active_transport;
}

static void raise_transport_changed(void) {
    raise_zmk_split_transport_changed((struct zmk_split_transport_changed){
#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED)
        .wired = zmk_split_wired_is_selected(),
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED)
    });
}

static int select_first_available_transport(void) {
    // Transports are sorted by priority, so find the first
    // One that's available, and enable it. Any transport that
    // Doesn't support `get_status` is assumed to be always
    // available and fully connected.
    STRUCT_SECTION_FOREACH(zmk_split_transport_central, t) {
        if (!t->api->get_status || t->api->get_status().available) {

            if (active_transport == t) {
                LOG_DBG("First available is already selected, moving on");
                return 0;
            }

            if (active_transport && active_transport->api->set_enabled) {
                int err = active_transport->api->set_enabled(false);
                if (err < 0) {
                    LOG_WRN("Error disabling previously selected split transport (%d)", err);
                }
            }

            // Release what is held before the transport goes out of use, since its later events
            // are ignored. A release that comes over the next transport finds nothing held.
            if (active_transport) {
                release_lost_peripherals(true);
            }

            active_transport = t;
            // The levels came over the old transport
            forget_battery_levels();

            int err = 0;
            if (active_transport->api->set_enabled) {
                err = active_transport->api->set_enabled(true);
            }

            raise_transport_changed();

            return err;
        }
    }

    return -ENODEV;
}

static int transport_status_changed_cb(const struct zmk_split_transport_central *central,
                                       struct zmk_split_transport_status status) {
    if (central == active_transport) {
        LOG_DBG("Central at %p changed status: enabled %d, available %d, connections %d", central,
                status.enabled, status.available, status.connections);

        // This runs on the key thread, behind the events that the peripheral sent before it went
        release_lost_peripherals(status.connections ==
                                 ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_DISCONNECTED);

        if (status.connections == ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_DISCONNECTED) {
            // No peripheral is left, also when this transport stays in use
            forget_battery_levels();

            return select_first_available_transport();
        }
    } else {
        // Just to be sure, in case a higher priority transport becomes available
        select_first_available_transport();
    }

    return 0;
}

static int central_init(void) {
    STRUCT_SECTION_FOREACH(zmk_split_transport_central, t) {
        if (!t->api->set_status_callback) {
            continue;
        }

        t->api->set_status_callback(transport_status_changed_cb);
    }

    return select_first_available_transport();
}

SYS_INIT(central_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
