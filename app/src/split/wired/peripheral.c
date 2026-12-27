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
#include <zmk/split/peripheral.h>
#include <zmk/split/transport/peripheral.h>
#include <zmk/split/transport/types.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/sensor_event.h>
#include <zmk/pointing/input_split.h>
#include <zmk/hid_indicators_types.h>
#include <zmk/physical_layouts.h>

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)
#include <zmk/led_link.h>
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)

#include "wired.h"

#define DT_DRV_COMPAT zmk_wired_split

#define IS_HALF_DUPLEX_MODE                                                                        \
    (DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) && DT_INST_PROP_OR(0, half_duplex, false))

#define TX_BUFFER_SIZE                                                                             \
    ((sizeof(struct event_envelope) + sizeof(struct msg_postfix)) *                                \
     CONFIG_ZMK_SPLIT_WIRED_EVENT_BUFFER_ITEMS)
#define RX_BUFFER_SIZE                                                                             \
    ((sizeof(struct command_envelope) + sizeof(struct msg_postfix)) *                              \
     CONFIG_ZMK_SPLIT_WIRED_CMD_BUFFER_ITEMS)

RING_BUF_DECLARE(chosen_rx_buf, RX_BUFFER_SIZE);
RING_BUF_DECLARE(chosen_tx_buf, TX_BUFFER_SIZE);

static const uint8_t peripheral_id = 0;

K_SEM_DEFINE(tx_sem, 0, 1);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

static const struct device *uart = DEVICE_DT_GET(DT_INST_PHANDLE(0, device));

#define HAS_DIR_GPIO (DT_INST_NODE_HAS_PROP(0, dir_gpios))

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

static void publish_commands_work(struct k_work *work);

K_WORK_DEFINE(publish_commands, publish_commands_work);

static void process_tx_cb(void);
K_MSGQ_DEFINE(cmd_msg_queue, sizeof(struct zmk_split_transport_central_command),
              ZMK_SPLIT_WIRED_CMD_QUEUE_ITEMS, 4);

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)

#if HAS_DETECT_GPIO

static void uart_stopped_work_cb(struct k_work *work);

static K_WORK_DEFINE(uart_stopped_work, uart_stopped_work_cb);

#endif // HAS_DETECT_GPIO

uint8_t async_rx_buf[2][RX_BUFFER_SIZE / 2];

static struct zmk_split_wired_async_state async_state = {
    .rx_bufs = {async_rx_buf[0], async_rx_buf[1]},
    .rx_bufs_len = RX_BUFFER_SIZE / 2,
    .rx_size_process_trigger = sizeof(struct command_envelope),
    .process_tx_callback = process_tx_cb,
    .rx_buf = &chosen_rx_buf,
    .tx_buf = &chosen_tx_buf,
#if HAS_DIR_GPIO
    .dir_gpio = &dir_gpio,
#endif
#if HAS_DETECT_GPIO
    .stopped_work = &uart_stopped_work,
#endif
};

#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_POLLING)

static void wired_peripheral_read_tick_cb(struct k_timer *timer) {
    zmk_split_wired_poll_in(&chosen_rx_buf, uart, NULL, process_tx_cb);
}

static K_TIMER_DEFINE(wired_peripheral_read_timer, wired_peripheral_read_tick_cb, NULL);

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_POLLING)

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
    k_timer_start(&wired_peripheral_read_timer, K_TICKS(CONFIG_ZMK_SPLIT_WIRED_POLLING_RX_PERIOD),
                  K_TICKS(CONFIG_ZMK_SPLIT_WIRED_POLLING_RX_PERIOD));
#endif

    // Drop half a frame from before the stop
    ring_buf_reset(&chosen_rx_buf);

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
    k_timer_stop(&wired_peripheral_read_timer);
#endif

#if !IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)
    // Drop the events that no poll asked for, since they are stale at the next connection
    unsigned int key = irq_lock();
    zmk_split_wired_drop_pending(&chosen_tx_buf);
    irq_unlock(key);
#endif

    suspend_uart();
}

#endif // HAS_DETECT_GPIO

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_INTERRUPT)

static void serial_cb(const struct device *dev, void *user_data) {
    while (uart_irq_update(dev) && uart_irq_is_pending(dev)) {
        if (uart_irq_rx_ready(dev)) {
            zmk_split_wired_fifo_read(dev, &chosen_rx_buf, NULL, process_tx_cb);
        }

        if (uart_irq_tx_complete(dev)) {
            if (ring_buf_size_get(&chosen_tx_buf) == 0) {
                uart_irq_tx_disable(dev);
            }

#if HAS_DIR_GPIO
            gpio_pin_set_dt(&dir_gpio, 0);
#endif
        }

        if (uart_irq_tx_ready(dev)) {
#if HAS_DIR_GPIO
            gpio_pin_set_dt(&dir_gpio, 1);
#endif
            zmk_split_wired_fifo_fill(dev, &chosen_tx_buf);
        }
    }
}

