/*
 * Copyright (c) 2025 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zephyr/sys/ring_buffer.h>
#include <zephyr/device.h>

#include <zmk/split/transport/types.h>

#define ZMK_SPLIT_WIRED_ENVELOPE_MAGIC_PREFIX "ZmKw"

struct msg_prefix {
    uint8_t magic_prefix[sizeof(ZMK_SPLIT_WIRED_ENVELOPE_MAGIC_PREFIX) - 1];
    uint8_t payload_size;
} __packed;

struct command_payload {
    uint8_t source;
    struct zmk_split_transport_central_command cmd;
} __packed;

struct command_envelope {
    struct msg_prefix prefix;
    struct command_payload payload;
} __packed;

struct event_payload {
    uint8_t source;
    struct zmk_split_transport_peripheral_event event;
} __packed;

struct event_envelope {
    struct msg_prefix prefix;
    struct event_payload payload;
} __packed;

struct msg_postfix {
    uint32_t crc;
} __packed;

#define MSG_EXTRA_SIZE (sizeof(struct msg_prefix) + sizeof(struct msg_postfix))

// Commands that the peripheral holds until its work queue runs them. The central can send as many
// as its buffer holds in one go.
#define ZMK_SPLIT_WIRED_CMD_QUEUE_ITEMS CONFIG_ZMK_SPLIT_WIRED_CMD_BUFFER_ITEMS

typedef void (*zmk_split_wired_process_tx_callback_t)(void);

/**
 * @brief Drop the bytes that wait to be sent, when no transfer reads from the buffer.
 *
 * Lock the interrupts when one of them sends.
 */
static inline void zmk_split_wired_drop_pending(struct ring_buf *tx_buf) {
    // Take back what a transfer claimed and did not finish
    ring_buf_get_finish(tx_buf, 0);
    ring_buf_get(tx_buf, NULL, ring_buf_size_get(tx_buf));
}

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_POLLING)

void zmk_split_wired_poll_out(struct ring_buf *tx_buf, const struct device *uart);

int zmk_split_wired_poll_in(struct ring_buf *rx_buf, const struct device *uart,
                            struct k_work *process_data_work,
                            zmk_split_wired_process_tx_callback_t process_data_cb);

#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_INTERRUPT)

void zmk_split_wired_fifo_read(const struct device *dev, struct ring_buf *buf,
                               struct k_work *process_work,
                               zmk_split_wired_process_tx_callback_t process_cb);
void zmk_split_wired_fifo_fill(const struct device *dev, struct ring_buf *tx_buf);

#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)

struct zmk_split_wired_async_state {
    atomic_t state;

    uint8_t *rx_bufs[2];
    size_t rx_bufs_len;
    size_t rx_size_process_trigger;

    struct ring_buf *tx_buf;
    struct ring_buf *rx_buf;

    zmk_split_wired_process_tx_callback_t process_tx_callback;

    const struct device *uart;

    struct k_work_delayable restart_rx_work;
    struct k_sem rx_stopped;
    struct k_sem tx_stopped;
    struct k_work *process_tx_work;
    // Bytes to drop when the running transfer ends
    uint32_t tx_drop_len;
    // Submitted when the UART has stopped, also when that is after the wait. Can be NULL.
    struct k_work *stopped_work;
    const struct gpio_dt_spec *dir_gpio;
};

int zmk_split_wired_async_init(struct zmk_split_wired_async_state *state);
void zmk_split_wired_async_tx(struct zmk_split_wired_async_state *state);
void zmk_split_wired_async_tx_drop(struct zmk_split_wired_async_state *state);
int zmk_split_wired_async_rx(struct zmk_split_wired_async_state *state);

/**
 * @brief Stop receiving and sending until the next zmk_split_wired_async_rx, and drop what waits to
 * be sent.
 *
 * Call it on the system work queue only, since it can sleep and cancels work of that queue.
 *
 * @retval 0 The UART has stopped and can be suspended.
 * @retval -ETIMEDOUT The UART did not stop in time. Suspend it from stopped_work.
 */
int zmk_split_wired_async_shutdown(struct zmk_split_wired_async_state *state);

/**
 * @brief Whether a shutdown is complete, with no start since.
 */
bool zmk_split_wired_async_is_stopped(struct zmk_split_wired_async_state *state);

#endif

/**
 * @brief Take the next intact message, and drop the damaged data in front of it.
 *
 * @retval 0 A message was read.
 * @retval -EAGAIN There is no whole message yet.
 */
int zmk_split_wired_get_item(struct ring_buf *rx_buf, uint8_t *env, size_t env_size);