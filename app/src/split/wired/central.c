/*
 * Copyright (c) 2025 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/types.h>
#include <zephyr/init.h>

#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/ring_buffer.h>

#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>

#include <zmk/stdlib.h>
#include <zmk/behavior.h>
#include <zmk/sensors.h>
#include <zmk/split/central.h>
#include <zmk/split/transport/central.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/sensor_event.h>
#include <zmk/pointing/input_split.h>
#include <zmk/hid_indicators_types.h>
#include <zmk/physical_layouts.h>

#if IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)
#include <zmk/led_link.h>
#endif // IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL)

#include "wired.h"

#define DT_DRV_COMPAT zmk_wired_split

#define IS_HALF_DUPLEX_MODE                                                                        \
    (DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) && DT_INST_PROP_OR(0, half_duplex, false))

// The LED display goes out with the polls, which only half duplex has
#define HAS_LED_LINK (IS_ENABLED(CONFIG_ZMK_LED_LINK_CENTRAL) && IS_HALF_DUPLEX_MODE)

#define RX_BUFFER_SIZE                                                                             \
    ((sizeof(struct event_envelope) + sizeof(struct msg_postfix)) *                                \
     CONFIG_ZMK_SPLIT_WIRED_EVENT_BUFFER_ITEMS)
#define TX_BUFFER_SIZE                                                                             \
    ((sizeof(struct command_envelope) + sizeof(struct msg_postfix)) *                              \
     CONFIG_ZMK_SPLIT_WIRED_CMD_BUFFER_ITEMS)

#if IS_HALF_DUPLEX_MODE

static K_SEM_DEFINE(tx_sem, 0, 1);

#endif

RING_BUF_DECLARE(rx_buf, RX_BUFFER_SIZE);
RING_BUF_DECLARE(tx_buf, TX_BUFFER_SIZE);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

static const struct device *uart = DEVICE_DT_GET(DT_INST_PHANDLE(0, device));

#define HAS_DIR_GPIO (IS_HALF_DUPLEX_MODE && DT_INST_NODE_HAS_PROP(0, dir_gpios))

#if HAS_DIR_GPIO

static const struct gpio_dt_spec dir_gpio = GPIO_DT_SPEC_INST_GET(0, dir_gpios);

#endif

#define HAS_DETECT_GPIO DT_INST_NODE_HAS_PROP(0, detect_gpios)

#if HAS_DETECT_GPIO

static const struct gpio_dt_spec detect_gpio = GPIO_DT_SPEC_INST_GET(0, detect_gpios);

#endif

#else

#error                                                                                             \
    "Need to create a node with compatible of 'zmk,wired-split` with a `device` property set to an enabled UART. See http://zmk.dev/docs/development/hardware-integration/new-shield#wired-split"

#endif

static void publish_events_work(struct k_work *work);

K_WORK_DEFINE(publish_events, publish_events_work);

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)

#if HAS_DETECT_GPIO

static void uart_stopped_work_cb(struct k_work *work);

static K_WORK_DEFINE(uart_stopped_work, uart_stopped_work_cb);

#endif // HAS_DETECT_GPIO

uint8_t async_rx_buf[2][RX_BUFFER_SIZE / 2];

static struct zmk_split_wired_async_state async_state = {
    .process_tx_work = &publish_events,
    .rx_bufs = {async_rx_buf[0], async_rx_buf[1]},
    .rx_bufs_len = RX_BUFFER_SIZE / 2,
    .rx_size_process_trigger = MSG_EXTRA_SIZE + 1,
    .rx_buf = &rx_buf,
    .tx_buf = &tx_buf,
#if HAS_DIR_GPIO
    .dir_gpio = &dir_gpio,
#endif
#if HAS_DETECT_GPIO
    .stopped_work = &uart_stopped_work,
#endif
};

#endif

#if IS_HALF_DUPLEX_MODE

static int can_tx(void) { return k_sem_take(&tx_sem, K_NO_WAIT); }

#else

static inline int can_tx(void) { return 0; }

#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_POLLING)

static void send_pending_tx_work_cb(struct k_work *work);

static K_WORK_DEFINE(wired_central_tx_work, send_pending_tx_work_cb);

static void read_timer_cb(struct k_timer *_timer) {
    zmk_split_wired_poll_in(&rx_buf, uart, &publish_events, NULL);
    // Check if we found any bytes, read some, or read all the bytes in the RX
}

static K_TIMER_DEFINE(wired_central_read_timer, read_timer_cb, NULL);

#endif

static void begin_tx(void) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_INTERRUPT)
    uart_irq_tx_enable(uart);
#elif IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)
    zmk_split_wired_async_tx(&async_state);
#else
    k_work_submit(&wired_central_tx_work);
#endif
}

// Set when the UART did not stop in time and was not suspended
static bool uart_left_on;

static void resume_uart(void) {
    if (uart_left_on) {
        uart_left_on = false;
        return;
    }

#if IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)
    pm_device_runtime_get(uart);
#elif IS_ENABLED(CONFIG_PM_DEVICE)
    pm_device_action_run(uart, PM_DEVICE_ACTION_RESUME);
#endif // IS_ENABLED(CONFIG_PM_DEVICE)
}

static void begin_rx(void) {
    resume_uart();

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)
    zmk_split_wired_async_rx(&async_state);
#else
    unsigned int key = irq_lock();

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_INTERRUPT)
    uart_irq_rx_enable(uart);
#else
    k_timer_start(&wired_central_read_timer, K_TICKS(CONFIG_ZMK_SPLIT_WIRED_POLLING_RX_PERIOD),
                  K_TICKS(CONFIG_ZMK_SPLIT_WIRED_POLLING_RX_PERIOD));
#endif

    // Drop half a frame from before the stop
    ring_buf_reset(&rx_buf);

    irq_unlock(key);
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)
}

#if HAS_DETECT_GPIO

static void suspend_uart(void) {
#if IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)
    pm_device_runtime_put(uart);
#elif IS_ENABLED(CONFIG_PM_DEVICE)
    pm_device_action_run(uart, PM_DEVICE_ACTION_SUSPEND);
#endif // IS_ENABLED(CONFIG_PM_DEVICE)
}

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)

static void uart_stopped_work_cb(struct k_work *work) {
    // Do nothing when the UART stopped in time or was started again
    if (uart_left_on && zmk_split_wired_async_is_stopped(&async_state)) {
        uart_left_on = false;
        suspend_uart();
    }
}

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)

static void stop_rx(void) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_INTERRUPT)
    uart_irq_rx_disable(uart);
#elif IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)
    if (zmk_split_wired_async_shutdown(&async_state) < 0) {
        uart_left_on = true;
        return;
    }
#else
    k_timer_stop(&wired_central_read_timer);
#endif

    suspend_uart();
}

static void drop_tx(void) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)
    zmk_split_wired_async_tx_drop(&async_state);
#else
    unsigned int key = irq_lock();
    zmk_split_wired_drop_pending(&tx_buf);
    irq_unlock(key);
#endif
}

#endif // HAS_DETECT_GPIO

static ssize_t get_payload_data_size(const struct zmk_split_transport_central_command *cmd) {
    switch (cmd->type) {
    case ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_POLL_EVENTS:
        return 0;
    case ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_INVOKE_BEHAVIOR:
        return sizeof(cmd->data.invoke_behavior);
    case ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_SET_PHYSICAL_LAYOUT:
        return sizeof(cmd->data.set_physical_layout);
    case ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_SET_HID_INDICATORS:
        return sizeof(cmd->data.set_hid_indicators);
#if HAS_LED_LINK
    case ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_LED_PART:
        return sizeof(cmd->data.led_part.len) + cmd->data.led_part.len;
#endif // HAS_LED_LINK
    default:
        return -ENOTSUP;
    }
}

static int split_central_wired_send_command(uint8_t source,
                                            struct zmk_split_transport_central_command cmd) {
    if (source != 0) {
        return -EINVAL;
    }

    ssize_t data_size = get_payload_data_size(&cmd);
    if (data_size < 0) {
        LOG_WRN("Failed to determine payload data size %d", data_size);
        return data_size;
    }

    // Data + type + source
    size_t payload_size =
        data_size + sizeof(source) + sizeof(enum zmk_split_transport_central_command_type);

    if (ring_buf_space_get(&tx_buf) < MSG_EXTRA_SIZE + payload_size) {
        LOG_WRN("No room to send command to the peripheral %d", source);
        return -ENOSPC;
    }

    struct command_envelope env = {.prefix =
                                       {
                                           .magic_prefix = ZMK_SPLIT_WIRED_ENVELOPE_MAGIC_PREFIX,
                                           .payload_size = payload_size,
                                       },
                                   .payload = {
                                       .source = source,
                                       .cmd = cmd,
                                   }};

    struct msg_postfix postfix = {.crc =
                                      crc32_ieee((void *)&env, sizeof(env.prefix) + payload_size)};

    ring_buf_put(&tx_buf, (uint8_t *)&env, sizeof(env.prefix) + payload_size);
    ring_buf_put(&tx_buf, (uint8_t *)&postfix, sizeof(postfix));

    if (can_tx() >= 0) {
        begin_tx();
    }

    return 0;
}

static void handle_received_events(void);

#if IS_HALF_DUPLEX_MODE

void rx_done_cb(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(rx_done_work, rx_done_cb);

// Leave the data alone when some just came in, since the work for it runs next
static bool drop_received_byte(void) {
    unsigned int key = irq_lock();
    bool is_dropped = !k_work_is_pending(&publish_events) && ring_buf_get(&rx_buf, NULL, 1) == 1;
    irq_unlock(key);

    return is_dropped;
}

#if HAS_LED_LINK

// Bytes of a command with this much data in the buffer
#define COMMAND_SIZE(data_size)                                                                    \
    (MSG_EXTRA_SIZE + sizeof(uint8_t) + sizeof(enum zmk_split_transport_central_command_type) +    \
     (data_size))

// Room that an LED part leaves in the buffer, for the poll that follows it and for a behavior. The
// poll must always fit, since only a poll gets the events of the keys.
#define LED_PART_RESERVE                                                                           \
    (COMMAND_SIZE(0) +                                                                             \
     COMMAND_SIZE(                                                                                 \
         sizeof(((struct zmk_split_transport_central_command *)0)->data.invoke_behavior)))

BUILD_ASSERT(
    TX_BUFFER_SIZE >=
        COMMAND_SIZE(sizeof(((struct zmk_split_transport_central_command *)0)->data.led_part)) +
            LED_PART_RESERVE,
    "The buffer for the commands has no room for an LED part");

// Put at most one part of the LED display in front of the poll. The poll starts the transfer, so
// this adds no transfer of its own, and behaviors that wait in the buffer go out first.
static void send_led_part(void) {
    struct zmk_split_transport_central_command cmd = {
        .type = ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_LED_PART};
    struct zmk_led_link_part part;
    struct zmk_led_link_ticket ticket;

    // Count this poll also when the part has to wait
    if (!zmk_led_link_central_wired_cycle(&part, &ticket)) {
        return;
    }

    if (ring_buf_space_get(&tx_buf) <
        COMMAND_SIZE(sizeof(part.len) + part.len) + LED_PART_RESERVE) {
        return;
    }

    cmd.data.led_part.len = part.len;
    memcpy(cmd.data.led_part.data, part.data, part.len);

    if (split_central_wired_send_command(0, cmd) == 0) {
        zmk_led_link_central_part_sent(&ticket);
    }
}

#endif // HAS_LED_LINK

void rx_done_cb(struct k_work *work) {
    // Drop half a message, since the peripheral sends nothing more until the next poll. It would
    // hold up the next message. Search on behind it, since it can hide a whole one.
    while (drop_received_byte()) {
        handle_received_events();
    }

    // Handle what just came in first. That work schedules this one again.
    if (k_work_is_pending(&publish_events)) {
        return;
    }

#if HAS_LED_LINK
    send_led_part();
#endif // HAS_LED_LINK

    k_sem_give(&tx_sem);

    // Poll for the next event data!
    int err = split_central_wired_send_command(
        0, (struct zmk_split_transport_central_command){
               .type = ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_POLL_EVENTS,
           });

    // Commands that fill the buffer leave no room for the poll, and only a poll starts a transfer.
    // Send them without it, so the next poll fits. They would stay there forever otherwise.
    if (err == -ENOSPC && can_tx() >= 0) {
        begin_tx();
    }

    k_work_reschedule(&rx_done_work, K_MSEC(CONFIG_ZMK_SPLIT_WIRED_HALF_DUPLEX_RX_TIMEOUT));
}

#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_INTERRUPT)

static void serial_cb(const struct device *dev, void *user_data) {

    while (uart_irq_update(dev) && uart_irq_is_pending(dev)) {
        if (uart_irq_rx_ready(dev)) {
            zmk_split_wired_fifo_read(dev, &rx_buf, &publish_events, NULL);
#if IS_HALF_DUPLEX_MODE
            k_work_reschedule(&rx_done_work,
                              K_TICKS(CONFIG_ZMK_SPLIT_WIRED_HALF_DUPLEX_RX_COMPLETE_TIMEOUT));
#endif
        }

        if (uart_irq_tx_complete(dev)) {

            if (ring_buf_size_get(&tx_buf) == 0) {
                uart_irq_tx_disable(dev);
#if HAS_DIR_GPIO
                gpio_pin_set_dt(&dir_gpio, 0);
#endif
            }
        }

        if (uart_irq_tx_ready(dev)) {
#if HAS_DIR_GPIO
            gpio_pin_set_dt(&dir_gpio, 1);
#endif
            zmk_split_wired_fifo_fill(dev, &tx_buf);
        }
    }
}

#elif IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_POLLING)

static void send_pending_tx_work_cb(struct k_work *work) {
    zmk_split_wired_poll_out(&tx_buf, uart);
}

#endif

#if HAS_DETECT_GPIO

static void notify_transport_status(void);

static struct gpio_callback detect_callback;

static void notify_status_work_cb(struct k_work *_work) { notify_transport_status(); }

static K_WORK_DEFINE(notify_status_work, notify_status_work_cb);

static void detect_pin_irq_callback_handler(const struct device *port, struct gpio_callback *cb,
                                            const gpio_port_pins_t pin) {
    k_work_submit(&notify_status_work);
}

#endif

static bool is_enabled;

static void release_held_positions(void);

static void release_work_cb(struct k_work *work) { release_held_positions(); }

static K_WORK_DELAYABLE_DEFINE(release_work, release_work_cb);

// Cover the wait for the turn to send and the events the peripheral sent before it got the command
#define RESTART_RELEASE_DELAY K_MSEC(50)

static void split_central_wired_peripheral_restarting(uint8_t source) {
    k_work_reschedule(&release_work, RESTART_RELEASE_DELAY);
}

#if HAS_DETECT_GPIO

// Handle every whole message that was received, also one behind half a message, and drop the rest.
// A press in it could be left without a release otherwise.
static void handle_all_received_events(void) {
    handle_received_events();

    for (;;) {
        unsigned int key = irq_lock();
        bool is_dropped = ring_buf_get(&rx_buf, NULL, 1) == 1;
        irq_unlock(key);

        if (!is_dropped) {
            return;
        }

        handle_received_events();
    }
}

static void handle_peripheral_gone(void) {
    handle_all_received_events();

    k_work_cancel_delayable(&release_work);
    release_held_positions();

    // Drop the commands last, since a release can add one. They are stale at the next connection.
    drop_tx();
}

#endif // HAS_DETECT_GPIO

static int zmk_split_wired_central_init(void) {
    if (!device_is_ready(uart)) {
        return -ENODEV;
    }

#if IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)
    pm_device_runtime_put(uart);
#elif IS_ENABLED(CONFIG_PM_DEVICE)
    pm_device_action_run(uart, PM_DEVICE_ACTION_SUSPEND);
#endif // IS_ENABLED(CONFIG_PM_DEVICE)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_INTERRUPT)

    int ret = uart_irq_callback_user_data_set(uart, serial_cb, NULL);

    if (ret < 0) {
        if (ret == -ENOTSUP) {
            LOG_ERR("Interrupt-driven UART API support not enabled");
        } else if (ret == -ENOSYS) {
            LOG_ERR("UART device does not support interrupt-driven API");
        } else {
            LOG_ERR("Error setting UART callback: %d\n", ret);
        }
        return ret;
    }

    uart_irq_rx_enable(uart);

#elif IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)

    async_state.uart = uart;
    int ret = zmk_split_wired_async_init(&async_state);
    if (ret < 0) {
        LOG_ERR("Failed to set up async wired split UART (%d)", ret);
        return ret;
    }

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_*)

#if IS_HALF_DUPLEX_MODE

#if HAS_DIR_GPIO
    gpio_pin_configure_dt(&dir_gpio, GPIO_OUTPUT_INACTIVE);
#endif

#endif // IS_HALF_DUPLEX_MODE

#if HAS_DETECT_GPIO

    gpio_pin_configure_dt(&detect_gpio, GPIO_INPUT);

    gpio_init_callback(&detect_callback, detect_pin_irq_callback_handler, BIT(detect_gpio.pin));
    int err = gpio_add_callback(detect_gpio.port, &detect_callback);
    if (err) {
        LOG_ERR("Error adding the callback to the detect pin: %i", err);
        return err;
    }

    err = gpio_pin_interrupt_configure_dt(&detect_gpio, GPIO_INT_EDGE_BOTH);
    if (err < 0) {
        LOG_WRN("Failed to so configure interrupt for detection pin (%d)", err);
        return err;
    }

#endif // HAS_DETECT_GPIO

    return 0;
}

SYS_INIT(zmk_split_wired_central_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

static int split_central_wired_get_available_source_ids(uint8_t *sources) {
    sources[0] = 0;

    return 1;
}

static int split_central_wired_set_enabled(bool enabled) {
    is_enabled = enabled;

    if (enabled) {
        begin_rx();
#if HAS_LED_LINK
        // The peripheral has nothing of the LED display after the time without the cable
        zmk_led_link_central_session_start(ZMK_LED_LINK_TRANSPORT_WIRED);
#endif // HAS_LED_LINK
#if IS_HALF_DUPLEX_MODE
        k_work_schedule(&rx_done_work, K_MSEC(CONFIG_ZMK_SPLIT_WIRED_HALF_DUPLEX_RX_TIMEOUT));
#endif
        return 0;
#if HAS_DETECT_GPIO
    } else {
#if IS_HALF_DUPLEX_MODE
        k_work_cancel_delayable(&rx_done_work);
#endif
#if HAS_LED_LINK
        zmk_led_link_central_session_end(ZMK_LED_LINK_TRANSPORT_WIRED);
#endif // HAS_LED_LINK
        handle_peripheral_gone();
        stop_rx();
        return 0;
#endif
    }

    return -ENOTSUP;
}

#if HAS_DETECT_GPIO

static zmk_split_transport_central_status_changed_cb_t transport_status_cb;

static int
split_central_wired_set_status_callback(zmk_split_transport_central_status_changed_cb_t cb) {
    transport_status_cb = cb;
    return 0;
}

static struct zmk_split_transport_status split_central_wired_get_status() {
    int detected = gpio_pin_get_dt(&detect_gpio);
    if (detected > 0) {
        return (struct zmk_split_transport_status){
            .available = true,
            .enabled = true, // Track this
            .connections = ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_ALL_CONNECTED,

        };
    } else {
        return (struct zmk_split_transport_status){
            .available = false,
            .enabled = true, // Track this
            .connections = ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_DISCONNECTED,

        };
    }
}

#endif // HAS_DETECT_GPIO

static const struct zmk_split_transport_central_api central_api = {
    .send_command = split_central_wired_send_command,
    .get_available_source_ids = split_central_wired_get_available_source_ids,
    .set_enabled = split_central_wired_set_enabled,
#if HAS_DETECT_GPIO
    .set_status_callback = split_central_wired_set_status_callback,
    .get_status = split_central_wired_get_status,
#endif // HAS_DETECT_GPIO
    .peripheral_restarting = split_central_wired_peripheral_restarting,
};

ZMK_SPLIT_TRANSPORT_CENTRAL_REGISTER(wired_central, &central_api, CONFIG_ZMK_SPLIT_WIRED_PRIORITY);

bool zmk_split_wired_is_selected(void) {
    return zmk_split_central_get_active_transport() == &wired_central;
}

#if HAS_DETECT_GPIO

static void notify_transport_status(void) {
    struct zmk_split_transport_status status = split_central_wired_get_status();

    // This transport stays in use when there is no other. Leave the keys and buttons alone while
    // another one is in use.
    if (is_enabled) {
        if (status.connections == ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_DISCONNECTED) {
            handle_peripheral_gone();
        } else {
            // This runs at every edge of the detect pin, so the cable was out for a moment and a
            // release can be lost. Handle what was received first, since that can be its press.
            handle_all_received_events();
            release_held_positions();
        }
    }

    if (transport_status_cb) {
        transport_status_cb(&wired_central, status);
    }
}

#endif

#define RELEASE_INPUT(node_id) zmk_input_split_peripheral_disconnected(DT_REG_ADDR(node_id));

// The split central knows which keys it holds, and passes no later release of them on
static void release_held_positions(void) {
    zmk_split_transport_central_release_positions(&wired_central, 0);

#if IS_ENABLED(CONFIG_ZMK_INPUT_SPLIT)
    DT_FOREACH_STATUS_OKAY(zmk_input_split, RELEASE_INPUT)
#endif // IS_ENABLED(CONFIG_ZMK_INPUT_SPLIT)
}

static void handle_event(const struct event_payload *payload) {
    if (payload->event.type == ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_SESSION_START) {
        release_held_positions();
        return;
    }

    zmk_split_transport_central_peripheral_event_handler(&wired_central, payload->source,
                                                         payload->event);
}

static void handle_received_events(void) {
    while (ring_buf_size_get(&rx_buf) > MSG_EXTRA_SIZE) {
        struct event_envelope env;
        int item_err =
            zmk_split_wired_get_item(&rx_buf, (uint8_t *)&env, sizeof(struct event_envelope));
        switch (item_err) {
        case 0:
            handle_event(&env.payload);
            break;
        case -EAGAIN:
            return;
        default:
            LOG_WRN("Issue fetching an item from the RX buffer: %d", item_err);
            return;
        }
    }
}

static void publish_events_work(struct k_work *work) {
#if IS_HALF_DUPLEX_MODE
    // Leave the polling stopped when the last bytes come in while this transport is disabled
    if (is_enabled) {
        k_work_reschedule(&rx_done_work,
                          K_MSEC(CONFIG_ZMK_SPLIT_WIRED_HALF_DUPLEX_RX_COMPLETE_TIMEOUT));
    }
#endif // IS_HALF_DUPLEX_MODE

    handle_received_events();
}
