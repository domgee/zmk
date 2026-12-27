/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_studio_rpc_test

#include <stdlib.h>

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/sys/util.h>

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_wired_split)
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/sys/crc.h>
#endif // DT_HAS_COMPAT_STATUS_OKAY(zmk_wired_split)

#include <cmdline.h>
#include <soc.h>

#include <zmk/studio/rpc.h>
#include <zmk/studio/tx_op.h>

#include "msg_framing.h"
#include "test_commands.h"
#include "test_uart.h"

#if IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP) || IS_ENABLED(CONFIG_ZMK_TEST_BATTERY)
#include "../test_leds.h"
#endif // IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP) || IS_ENABLED(CONFIG_ZMK_TEST_BATTERY)

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_wired_split)
#include "../split/wired/wired.h"
#endif // DT_HAS_COMPAT_STATUS_OKAY(zmk_wired_split)

#if IS_ENABLED(CONFIG_ZMK_TEST_SPLIT_FALLBACK_TRANSPORT)
#include <zmk/split/transport/central.h>
#endif // IS_ENABLED(CONFIG_ZMK_TEST_SPLIT_FALLBACK_TRANSPORT)

#if IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)
#include <zephyr/sys/byteorder.h>
#include <zmk/led_link.h>
#endif // IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)

#if IS_ENABLED(CONFIG_ZMK_TEST_LED_LINK_PERIPHERAL)
#include "test_led_link.h"
#endif // IS_ENABLED(CONFIG_ZMK_TEST_LED_LINK_PERIPHERAL)

LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1,
             "The Studio test transport needs one zmk,studio-rpc-test node");

// Named after the tokens of the devicetree strings
enum tx_mode {
    TX_MODE_sync,
    TX_MODE_chunk,
    TX_MODE_fail,
    TX_MODE_reject,
    TX_MODE_async_usb,
    TX_MODE_async_ble,
};

struct test_item {
    struct k_work_delayable work;
    uint32_t at_ms;
    uint32_t boot;
    enum test_command command;
    enum tx_mode tx_mode;
    uint32_t args[TEST_COMMAND_MAX_ARGS];
    const uint8_t *frame;
    size_t frame_len;
    size_t received;
};

#define TX_MODE(node_id) _CONCAT(TX_MODE_, DT_STRING_TOKEN(node_id, tx_mode))

static enum tx_mode tx_mode = TX_MODE(DT_DRV_INST(0));
static uint32_t tx_args[2] = DT_INST_PROP(0, tx_args);
static uint32_t tx_calls;

ZMK_RPC_TX_OP_DEFINE(tx_op);

// Whether a client of the Bluetooth transport has its notifications on
static bool is_ble_subscribed = true;

bool zmk_rpc_ble_is_subscribed(void) { return is_ble_subscribed; }

static uint32_t boot;

uint32_t zmk_studio_test_get_boot(void) { return boot; }

// Bytes of the current message that left the keyboard
static uint8_t wire[DT_INST_PROP(0, wire_bytes)];
static size_t wire_len;

static int take_bytes(struct ring_buf *buf, uint32_t max) {
    uint32_t len = max == 0 ? sizeof(wire) : max;
    if (wire_len == sizeof(wire)) {
        LOG_ERR("The message is longer than wire-bytes");
        return -ENOBUFS;
    }

    wire_len += ring_buf_get(buf, &wire[wire_len], MIN(len, sizeof(wire) - wire_len));

    return 0;
}

// The console cuts lines at 255 characters
#define LOG_LINE_BYTES 64

static void log_wire(const char *transport, const char *result) {
    char hex[2 * LOG_LINE_BYTES + 1];
    size_t logged = MIN(wire_len, LOG_LINE_BYTES);

    bin2hex(wire, logged, hex, sizeof(hex));
    LOG_INF("studio_test: boot %d %s %s %s", boot, transport, result,
            wire_len > 0 ? hex : "nothing");

    while (logged < wire_len) {
        size_t len = MIN(wire_len - logged, LOG_LINE_BYTES);
        bin2hex(&wire[logged], len, hex, sizeof(hex));
        LOG_INF("studio_test: boot %d %s more %s", boot, transport, hex);
        logged += len;
    }

    wire_len = 0;
}

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TEST_UART)

void zmk_studio_test_uart_sent(const uint8_t *buf, size_t len) {
    static bool escaped;

    for (size_t i = 0; i < len; i++) {
        __ASSERT(wire_len < sizeof(wire), "The message is longer than wire-bytes");
        wire[wire_len++] = buf[i];

        if (escaped) {
            escaped = false;
        } else if (buf[i] == FRAMING_ESC) {
            escaped = true;
        } else if (buf[i] == FRAMING_EOF) {
            log_wire("uart", "reply");
        }
    }
}