#elif IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_POLLING)

static void send_pending_tx_work_cb(struct k_work *work) {
    zmk_split_wired_poll_out(&chosen_tx_buf, uart);
}

static K_WORK_DEFINE(send_pending_tx, send_pending_tx_work_cb);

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

static int zmk_split_wired_peripheral_init(void) {
    if (!device_is_ready(uart)) {
        return -ENODEV;
    }

#if IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)
    pm_device_runtime_put(uart);
#elif IS_ENABLED(CONFIG_PM_DEVICE)
    pm_device_action_run(uart, PM_DEVICE_ACTION_SUSPEND);
#endif // IS_ENABLED(CONFIG_PM_DEVICE)

#if HAS_DIR_GPIO
    gpio_pin_configure_dt(&dir_gpio, GPIO_OUTPUT_INACTIVE);
#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_INTERRUPT)
    /* configure interrupt and callback to receive data */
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

#elif IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)
    async_state.uart = uart;
    int ret = zmk_split_wired_async_init(&async_state);
    if (ret < 0) {
        LOG_ERR("Failed to set up async wired split UART (%d)", ret);
        return ret;
    }
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)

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

SYS_INIT(zmk_split_wired_peripheral_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

static void begin_tx(void) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_INTERRUPT)
    uart_irq_tx_enable(uart);
#elif IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)
    zmk_split_wired_async_tx(&async_state);
#elif IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_POLLING)
    k_work_submit(&send_pending_tx);
#endif
}

static ssize_t get_payload_data_size(const struct zmk_split_transport_peripheral_event *evt) {
    switch (evt->type) {
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_INPUT_EVENT:
        return sizeof(evt->data.input_event);
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_KEY_POSITION_EVENT:
        return sizeof(evt->data.key_position_event);
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_SENSOR_EVENT:
        return sizeof(evt->data.sensor_event);
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_BATTERY_EVENT:
        return sizeof(evt->data.battery_event);
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_SESSION_START:
        return 0;
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_LED_STATUS:
        return sizeof(evt->data.led_status);
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)
    default:
        return -ENOTSUP;
    }
}

// Bytes of an event with this much data in the buffer
#define EVENT_SIZE(data_size)                                                                      \
    (MSG_EXTRA_SIZE + sizeof(peripheral_id) +                                                      \
     sizeof(enum zmk_split_transport_peripheral_event_type) + (data_size))

#define SESSION_START_SIZE EVENT_SIZE(0)

// Room that an LED status leaves for the events of four keys, so it never takes the place of a
// press or a release. It waits for the next poll instead.
#define LED_STATUS_RESERVE                                                                         \
    (4 * EVENT_SIZE(                                                                               \
             sizeof(((struct zmk_split_transport_peripheral_event *)0)->data.key_position_event)))

static struct k_spinlock tx_lock;

// Key, touchpad and battery events come from different threads. Lock the interrupts too, since the
// UART callback reads the buffer and must not find half a frame.
static bool put_frame(const struct event_envelope *env, size_t env_size,
                      const struct msg_postfix *postfix, size_t reserved) {
    k_spinlock_key_t key = k_spin_lock(&tx_lock);

    bool has_room = ring_buf_space_get(&chosen_tx_buf) >= env_size + sizeof(*postfix) + reserved;
    if (has_room) {
        ring_buf_put(&chosen_tx_buf, (const uint8_t *)env, env_size);
        ring_buf_put(&chosen_tx_buf, (const uint8_t *)postfix, sizeof(*postfix));
    }

    k_spin_unlock(&tx_lock, key);

    return has_room;
}

static int
split_peripheral_wired_report_event(const struct zmk_split_transport_peripheral_event *event) {
    ssize_t data_size = get_payload_data_size(event);
    if (data_size < 0) {
        LOG_WRN("Failed to determine payload data size %d", data_size);
        return data_size;
    }

    // Data + type + source
    size_t payload_size =
        data_size + sizeof(peripheral_id) + sizeof(enum zmk_split_transport_peripheral_event_type);

    struct event_envelope env = {.prefix =
                                     {
                                         .magic_prefix = ZMK_SPLIT_WIRED_ENVELOPE_MAGIC_PREFIX,
                                         .payload_size = payload_size,
                                     },
                                 .payload = {
                                     .source = peripheral_id,
                                     .event = *event,
                                 }};

    struct msg_postfix postfix = {.crc =
                                      crc32_ieee((void *)&env, sizeof(env.prefix) + payload_size)};

    LOG_HEXDUMP_DBG(&env, sizeof(env.prefix) + payload_size, "Payload");

    // Leave room for a session start, which must fit when nothing else does
    size_t reserved = event->type == ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_SESSION_START
                          ? 0
                          : SESSION_START_SIZE;

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)
    if (event->type == ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_LED_STATUS) {
        reserved += LED_STATUS_RESERVE;
    }
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)

    if (!put_frame(&env, sizeof(env.prefix) + payload_size, &postfix, reserved)) {
        LOG_WRN("No room to send %d bytes to the central", MSG_EXTRA_SIZE + payload_size);
        return -ENOSPC;
    }

