/*
 * Copyright (c) 2025 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include "wired.h"

#include <zephyr/sys/crc.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_POLLING)

void zmk_split_wired_poll_out(struct ring_buf *tx_buf, const struct device *uart) {
    uint8_t *buf;
    uint32_t claim_len;
    while ((claim_len = ring_buf_get_claim(tx_buf, &buf, MIN(32, tx_buf->size))) > 0) {
        LOG_HEXDUMP_DBG(buf, claim_len, "TX Bytes");
        for (int i = 0; i < claim_len; i++) {
            uart_poll_out(uart, buf[i]);
        }

        ring_buf_get_finish(tx_buf, claim_len);
    }
}

int zmk_split_wired_poll_in(struct ring_buf *rx_buf, const struct device *uart,
                            struct k_work *process_data_work,
                            zmk_split_wired_process_tx_callback_t process_data_cb) {
    uint8_t *buf;
    uint32_t read = 0;
    uint32_t claim_len = ring_buf_put_claim(rx_buf, &buf, ring_buf_space_get(rx_buf));
    if (claim_len < 1) {
        LOG_WRN("No room available for reading in from the serial port");
        return -ENOSPC;
    }

    bool all_read = false;
    while (read < claim_len) {
        if (uart_poll_in(uart, buf + read) < 0) {
            all_read = true;
            break;
        }

        read++;
    }

    ring_buf_put_finish(rx_buf, read);

    // Leave the start of a message until more comes, since the work postpones the next poll
    if (read > 0) {
        if (process_data_work) {
            k_work_submit(process_data_work);
        } else if (process_data_cb) {
            process_data_cb();
        }
    }

    // TODO: Also indicate if no bytes read at all?
    return (all_read ? 1 : 0);
}

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_POLLING)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_INTERRUPT)

void zmk_split_wired_fifo_read(const struct device *dev, struct ring_buf *buf,
                               struct k_work *process_work,
                               zmk_split_wired_process_tx_callback_t process_cb) {
    // TODO: Add error checking on platforms that support it
    uint32_t last_read = 0, len = 0;
    do {
        uint8_t *buffer;
        len = ring_buf_put_claim(buf, &buffer, buf->size);
        if (len > 0) {
            last_read = uart_fifo_read(dev, buffer, len);

            ring_buf_put_finish(buf, last_read);
        } else {
            LOG_ERR("Dropping incoming RPC byte, insufficient room in the RX buffer. Bump "
                    "CONFIG_ZMK_STUDIO_RPC_RX_BUF_SIZE.");
            uint8_t dummy;
            last_read = uart_fifo_read(dev, &dummy, 1);
        }
    } while (last_read && last_read == len);

    if (process_work) {
        k_work_submit(process_work);
    } else if (process_cb) {
        process_cb();
    }
}

void zmk_split_wired_fifo_fill(const struct device *dev, struct ring_buf *tx_buf) {
    uint32_t len;
    while ((len = ring_buf_size_get(tx_buf)) > 0) {
        uint8_t *buf;
        uint32_t claim_len = ring_buf_get_claim(tx_buf, &buf, tx_buf->size);

        if (claim_len <= 0) {
            break;
        }

        int sent = uart_fifo_fill(dev, buf, claim_len);

        ring_buf_get_finish(tx_buf, MAX(sent, 0));

        if (sent <= 0) {
            break;
        }
    }

    // if (ring_buf_size_get(tx_buf) == 0) {
    //     uart_irq_tx_disable(dev);
    // }
}

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_INTERRUPT)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED_UART_MODE_ASYNC)

#define SPLIT_UART DT_PHANDLE(DT_COMPAT_GET_ANY_STATUS_OKAY(zmk_wired_split), device)

// 1 when the split uses this UART and the UART has the async API, 0 otherwise
#define SPLIT_UART_HAS_ASYNC(n)                                                                    \
    COND_CODE_1(DT_NODE_EXISTS(DT_NODELABEL(uart##n)),                                             \
                ((DT_SAME_NODE(SPLIT_UART, DT_NODELABEL(uart##n)) &&                               \
                  IS_ENABLED(CONFIG_UART_##n##_ASYNC))),                                           \
                (0))

// The nRF drivers choose the API for each UART, and leave out the async one when the interrupt
// driven one is on. The split would then build and never use the cable.
#if DT_NODE_HAS_COMPAT(SPLIT_UART, nordic_nrf_uarte) ||                                            \
    DT_NODE_HAS_COMPAT(SPLIT_UART, nordic_nrf_uart)
BUILD_ASSERT(SPLIT_UART_HAS_ASYNC(0) || SPLIT_UART_HAS_ASYNC(1) || SPLIT_UART_HAS_ASYNC(2) ||
                 SPLIT_UART_HAS_ASYNC(3),
             "The UART of the wired split needs CONFIG_UART_n_ASYNC in async mode. Turn off "
             "CONFIG_UART_n_INTERRUPT_DRIVEN for it.");
#endif

enum ASYNC_STATE_BITS {
    ASYNC_STATE_BIT_RXBUF0_USED = 0,
    ASYNC_STATE_BIT_RXBUF1_USED,
    ASYNC_STATE_BIT_TX_DROP,
    // Set from the start of a shutdown until the next start
    ASYNC_STATE_BIT_SHUTDOWN,
    // Set until the UART reports that it stopped receiving
    ASYNC_STATE_BIT_RX_ACTIVE,
};

// Without a poll to wait for, new data is sent as soon as the UART is free
#define IS_HALF_DUPLEX_MODE                                                                        \
    DT_PROP_OR(DT_COMPAT_GET_ANY_STATUS_OKAY(zmk_wired_split), half_duplex, false)

// The UART needs a few byte times to stop
#define STOP_TIMEOUT K_MSEC(10)

static void start_tx_locked(struct zmk_split_wired_async_state *state) {
    if (atomic_test_bit(&state->state, ASYNC_STATE_BIT_SHUTDOWN)) {
        return;
    }

    uint8_t *buf;
    uint32_t claim_len = ring_buf_get_claim(state->tx_buf, &buf, ring_buf_size_get(state->tx_buf));

    if (claim_len <= 0) {
        return;
    }

    if (state->dir_gpio) {
        gpio_pin_set_dt(state->dir_gpio, 1);
    }

#if !IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    LOG_DBG("Sending %d", claim_len);
#endif
    int err = uart_tx(state->uart, buf, claim_len, SYS_FOREVER_US);
    if (err < 0) {
        LOG_DBG("NO TX %d", err);
    }
}

void zmk_split_wired_async_tx(struct zmk_split_wired_async_state *state) {
    // Keep a shutdown from coming between its check and the start of the transfer
    unsigned int key = irq_lock();
    start_tx_locked(state);
    irq_unlock(key);
}

// Drop what the buffer holds now when the transfer ends, since the UART still reads from it
static void drop_at_tx_end_locked(struct zmk_split_wired_async_state *state) {
    // Count the bytes of the transfer too
    ring_buf_get_finish(state->tx_buf, 0);
    state->tx_drop_len = ring_buf_size_get(state->tx_buf);
    atomic_set_bit(&state->state, ASYNC_STATE_BIT_TX_DROP);
}

void zmk_split_wired_async_tx_drop(struct zmk_split_wired_async_state *state) {
    unsigned int key = irq_lock();

    if (uart_tx_abort(state->uart) == 0) {
        drop_at_tx_end_locked(state);
    } else {
        zmk_split_wired_drop_pending(state->tx_buf);
    }

    irq_unlock(key);
}

bool zmk_split_wired_async_is_stopped(struct zmk_split_wired_async_state *state) {
    return atomic_test_bit(&state->state, ASYNC_STATE_BIT_SHUTDOWN) &&
           !atomic_test_bit(&state->state, ASYNC_STATE_BIT_RX_ACTIVE) &&
           !atomic_test_bit(&state->state, ASYNC_STATE_BIT_TX_DROP);
}

static void report_stop(struct zmk_split_wired_async_state *state, struct k_sem *stopped) {
    k_sem_give(stopped);

    // Let a stop that comes after the wait suspend the UART
    if (state->stopped_work && zmk_split_wired_async_is_stopped(state)) {
        k_work_submit(state->stopped_work);
    }
}

static void drop_after_tx(struct zmk_split_wired_async_state *state) {
    // Keep what was added since, which belongs to the next connection
    ring_buf_get_finish(state->tx_buf, 0);
    ring_buf_get(state->tx_buf, NULL, state->tx_drop_len);

    if (state->dir_gpio) {
        gpio_pin_set_dt(state->dir_gpio, 0);
    }

    report_stop(state, &state->tx_stopped);

    // In half duplex mode the next poll sends it
    if (!IS_HALF_DUPLEX_MODE) {
        zmk_split_wired_async_tx(state);
    }
}

int zmk_split_wired_async_rx(struct zmk_split_wired_async_state *state) {
    // Keep the callback out until the buffers are marked
    unsigned int key = irq_lock();

    atomic_clear_bit(&state->state, ASYNC_STATE_BIT_SHUTDOWN);

    int ret = uart_rx_enable(state->uart, state->rx_bufs[0], state->rx_bufs_len,
                             CONFIG_ZMK_SPLIT_WIRED_ASYNC_RX_TIMEOUT);
    if (ret == 0) {
        atomic_set_bit(&state->state, ASYNC_STATE_BIT_RX_ACTIVE);
        atomic_set_bit(&state->state, ASYNC_STATE_BIT_RXBUF0_USED);
        atomic_clear_bit(&state->state, ASYNC_STATE_BIT_RXBUF1_USED);

        // Drop half a frame from before the stop
        ring_buf_reset(state->rx_buf);
    }

    irq_unlock(key);

    // After a stop that took too long, the callback starts it again when the stop is done
    if (ret < 0) {
        LOG_ERR("Failed to enable RX (%d)", ret);
    }

    return ret;
}

int zmk_split_wired_async_shutdown(struct zmk_split_wired_async_state *state) {
    __ASSERT(k_current_get() == k_work_queue_thread_get(&k_sys_work_q),
             "The wired split must stop on the system work queue");

    unsigned int key = irq_lock();

    // Forget a stop that was reported after an earlier wait had ended
    k_sem_reset(&state->rx_stopped);
    k_sem_reset(&state->tx_stopped);

    atomic_set_bit(&state->state, ASYNC_STATE_BIT_SHUTDOWN);

    // Go by the callback and not by the result, since the UART can still be on its way to a stop
    uart_rx_disable(state->uart);
    bool rx_active = atomic_test_bit(&state->state, ASYNC_STATE_BIT_RX_ACTIVE);

    bool tx_active = uart_tx_abort(state->uart) == 0;
    if (tx_active) {
        drop_at_tx_end_locked(state);
    }

    irq_unlock(key);

    int rx_err = rx_active ? k_sem_take(&state->rx_stopped, STOP_TIMEOUT) : 0;
    int tx_err = tx_active ? k_sem_take(&state->tx_stopped, STOP_TIMEOUT) : 0;

    // Cancel a restart that the callback asked for before the shutdown
    k_work_cancel_delayable(&state->restart_rx_work);

    // Drop what was added during the wait too
    key = irq_lock();

    if (atomic_test_bit(&state->state, ASYNC_STATE_BIT_TX_DROP)) {
        drop_at_tx_end_locked(state);
    } else {
        zmk_split_wired_drop_pending(state->tx_buf);
    }

    bool is_stopped = zmk_split_wired_async_is_stopped(state);

    irq_unlock(key);

    if (!is_stopped) {
        LOG_ERR("The UART did not stop in time (RX %d, TX %d)", rx_err, tx_err);
        return -ETIMEDOUT;
    }

    return 0;
}

static void restart_rx_work_cb(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct zmk_split_wired_async_state *state =
        CONTAINER_OF(dwork, struct zmk_split_wired_async_state, restart_rx_work);

    zmk_split_wired_async_rx(state);
}

static void async_uart_cb(const struct device *dev, struct uart_event *ev, void *user_data) {
    struct zmk_split_wired_async_state *state = (struct zmk_split_wired_async_state *)user_data;

    switch (ev->type) {
    case UART_TX_ABORTED:
        if (atomic_test_and_clear_bit(&state->state, ASYNC_STATE_BIT_TX_DROP)) {
            drop_after_tx(state);
            break;
        }

        // This can only really occur for a TX timeout for a HW flow control UART setup. What to do
        // here in practice?
        LOG_WRN("TX Aborted");
        break;
    case UART_TX_DONE:
        LOG_DBG("TX Done %d", ev->data.tx.len);
        if (atomic_test_and_clear_bit(&state->state, ASYNC_STATE_BIT_TX_DROP)) {
            drop_after_tx(state);
            break;
        }

        ring_buf_get_finish(state->tx_buf, ev->data.tx.len);
        if (ring_buf_size_get(state->tx_buf) > 0) {
            zmk_split_wired_async_tx(state);
        } else {
            if (state->dir_gpio) {
                gpio_pin_set_dt(state->dir_gpio, 0);
            }
        }
        break;
    case UART_RX_RDY: {
        if (atomic_test_bit(&state->state, ASYNC_STATE_BIT_SHUTDOWN)) {
            break;
        }

        // Process the data after an overrun too, since only that makes room again
        size_t received =
            ring_buf_put(state->rx_buf, &ev->data.rx.buf[ev->data.rx.offset], ev->data.rx.len);
        if (received < ev->data.rx.len) {
            LOG_ERR("RX overrun!");
        }

        // LOG_DBG("RX %d and now buffer is %d", received, ring_buf_size_get(state->rx_buf));
        if (state->process_tx_callback) {
            state->process_tx_callback();
        } else if (state->process_tx_work) {
            k_work_submit(state->process_tx_work);
        }

        break;
    }
    case UART_RX_BUF_RELEASED:
        if (ev->data.rx_buf.buf == state->rx_bufs[0]) {
            atomic_clear_bit(&state->state, ASYNC_STATE_BIT_RXBUF0_USED);
        } else if (ev->data.rx_buf.buf == state->rx_bufs[1]) {
            atomic_clear_bit(&state->state, ASYNC_STATE_BIT_RXBUF1_USED);
        }

        break;
    case UART_RX_BUF_REQUEST:
        // Give no new buffer, since the UART would go on with it
        if (atomic_test_bit(&state->state, ASYNC_STATE_BIT_SHUTDOWN)) {
            break;
        }

        if (!atomic_test_and_set_bit(&state->state, ASYNC_STATE_BIT_RXBUF0_USED)) {
            uart_rx_buf_rsp(state->uart, state->rx_bufs[0], state->rx_bufs_len);
            break;
        }

        if (!atomic_test_and_set_bit(&state->state, ASYNC_STATE_BIT_RXBUF1_USED)) {
            uart_rx_buf_rsp(state->uart, state->rx_bufs[1], state->rx_bufs_len);
            break;
        }

        LOG_WRN("No RX buffers available!");
        break;
    case UART_RX_STOPPED:
        // LOG_WRN("UART RX Stopped %d with state %ld", ev->data.rx_stop.reason, state->state);
        break;
    case UART_RX_DISABLED: {
        atomic_clear_bit(&state->state, ASYNC_STATE_BIT_RX_ACTIVE);

        if (atomic_test_bit(&state->state, ASYNC_STATE_BIT_SHUTDOWN)) {
            report_stop(state, &state->rx_stopped);
            break;
        }

        k_work_schedule(&state->restart_rx_work, K_MSEC(1));

        break;
    }
    default:
        break;
    }
}

int zmk_split_wired_async_init(struct zmk_split_wired_async_state *state) {
    __ASSERT(state != NULL, "State is null");

    k_work_init_delayable(&state->restart_rx_work, restart_rx_work_cb);
    k_sem_init(&state->rx_stopped, 0, 1);
    k_sem_init(&state->tx_stopped, 0, 1);

    // Send nothing before the first start, since the UART is suspended until then
    atomic_set_bit(&state->state, ASYNC_STATE_BIT_SHUTDOWN);

    int ret = uart_callback_set(state->uart, async_uart_cb, state);
    if (ret < 0) {
        LOG_ERR("Failed to set up async callback on UART (%d)", ret);
        return ret;
    }

    // atomic_set_bit(&state->state, ASYNC_STATE_BIT_RXBUF0_USED);

    // ret = uart_rx_enable(state->uart, state->rx_bufs[0], state->rx_bufs_len,
    //                      CONFIG_ZMK_SPLIT_WIRED_ASYNC_RX_TIMEOUT);
    // if (ret < 0) {
    //     LOG_ERR("Failed to enable RX (%d)", ret);
    //     return ret;
    // }

    return 0;
}

#endif

// Read without taking the bytes. The caller ends it with ring_buf_get_finish.
static void claim_copy(struct ring_buf *rx_buf, uint8_t *data, size_t size) {
    while (size > 0) {
        uint8_t *src;
        uint32_t claimed = ring_buf_get_claim(rx_buf, &src, size);
        __ASSERT(claimed > 0, "Somehow read less than we expect from the RX buffer");
        if (claimed == 0) {
            return;
        }

        memcpy(data, src, claimed);
        data += claimed;
        size -= claimed;
    }
}

int zmk_split_wired_get_item(struct ring_buf *rx_buf, uint8_t *env, size_t env_size) {
    while (ring_buf_size_get(rx_buf) > sizeof(struct msg_prefix) + sizeof(struct msg_postfix)) {
        struct msg_prefix prefix;

        __ASSERT_EVAL(
            (void)ring_buf_peek(rx_buf, (uint8_t *)&prefix, sizeof(prefix)),
            uint32_t peek_read = ring_buf_peek(rx_buf, (uint8_t *)&prefix, sizeof(prefix)),
            peek_read == sizeof(prefix), "Somehow read less than we expect from the RX buffer");

        if (memcmp(&prefix.magic_prefix, &ZMK_SPLIT_WIRED_ENVELOPE_MAGIC_PREFIX,
                   sizeof(prefix.magic_prefix)) != 0) {
            uint8_t discarded_byte;
            ring_buf_get(rx_buf, &discarded_byte, 1);

            LOG_WRN("Prefix mismatch, discarding byte %0x", discarded_byte);

            continue;
        }

        size_t payload_to_read = sizeof(prefix) + prefix.payload_size;

        if (prefix.payload_size == 0 || payload_to_read > env_size) {
            LOG_WRN("Invalid message with payload %d, expected max %d", payload_to_read, env_size);

            // Search on behind the first byte, since the length can be the start of a whole message
            ring_buf_get(rx_buf, NULL, 1);

            continue;
        }

        if (ring_buf_size_get(rx_buf) < payload_to_read + sizeof(struct msg_postfix)) {
            return -EAGAIN;
        }

        struct msg_postfix postfix;
        claim_copy(rx_buf, env, payload_to_read);
        claim_copy(rx_buf, (uint8_t *)&postfix, sizeof(postfix));

        uint32_t crc = crc32_ieee(env, payload_to_read);
        if (crc != postfix.crc) {
            LOG_WRN("Data corruption in received peripheral event, ignoring %d vs %d", crc,
                    postfix.crc);

            // Take one byte only, since half a message can be followed by a whole one
            ring_buf_get_finish(rx_buf, 1);

            continue;
        }

        ring_buf_get_finish(rx_buf, payload_to_read + sizeof(postfix));

        return 0;
    }

    return -EAGAIN;
}