#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TEST_UART)

// Replace the stub of the host, so a test shows the restart and its type. sys_reboot expects no
// return.
void sys_arch_reboot(int type) {
    LOG_INF("studio_test: boot %d restart type 0x%x", boot, type);
    exit(0);
}

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_wired_split)

#define SPLIT_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zmk_wired_split)

static const struct device *split_uart = DEVICE_DT_GET(DT_PHANDLE(SPLIT_NODE, device));

static void set_split_cable(bool is_in) {
    const struct gpio_dt_spec detect = GPIO_DT_SPEC_GET(SPLIT_NODE, detect_gpios);

    LOG_INF("studio_test: boot %d split cable %s", boot, is_in ? "in" : "out");
    gpio_emul_input_set(detect.port, detect.pin, is_in);
}

// Send an event as the peripheral does, with only the bytes its kind has
static void send_split_payload(const struct event_payload *payload, size_t data_size) {
    uint8_t message[sizeof(struct event_envelope) + sizeof(struct msg_postfix)];
    struct event_envelope envelope = {
        .prefix = {.magic_prefix = ZMK_SPLIT_WIRED_ENVELOPE_MAGIC_PREFIX,
                   .payload_size =
                       sizeof(payload->source) + sizeof(payload->event.type) + data_size},
        .payload = *payload};
    size_t size = sizeof(envelope.prefix) + envelope.prefix.payload_size;
    struct msg_postfix postfix = {.crc = crc32_ieee((uint8_t *)&envelope, size)};

    memcpy(message, &envelope, size);
    memcpy(&message[size], &postfix, sizeof(postfix));
    uart_emul_put_rx_data(split_uart, message, size + sizeof(postfix));
}

static void send_split_key(uint8_t position, bool pressed) {
    struct event_payload payload = {
        .event = {.type = ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_KEY_POSITION_EVENT,
                  .data.key_position_event = {.position = position, .pressed = pressed}}};

    send_split_payload(&payload, sizeof(payload.event.data.key_position_event));
}

static void send_split_battery(uint8_t level) {
    struct event_payload payload = {
        .event = {.type = ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_BATTERY_EVENT,
                  .data.battery_event = {.level = level}}};

    LOG_INF("studio_test: boot %d split battery %d", boot, level);
    send_split_payload(&payload, sizeof(payload.event.data.battery_event));
}

static void send_split_header(uint8_t payload_size) {
    struct msg_prefix prefix = {.magic_prefix = ZMK_SPLIT_WIRED_ENVELOPE_MAGIC_PREFIX,
                                .payload_size = payload_size};

    LOG_INF("studio_test: boot %d split header %d", boot, payload_size);
    uart_emul_put_rx_data(split_uart, (uint8_t *)&prefix, sizeof(prefix));
}

static void send_split_event(uint8_t type) {
    struct {
        struct msg_prefix prefix;
        uint8_t source;
        enum zmk_split_transport_peripheral_event_type type;
        struct msg_postfix postfix;
    } __packed message = {.prefix = {.magic_prefix = ZMK_SPLIT_WIRED_ENVELOPE_MAGIC_PREFIX,
                                     .payload_size = sizeof(message.source) + sizeof(message.type)},
                          .type = type};

    LOG_INF("studio_test: boot %d split event 0x%02x", boot, type);
    message.postfix.crc =
        crc32_ieee((uint8_t *)&message, sizeof(message) - sizeof(message.postfix));
    uart_emul_put_rx_data(split_uart, (uint8_t *)&message, sizeof(message));
}

static bool is_intact(const uint8_t *data, size_t len) {
    const struct msg_prefix *prefix = (const struct msg_prefix *)data;
    if (len < MSG_EXTRA_SIZE || prefix->payload_size > sizeof(struct command_payload) ||
        len < MSG_EXTRA_SIZE + prefix->payload_size) {
        return false;
    }

    size_t size = sizeof(*prefix) + prefix->payload_size;
    const struct msg_postfix *postfix = (const struct msg_postfix *)&data[size];

    return crc32_ieee(data, size) == postfix->crc;
}

