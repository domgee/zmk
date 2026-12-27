/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <dt-bindings/zmk/rgb.h>

#include <zmk/event_manager.h>
#include <zmk/events/split_transport_changed.h>
#include <zmk/led_link.h>
#include <zmk/rgb_underglow.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/*
 * The work items of the receiver. Nothing here runs by itself. A part, a poll of the other half or
 * a lost link starts each of them, and the check of the polls repeats only while the LEDs are lit
 * over the cable.
 */

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)

#include <zmk/battery.h>
#include <zmk/events/split_peripheral_status_changed.h>
#include <zmk/split/peripheral.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
#include "bluetooth/peripheral.h"
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)

static bool is_wired_selected(void) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED)
    return zmk_split_wired_is_selected();
#else
    return false;
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED)
}

static bool is_in_use(const struct zmk_split_transport_peripheral *transport) {
    return transport == zmk_split_peripheral_get_active_transport();
}

// Tell the other half over the cable which state is shown, with the battery level, which the cable
// carries only when it changes
static int send_status(uint16_t generation) {
    struct zmk_split_transport_peripheral_event ev = {
        .type = ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_LED_STATUS,
        .data = {
            .led_status = {.generation = generation, .battery = ZMK_LED_LINK_BATTERY_UNKNOWN}}};

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    if (zmk_battery_has_sample()) {
        ev.data.led_status.battery = zmk_battery_state_of_charge();
    }
#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)

    return zmk_split_peripheral_report_event(&ev);
}

int zmk_led_link_peripheral_show(const struct zmk_led_display *display) {
    return zmk_rgb_underglow_set_display(display);
}

static void warn_low_battery(void) { zmk_rgb_underglow_request_low_battery_warning(); }

#else

#include "../studio/test_led_link.h"

// The model of the peripheral half in the tests sits on the cable
static bool is_wired_selected(void) { return true; }

static bool is_in_use(const struct zmk_split_transport_peripheral *transport) { return true; }

static int send_status(uint16_t generation) { return zmk_test_led_link_send_status(generation); }

int zmk_led_link_peripheral_show(const struct zmk_led_display *display) {
    return zmk_test_led_link_show(display);
}

static void warn_low_battery(void) { zmk_test_led_link_warn(); }

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)

static void status_work_cb(struct k_work *work) {
    uint16_t generation;

    if (!zmk_led_link_rx_take_status(&generation)) {
        return;
    }

    // The next poll tries again when the events of the keys left no room
    if (send_status(generation) < 0) {
        zmk_led_link_rx_return_status(generation);
    }
}

// On the system work queue, since the transport of the cable sends from a thread
static K_WORK_DEFINE(status_work, status_work_cb);

static void poll_check_work_cb(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(poll_check_work, poll_check_work_cb);

static void poll_check_work_cb(struct k_work *work) {
    const int32_t next = zmk_led_link_rx_check_polls(k_uptime_get());

    if (next > 0) {
        k_work_schedule(&poll_check_work, K_MSEC(next));
    }
}

static void run_actions(uint32_t actions) {
    if (actions & ZMK_LED_LINK_RX_SEND_STATUS) {
        k_work_submit(&status_work);
    }

    if (actions & ZMK_LED_LINK_RX_WATCH_POLLS) {
        // Keeps the time of a check that waits already
        k_work_schedule(&poll_check_work, K_MSEC(ZMK_LED_LINK_POLL_LOSS_MILLIS));
    }

    if (actions & ZMK_LED_LINK_RX_WARN) {
        warn_low_battery();
    }
}

void zmk_led_link_peripheral_receive(const struct zmk_split_transport_peripheral *transport,
                                     const uint8_t *data, size_t len) {
    // A part that was on its way when the transport changed is of a link that is gone
    if (!is_in_use(transport)) {
        return;
    }

    run_actions(zmk_led_link_rx_receive(data, len, is_wired_selected(), k_uptime_get()));
}

void zmk_led_link_peripheral_poll_seen(void) {
    run_actions(zmk_led_link_rx_poll_seen(k_uptime_get()));
}

void zmk_led_link_peripheral_link_lost(void) { zmk_led_link_rx_link_lost(); }

bool zmk_led_link_peripheral_filter_rgb_command(uint32_t command) {
    const uint32_t actions = zmk_led_link_rx_rgb_command(command == RGB_ON_CMD, k_uptime_get());

    run_actions(actions);

    return !(actions & ZMK_LED_LINK_RX_RUN_COMMAND);
}

// The other half is reached in another way from now on, and sends the display again there
static int led_link_transport_listener(const zmk_event_t *eh) {
    zmk_led_link_rx_link_lost();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(led_link_transport, led_link_transport_listener);
ZMK_SUBSCRIPTION(led_link_transport, zmk_split_transport_changed);

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)

// Raised on the Bluetooth thread. A disconnect that comes after the change to the cable is not
// the loss of the link in use.
static int led_link_status_listener(const zmk_event_t *eh) {
    const struct zmk_split_peripheral_status_changed *ev =
        as_zmk_split_peripheral_status_changed(eh);

    if (ev && !ev->connected && is_in_use(zmk_split_transport_peripheral_bt())) {
        zmk_led_link_rx_link_lost();
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(led_link_status, led_link_status_listener);
ZMK_SUBSCRIPTION(led_link_status, zmk_split_peripheral_status_changed);

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)

// Stay dark until the other half sends a state or, with older firmware, an RGB command. Nothing is
// drawn before the settings are loaded, so this comes in time.
static int led_link_peripheral_init(void) {
    zmk_led_link_rx_link_lost();
    return 0;
}

// Run before a transport is chosen, since a cable that is in can bring the first parts at once
BUILD_ASSERT(CONFIG_KERNEL_INIT_PRIORITY_DEFAULT > 0,
             "The transport of the split is chosen before the receiver of the LED display starts");

SYS_INIT(led_link_peripheral_init, APPLICATION, 0);

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)