#if !IS_HALF_DUPLEX_MODE
    begin_tx();
#endif

    return 0;
}

static bool is_enabled;

// Let the central release what it still holds, since a release can be lost with the cable and the
// central may not have noticed that it was out
static void send_session_start(void) {
    struct zmk_split_transport_peripheral_event ev = {
        .type = ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_SESSION_START};

    // It only fails when the last message that waits is a session start already
    split_peripheral_wired_report_event(&ev);
}

static int split_peripheral_wired_set_enabled(bool enabled) {
    if (is_enabled == enabled) {
        return 0;
    }

    is_enabled = enabled;

    if (enabled) {
        begin_rx();
        send_session_start();
        return 0;
#if HAS_DETECT_GPIO
    } else {
        stop_rx();
        return 0;
#endif
    }

    return -ENOTSUP;
}

#if HAS_DETECT_GPIO

static zmk_split_transport_peripheral_status_changed_cb_t transport_status_cb;

static int
split_peripheral_wired_set_status_callback(zmk_split_transport_peripheral_status_changed_cb_t cb) {
    transport_status_cb = cb;
    return 0;
}

static struct zmk_split_transport_status split_peripheral_wired_get_status() {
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

static const struct zmk_split_transport_peripheral_api peripheral_api = {
    .report_event = split_peripheral_wired_report_event,
    .set_enabled = split_peripheral_wired_set_enabled,
#if HAS_DETECT_GPIO
    .set_status_callback = split_peripheral_wired_set_status_callback,
    .get_status = split_peripheral_wired_get_status,
#endif // HAS_DETECT_GPIO
};

ZMK_SPLIT_TRANSPORT_PERIPHERAL_REGISTER(wired_peripheral, &peripheral_api,
                                        CONFIG_ZMK_SPLIT_WIRED_PRIORITY);

bool zmk_split_wired_is_selected(void) {
    return zmk_split_peripheral_get_active_transport() == &wired_peripheral;
}

#if HAS_DETECT_GPIO

static void notify_transport_status(void) {
    struct zmk_split_transport_status status = split_peripheral_wired_get_status();

    // This runs at every edge of the detect pin. The cable was out for a moment when the pin is
    // high again, and this transport did not stop.
    if (is_enabled && status.available) {
        send_session_start();
    }

    if (transport_status_cb) {
        LOG_DBG("Invoking the status CB");
        transport_status_cb(&wired_peripheral, status);
    }
}

#endif // HAS_DETECT_GPIO

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)

static void take_led_part(const struct command_envelope *env) {
    const size_t head_size = sizeof(env->payload.source) + sizeof(env->payload.cmd.type) +
                             sizeof(env->payload.cmd.data.led_part.len);
    const uint8_t len = env->payload.cmd.data.led_part.len;

    // The length of the part has to match the one of the message it came in
    if (env->prefix.payload_size < head_size || len != env->prefix.payload_size - head_size) {
        LOG_WRN("Dropping an LED part with a wrong length");
        return;
    }

    zmk_led_link_peripheral_receive(&wired_peripheral, env->payload.cmd.data.led_part.data, len);
}

#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)

static void process_tx_cb(void) {
    while (ring_buf_size_get(&chosen_rx_buf) > MSG_EXTRA_SIZE) {
        struct command_envelope env;
        int item_err = zmk_split_wired_get_item(&chosen_rx_buf, (uint8_t *)&env,
                                                sizeof(struct command_envelope));
        switch (item_err) {
        case 0:
            if (env.payload.cmd.type == ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_POLL_EVENTS) {
                begin_tx();
#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)
                zmk_led_link_peripheral_poll_seen();
            } else if (env.payload.cmd.type == ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_LED_PART) {
                // Keep it out of the queue of the behaviors, which has few places
                take_led_part(&env);
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_PERIPHERAL)
            } else {
                int ret = k_msgq_put(&cmd_msg_queue, &env.payload.cmd, K_NO_WAIT);
                if (ret < 0) {
                    LOG_WRN("Failed to queue command for processing (%d)", ret);
                    return;
                }

                k_work_submit(&publish_commands);
            }
            break;
        case -EAGAIN:
            return;
        default:
            LOG_WRN("Issue fetching an item from the RX buffer: %d", item_err);
            return;
        }
    }
}
static void publish_commands_work(struct k_work *work) {
    struct zmk_split_transport_central_command cmd;

    while (k_msgq_get(&cmd_msg_queue, &cmd, K_NO_WAIT) >= 0) {
        zmk_split_transport_peripheral_command_handler(&wired_peripheral, cmd);
    }
}