static void log_split(void) {
    static uint8_t sent[DT_PROP(DT_PHANDLE(SPLIT_NODE, device), tx_fifo_size)];
    size_t len = uart_emul_get_tx_data(split_uart, sent, sizeof(sent));
    bool has_polls = false;

    for (size_t pos = 0; pos < len;) {
        struct command_envelope envelope = {0};
        memcpy(&envelope, &sent[pos], MIN(len - pos, sizeof(envelope)));

        if (memcmp(envelope.prefix.magic_prefix, ZMK_SPLIT_WIRED_ENVELOPE_MAGIC_PREFIX,
                   sizeof(envelope.prefix.magic_prefix)) != 0) {
            LOG_INF("studio_test: boot %d split sent an unknown byte 0x%02x", boot, sent[pos]);
            pos++;
            continue;
        }

        if (!is_intact(&sent[pos], len - pos)) {
            LOG_INF("studio_test: boot %d split sent a damaged command", boot);
            pos += sizeof(envelope.prefix);
            continue;
        }

        const struct zmk_split_transport_central_command *cmd = &envelope.payload.cmd;
        if (cmd->type == ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_POLL_EVENTS) {
            has_polls = true;
        } else if (cmd->type == ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_INVOKE_BEHAVIOR) {
            LOG_INF("studio_test: boot %d split sent behavior %.16s %d", boot,
                    cmd->data.invoke_behavior.behavior_dev, cmd->data.invoke_behavior.state);
        } else if (cmd->type == ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_LED_PART) {
            LOG_INF("studio_test: boot %d split sent LED part %d %d of %d bytes", boot,
                    cmd->data.led_part.data[0], cmd->data.led_part.data[1], cmd->data.led_part.len);
        } else {
            LOG_INF("studio_test: boot %d split sent command %d", boot, cmd->type);
        }

        pos += MSG_EXTRA_SIZE + envelope.prefix.payload_size;
    }

    LOG_INF("studio_test: boot %d split sent %s polls", boot, has_polls ? "some" : "no");
}

#if IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)

static void send_split_led_status(uint16_t generation, uint8_t battery) {
    struct event_payload payload = {
        .event = {.type = ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_LED_STATUS,
                  .data.led_status = {.generation = generation, .battery = battery}}};

    send_split_payload(&payload, sizeof(payload.event.data.led_status));
}

// Act as the Bluetooth sender of the LED display, which the tests do not have
static void run_led_link_ble(uint32_t op) {
    static struct zmk_led_link_part part;
    static struct zmk_led_link_ticket ticket;

    switch (op) {
    case 0:
        LOG_INF("studio_test: boot %d ble LED session ends", boot);
        zmk_led_link_central_session_end(ZMK_LED_LINK_TRANSPORT_BLE);
        break;
    case 1:
        LOG_INF("studio_test: boot %d ble LED session starts", boot);
        zmk_led_link_central_session_start(ZMK_LED_LINK_TRANSPORT_BLE);
        break;
    case 2:
        if (zmk_led_link_central_take_part(ZMK_LED_LINK_TRANSPORT_BLE, &part, &ticket)) {
            LOG_INF("studio_test: boot %d ble takes LED part %d %d generation %d of %d bytes", boot,
                    ticket.kind, ticket.part, ticket.generation, part.len);
        } else {
            LOG_INF("studio_test: boot %d ble has no LED part to take", boot);
        }
        break;
    case 3:
        LOG_INF("studio_test: boot %d ble sent LED part %d %d generation %d", boot, ticket.kind,
                ticket.part, ticket.generation);
        zmk_led_link_central_part_sent(&ticket);
        break;
    default:
        LOG_INF("studio_test: boot %d ble failed to send LED part %d %d, %s", boot, ticket.kind,
                ticket.part,
                zmk_led_link_central_part_failed(&ticket) ? "tries again" : "gives up");
        break;
    }
}

#endif // IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)

#if IS_ENABLED(CONFIG_ZMK_TEST_LED_LINK_PERIPHERAL)

/*
 * A model of the other half with this firmware. It takes each message off the emulated cable as
 * soon as it is sent, runs the receiver of the LED display with it and answers a poll as the
 * receiver asks. Its LEDs and its send buffer are the log and two values that a test sets.
 */

static struct {
    bool is_on;
    // Nothing that is sent reaches it, as when it hangs or the wires to it are cut
    bool is_deaf;
    uint8_t battery;
    bool has_room;
    bool is_waiting_for_room;
    uint32_t parts_to_lose;
    uint32_t statuses_to_lose;
    // Polls since the last behavior or LED part, which shows what went out with the same poll
    uint32_t polls;
    // Commands in its queue, which its work queue empties after everything that came in one go
    uint32_t queued;
    uint8_t message[sizeof(struct command_envelope) + sizeof(struct msg_postfix)];
    size_t message_len;
} right = {.battery = ZMK_LED_LINK_BATTERY_UNKNOWN, .has_room = true};

int zmk_test_led_link_send_status(uint16_t generation) {
    if (!right.is_on) {
        return 0;
    }

    if (!right.has_room) {
        // Asked again at every poll, so log it once
        if (!right.is_waiting_for_room) {
            LOG_INF("studio_test: boot %d right has no room for LED status %d", boot, generation);
        }

        right.is_waiting_for_room = true;
        return -ENOSPC;
    }

    right.is_waiting_for_room = false;

    if (right.statuses_to_lose > 0) {
        right.statuses_to_lose--;
        LOG_INF("studio_test: boot %d right LED status %d is lost", boot, generation);
        return 0;
    }

    LOG_INF("studio_test: boot %d right sends LED status %d", boot, generation);
    send_split_led_status(generation, right.battery);

    return 0;
}

int zmk_test_led_link_show(const struct zmk_led_display *display) {
    // As the LEDs refuse an effect they do not have
    if (display->effect && display->effect->effect >= ZMK_LED_EFFECT_LAYERS) {
        LOG_INF("studio_test: boot %d right refuses effect %d", boot, display->effect->effect);
        return -EINVAL;
    }

    // A change of the transport at the start reaches the model before a test turns it on
    if (right.is_on) {
        zmk_test_leds_log_shown(display);
    }

    return 0;
}

void zmk_test_led_link_warn(void) {
    LOG_INF("studio_test: boot %d right warns of a low battery", boot);
}

static void run_right_queue_cb(struct k_work *work) { right.queued = 0; }

// Runs behind the work item that sends, as the work queue of the other half runs behind its UART
static K_WORK_DEFINE(run_right_queue_work, run_right_queue_cb);

static void log_led_part(const char *what, const uint8_t *data, const char *after) {
    static const char *const kinds[] = {"?", "state", "palette", "picture"};
    const uint8_t kind = data[0] < ARRAY_SIZE(kinds) ? data[0] : 0;

    LOG_INF("studio_test: boot %d right %s %s %d generation %d%s", boot, what, kinds[kind], data[1],
            sys_get_le16(&data[2]), after);
}

static void take_right_message(const struct command_envelope *envelope) {
    const struct zmk_split_transport_central_command *cmd = &envelope->payload.cmd;
    char after[48];

    switch (cmd->type) {
    case ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_POLL_EVENTS:
        right.polls++;
        zmk_led_link_peripheral_poll_seen();
        break;
    case ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_INVOKE_BEHAVIOR:
        right.polls = 0;

        if (right.queued == ZMK_SPLIT_WIRED_CMD_QUEUE_ITEMS) {
            LOG_INF("studio_test: boot %d right drops behavior %.16s %d", boot,
                    cmd->data.invoke_behavior.behavior_dev, cmd->data.invoke_behavior.state);
            break;
        }

        right.queued++;
        k_work_submit(&run_right_queue_work);
        LOG_INF("studio_test: boot %d right gets behavior %.16s %d", boot,
                cmd->data.invoke_behavior.behavior_dev, cmd->data.invoke_behavior.state);
        break;
    case ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_LED_PART:
        // A part that goes out with the same poll as a behavior or another part has no poll here
        snprintf(after, sizeof(after), ", %d polls after the message before", right.polls);
        right.polls = 0;

        if (right.parts_to_lose > 0) {
            right.parts_to_lose--;
            log_led_part("loses", cmd->data.led_part.data, after);
            break;
        }

        log_led_part("gets", cmd->data.led_part.data, after);
        zmk_led_link_peripheral_receive(NULL, cmd->data.led_part.data, cmd->data.led_part.len);
        break;
    default:
        LOG_INF("studio_test: boot %d right gets command %d", boot, cmd->type);
        break;
    }
}

// Called for every byte that this half sends
static void split_tx_ready_cb(const struct device *dev, size_t size, void *user_data) {
    static const uint8_t magic[] = ZMK_SPLIT_WIRED_ENVELOPE_MAGIC_PREFIX;
    uint8_t byte;

    while (right.is_on && uart_emul_get_tx_data(dev, &byte, 1) == 1) {
        if (right.is_deaf) {
            continue;
        }

        // Search for the start of a message
        if (right.message_len < sizeof(magic) - 1 && byte != magic[right.message_len]) {
            LOG_INF("studio_test: boot %d right gets an unknown byte 0x%02x", boot, byte);
            right.message_len = 0;
            continue;
        }

        right.message[right.message_len++] = byte;
        if (right.message_len < sizeof(struct msg_prefix)) {
            continue;
        }

        const struct msg_prefix *prefix = (const struct msg_prefix *)right.message;
        if (prefix->payload_size > sizeof(struct command_payload)) {
            LOG_INF("studio_test: boot %d right gets a message that is too long", boot);
            right.message_len = 0;
            continue;
        }

        if (right.message_len < MSG_EXTRA_SIZE + prefix->payload_size) {
            continue;
        }

        if (is_intact(right.message, right.message_len)) {
            struct command_envelope envelope = {0};
            memcpy(&envelope, right.message, sizeof(*prefix) + prefix->payload_size);
            take_right_message(&envelope);
        } else {
            LOG_INF("studio_test: boot %d right gets a damaged message", boot);
        }

        right.message_len = 0;
    }
}

static void set_split_right(uint32_t mode, uint8_t battery) {
    static const char *const modes[] = {"off", "on", "deaf"};

    LOG_INF("studio_test: boot %d right is %s", boot, modes[MIN(mode, 2)]);

    right.is_on = mode != 0;
    right.is_deaf = mode == 2;
    right.battery = battery;
    right.message_len = 0;
    right.polls = 0;

    // Drop what was sent while nobody listened
    uart_emul_flush_tx_data(split_uart);
    uart_emul_callback_tx_data_ready_set(split_uart, split_tx_ready_cb, NULL);
}

static void receive_led_part(const uint32_t *args) {
    uint8_t data[ZMK_LED_LINK_PART_SIZE] = {args[0], args[1]};
    const size_t len = MIN(args[4], ZMK_LED_LINK_DATA_SIZE);

    sys_put_le16(args[2], &data[2]);
    for (size_t i = 0; i < len; i++) {
        data[ZMK_LED_LINK_HEAD_SIZE + i] = args[3] + i;
    }

    log_led_part("gets", data, "");
    zmk_led_link_peripheral_receive(NULL, data, ZMK_LED_LINK_HEAD_SIZE + len);
}

static void receive_led_state(const uint32_t *args) {
    // Mode 9 stands for a picture with an effect that the LEDs refuse
    const bool is_refused = args[1] == 9;
    uint8_t data[ZMK_LED_LINK_HEAD_SIZE + ZMK_LED_LINK_STATE_SIZE] = {
        ZMK_LED_LINK_KIND_STATE,
        0,
        args[0] & 0xFF,
        args[0] >> 8,
        is_refused ? ZMK_LED_LINK_MODE_PICTURE : args[1],
        args[2],
        is_refused ? 7 : 1,
        120,
        0,
        100,
        50,
        3,
        args[3] & 0xFF,
        args[3] >> 8,
        args[4] & 0xFF,
        args[4] >> 8,
    };

    log_led_part("gets", data, "");
    zmk_led_link_peripheral_receive(NULL, data, sizeof(data));
}

#endif // IS_ENABLED(CONFIG_ZMK_TEST_LED_LINK_PERIPHERAL)

#endif // DT_HAS_COMPAT_STATUS_OKAY(zmk_wired_split)

#if IS_ENABLED(CONFIG_ZMK_TEST_SPLIT_FALLBACK_TRANSPORT)

// Stand in for Bluetooth, the transport that is left when the cable is out
static bool is_fallback_peripheral_connected;
static zmk_split_transport_central_status_changed_cb_t fallback_status_cb;

static int fallback_send_command(uint8_t source, struct zmk_split_transport_central_command cmd) {
    return 0;
}

static int fallback_get_source_ids(uint8_t *sources) {
    sources[0] = 0;

    return is_fallback_peripheral_connected ? 1 : 0;
}

static int fallback_set_status_callback(zmk_split_transport_central_status_changed_cb_t cb) {
    fallback_status_cb = cb;

    return 0;
}

static struct zmk_split_transport_status fallback_get_status(void) {
    return (struct zmk_split_transport_status){
        .available = true,
        .enabled = true,
        .connections = is_fallback_peripheral_connected
                           ? ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_ALL_CONNECTED
                           : ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_DISCONNECTED,
    };
}

static const struct zmk_split_transport_central_api fallback_api = {
    .send_command = fallback_send_command,
    .get_available_source_ids = fallback_get_source_ids,
    .set_status_callback = fallback_set_status_callback,
    .get_status = fallback_get_status,
};

ZMK_SPLIT_TRANSPORT_CENTRAL_REGISTER(test_transport, &fallback_api, 99);

static void set_fallback_peripheral(bool connected) {
    LOG_INF("studio_test: boot %d fallback peripheral %s", boot, connected ? "connected" : "gone");
    is_fallback_peripheral_connected = connected;
    fallback_status_cb(&test_transport, fallback_get_status());
}

// Lose the peripheral and have it back before the status work runs, or before any status at all
static void bounce_fallback_peripheral(bool reports_status) {
    LOG_INF("studio_test: boot %d fallback peripheral lost and back", boot);
    zmk_split_transport_central_peripheral_lost(&test_transport, 0);

    if (reports_status) {
        fallback_status_cb(&test_transport, fallback_get_status());
    }
}

static void send_fallback_key(uint8_t position, bool pressed) {
    struct zmk_split_transport_peripheral_event ev = {
        .type = ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_KEY_POSITION_EVENT,
        .data = {.key_position_event = {.position = position, .pressed = pressed}}};

    zmk_split_transport_central_peripheral_event_handler(&test_transport, 0, ev);
}

#endif // IS_ENABLED(CONFIG_ZMK_TEST_SPLIT_FALLBACK_TRANSPORT)

static void complete_tx_cb(struct k_work *work) {
    LOG_INF("studio_test: boot %d tx complete", boot);

    if (tx_mode == TX_MODE_async_usb) {
        zmk_rpc_tx_op_complete(&tx_op, take_bytes(zmk_rpc_get_tx_buf(), tx_args[1]));
    } else {
        zmk_rpc_tx_op_complete(&tx_op, 0);
        zmk_rpc_tx_op_release(&tx_op);
    }
}

static K_WORK_DELAYABLE_DEFINE(complete_tx_work, complete_tx_cb);

static int send_async(struct ring_buf *buf) {
    int err = zmk_rpc_tx_op_start(&tx_op);
    if (err < 0) {
        return err;
    }

    // The mode can change while this waits
    bool release_after_wait = tx_mode == TX_MODE_async_usb;
    if (!release_after_wait) {
        err = take_bytes(buf, tx_args[1]);
        if (err < 0) {
            zmk_rpc_tx_op_release(&tx_op);
            return err;
        }
    }

    if (tx_args[0] > 0) {
        k_work_schedule(&complete_tx_work, K_MSEC(tx_args[0]));
    }

    err = zmk_rpc_tx_op_wait(&tx_op, K_MSEC(CONFIG_ZMK_STUDIO_TRANSPORT_TX_TIMEOUT_MS));

    if (release_after_wait) {
        k_work_cancel_delayable(&complete_tx_work);
        zmk_rpc_tx_op_release(&tx_op);
    }

    return err;
}

static int send_step(struct ring_buf *buf) {
    switch (tx_mode) {
    case TX_MODE_sync:
        return take_bytes(buf, 0);
    case TX_MODE_chunk:
        return take_bytes(buf, tx_args[0]);
    case TX_MODE_fail:
        if (tx_calls == tx_args[0]) {
            return -EIO;
        }
        return take_bytes(buf, 0);
    case TX_MODE_reject: {
        int err = zmk_rpc_tx_op_start(&tx_op);
        if (err < 0) {
            return err;
        }
        zmk_rpc_tx_op_release(&tx_op);
        return -EIO;
    }
    case TX_MODE_async_usb:
    case TX_MODE_async_ble:
        return send_async(buf);
    }

    return -EINVAL;
}

static int test_tx_notify(struct ring_buf *buf, size_t added, bool msg_done, void *user_data) {
    int err = 0;

    tx_calls++;
    while (err == 0 && (msg_done ? !ring_buf_is_empty(buf) : ring_buf_space_get(buf) == 0)) {
        err = send_step(buf);
    }

    if (err < 0) {
        char result[24];
        snprintf(result, sizeof(result), "cut (%d)", err);
        log_wire(user_data, result);
    } else if (msg_done) {
        log_wire(user_data, "reply");
    }

    return err;
}

static void *start_message(char *transport) {
    // The message before ended without a last call
    if (wire_len > 0) {
        log_wire(transport, "unfinished");
    }

    tx_calls = 0;

    return transport;
}

static void *ble_user_data(void) { return start_message("ble"); }

#if !IS_ENABLED(CONFIG_ZMK_STUDIO_TEST_UART)

static void *usb_user_data(void) { return start_message("usb"); }

ZMK_RPC_TRANSPORT(test_usb, ZMK_TRANSPORT_USB, NULL, NULL, usb_user_data, test_tx_notify, NULL);

#endif // !IS_ENABLED(CONFIG_ZMK_STUDIO_TEST_UART)

ZMK_RPC_TRANSPORT(test_ble, ZMK_TRANSPORT_BLE, NULL, NULL, ble_user_data, test_tx_notify, NULL);

static void receive_frame(struct test_item *item) {
#if IS_ENABLED(CONFIG_ZMK_STUDIO_TEST_UART)
    zmk_studio_test_uart_receive(item->frame, item->frame_len);
    return;
#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TEST_UART)

    item->received += ring_buf_put(zmk_rpc_get_rx_buf(), &item->frame[item->received],
                                   item->frame_len - item->received);
    zmk_rpc_rx_notify();

    if (item->received < item->frame_len) {
        // Give the RPC thread time to make room
        k_work_schedule(&item->work, K_MSEC(1));
    }
}

static void test_item_cb(struct k_work *work) {
    struct test_item *item = CONTAINER_OF(k_work_delayable_from_work(work), struct test_item, work);

    switch (item->command) {
    case COMMAND_receive_frame:
        receive_frame(item);
        break;
    case COMMAND_set_tx_mode:
        tx_mode = item->tx_mode;
        memcpy(tx_args, item->args, sizeof(tx_args));
        break;
    case COMMAND_complete_tx:
        k_work_reschedule(&complete_tx_work, K_NO_WAIT);
        break;
    case COMMAND_force_transport:
        LOG_INF("studio_test: boot %d force transport %d", boot, item->args[0]);
        zmk_rpc_test_force_transport(item->args[0]);
        break;
    case COMMAND_set_ble_subscribed:
        LOG_INF("studio_test: boot %d ble %s", boot,
                item->args[0] != 0 ? "subscribed" : "unsubscribed");
        is_ble_subscribed = item->args[0] != 0;
        break;
    case COMMAND_connect_client:
        zmk_rpc_client_connected(item->args[0]);
        break;
    case COMMAND_notify_unsaved:
        LOG_INF("studio_test: boot %d notify unsaved %d", boot, item->args[0]);
        raise_zmk_studio_rpc_notification((struct zmk_studio_rpc_notification){
            .notification =
                ZMK_RPC_NOTIFICATION(keymap, unsaved_changes_status_changed, item->args[0] != 0)});
        break;
    case COMMAND_fail_encode:
        zmk_rpc_test_fail_encode(item->args[0]);
        break;
#if IS_ENABLED(CONFIG_ZMK_STUDIO_TEST_UART)
    case COMMAND_set_uart:
        zmk_studio_test_uart_set_speed(item->args[0], item->args[1]);
        break;
    case COMMAND_set_uart_host:
        zmk_studio_test_uart_set_host(item->args[0], item->args[1] != 0);
        // Log what the old host got, so the bytes of the next host stand alone
        if (item->args[0] == TEST_UART_HOST_UNPLUGGED && wire_len > 0) {
            log_wire("uart", "unplugged");
        }
        break;
    case COMMAND_log_uart:
        LOG_INF("studio_test: boot %d uart tx interrupt %s", boot,
                zmk_studio_test_uart_is_tx_enabled() ? "on" : "off");
        break;
#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TEST_UART)
#if DT_HAS_COMPAT_STATUS_OKAY(zmk_wired_split)
    case COMMAND_set_split_cable:
        set_split_cable(item->args[0] != 0);
        break;
    case COMMAND_send_split_key:
        send_split_key(item->args[0], item->args[1] != 0);
        break;
    case COMMAND_send_split_battery:
        send_split_battery(item->args[0]);
        break;
    case COMMAND_send_split_header:
        send_split_header(item->args[0]);
        break;
    case COMMAND_send_split_event:
        send_split_event(item->args[0]);
        break;
    case COMMAND_bounce_split_cable:
        // The status work runs after this item, on the same queue
        set_split_cable(false);
        set_split_cable(true);
        k_busy_wait(item->args[0] * USEC_PER_MSEC);
        break;
    case COMMAND_log_split:
        log_split();
        break;
#endif // DT_HAS_COMPAT_STATUS_OKAY(zmk_wired_split)
#if IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL) && DT_HAS_COMPAT_STATUS_OKAY(zmk_wired_split)
    case COMMAND_send_split_led_status:
        LOG_INF("studio_test: boot %d split LED status %d, battery %d", boot, item->args[0],
                item->args[1]);
        send_split_led_status(item->args[0], item->args[1]);
        break;
    case COMMAND_set_led_generation:
        zmk_led_link_central_test_set_generation(item->args[0]);
        break;
    case COMMAND_led_link_ble:
        run_led_link_ble(item->args[0]);
        break;
#endif // IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL) && DT_HAS_COMPAT_STATUS_OKAY(zmk_wired_split)
#if IS_ENABLED(CONFIG_ZMK_TEST_LED_LINK_PERIPHERAL)
    case COMMAND_set_split_right:
        set_split_right(item->args[0], item->args[1]);
        break;
    case COMMAND_lose_split_led:
        right.parts_to_lose = item->args[0];
        right.statuses_to_lose = item->args[1];
        break;
    case COMMAND_set_split_right_room:
        LOG_INF("studio_test: boot %d right has %s", boot, item->args[0] != 0 ? "room" : "no room");
        right.has_room = item->args[0] != 0;
        break;
    case COMMAND_restart_split_right:
        LOG_INF("studio_test: boot %d right restarts", boot);
        zmk_led_link_peripheral_link_lost();
        break;
    case COMMAND_receive_led_part:
        receive_led_part(item->args);
        break;
    case COMMAND_receive_led_state:
        receive_led_state(item->args);
        break;
    case COMMAND_send_right_rgb:
        LOG_INF("studio_test: boot %d right %s RGB command %d", boot,
                zmk_led_link_peripheral_filter_rgb_command(item->args[0]) ? "ignores" : "runs",
                item->args[0]);
        break;
#endif // IS_ENABLED(CONFIG_ZMK_TEST_LED_LINK_PERIPHERAL)
#if IS_ENABLED(CONFIG_ZMK_TEST_SPLIT_FALLBACK_TRANSPORT)
    case COMMAND_set_fallback_peripheral:
        set_fallback_peripheral(item->args[0] != 0);
        break;
    case COMMAND_bounce_fallback_peripheral:
        bounce_fallback_peripheral(item->args[0] != 0);
        break;
    case COMMAND_send_fallback_key:
        send_fallback_key(item->args[0], item->args[1] != 0);
        break;
#endif // IS_ENABLED(CONFIG_ZMK_TEST_SPLIT_FALLBACK_TRANSPORT)
#if IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)
    case COMMAND_log_leds:
        zmk_test_leds_log();
        break;
    case COMMAND_put_underglow_state:
        zmk_test_leds_put_state(item->args);
        break;
    case COMMAND_fail_led_bus:
        zmk_test_leds_fail_bus(item->args[0]);
        break;
    case COMMAND_block_sleep:
        zmk_test_leds_block_sleep(item->args[0] != 0);
        break;
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS)
    case COMMAND_set_led_display:
        zmk_test_leds_set_display(item->args);
        break;
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS)
#endif // IS_ENABLED(CONFIG_ZMK_TEST_LED_STRIP)
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
    case COMMAND_delay_led_preview:
        zmk_studio_test_delay_led_preview(item->args[0]);
        break;
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
#if IS_ENABLED(CONFIG_ZMK_TEST_BATTERY)
    case COMMAND_set_battery:
        zmk_test_battery_set_level(item->args[0]);
        break;
#endif // IS_ENABLED(CONFIG_ZMK_TEST_BATTERY)
    case COMMAND_exit:
        LOG_INF("studio_test: boot %d exit", boot);
        exit(0);
    default:
#if IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)
        if (item->command > COMMAND_exit) {
            zmk_settings_store_test_run(item->command, item->args);
            break;
        }
#endif // IS_ENABLED(CONFIG_ZMK_SETTINGS_STORE)

        LOG_ERR(
            "The command needs the test UART, a wired split, the test LEDs or the settings store");
        exit(1);
    }
}

#define HAS_FRAME(node_id) DT_NODE_HAS_PROP(node_id, frame)

#define TEST_FRAME(node_id)                                                                        \
    COND_CODE_1(HAS_FRAME(node_id),                                                                \
                (static const uint8_t _CONCAT(frame_, node_id)[] = DT_PROP(node_id, frame);), ())

DT_INST_FOREACH_CHILD(0, TEST_FRAME)

#define CHECK_ARGS(node_id)                                                                        \
    BUILD_ASSERT(DT_PROP_LEN(node_id, args) <= TEST_COMMAND_MAX_ARGS, "Too many args");

DT_INST_FOREACH_CHILD(0, CHECK_ARGS)

#define TEST_ITEM(node_id)                                                                         \
    {.work = Z_WORK_DELAYABLE_INITIALIZER(test_item_cb),                                           \
     .at_ms = DT_PROP(node_id, at_ms),                                                             \
     .boot = DT_PROP(node_id, boot),                                                               \
     .args = DT_PROP(node_id, args),                                                               \
     .tx_mode =                                                                                    \
         COND_CODE_1(DT_NODE_HAS_PROP(node_id, tx_mode), (TX_MODE(node_id)), (TX_MODE_sync)),      \
     COND_CODE_1(HAS_FRAME(node_id),                                                               \
                 (.command = COMMAND_receive_frame, .frame = _CONCAT(frame_, node_id),             \
                  .frame_len = sizeof(_CONCAT(frame_, node_id)), ),                                \
                 (.command = _CONCAT(COMMAND_, DT_STRING_TOKEN(node_id, command)), ))},

static struct test_item test_items[] = {DT_INST_FOREACH_CHILD(0, TEST_ITEM)};

static void add_boot_option(void) {
    static struct args_struct_t options[] = {{.option = "studio-test-boot",
                                              .name = "n",
                                              .type = 'u',
                                              .dest = (void *)&boot,
                                              .descript = "Number of this boot in a Studio test"},
                                             ARG_TABLE_ENDMARKER};

    native_add_command_line_opts(options);
}

NATIVE_TASK(add_boot_option, PRE_BOOT_1, 1);

static int test_rpc_transport_init(void) {
    // An option that is not given is set to the highest value
    if (boot == UINT32_MAX) {
        boot = 0;
    }

    for (int i = 0; i < ARRAY_SIZE(test_items); i++) {
        if (test_items[i].boot == boot) {
            k_work_schedule(&test_items[i].work, K_TIMEOUT_ABS_MS(test_items[i].at_ms));
        }
    }

    return 0;
}

SYS_INIT(test_rpc_transport_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
