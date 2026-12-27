/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/ring_buffer.h>

#include <zephyr/logging/log.h>
#include <zmk/event_manager.h>
#include <zmk/studio/rpc.h>
#include <zmk/studio/tx_op.h>

#if IS_ENABLED(CONFIG_ZMK_USB)
#include <zmk/events/usb_conn_state_changed.h>
#endif

LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

/* change this to any other UART peripheral if desired */
#define UART_DEVICE_NODE DT_CHOSEN(zmk_studio_rpc_uart)

static const struct device *const uart_dev = DEVICE_DT_GET(UART_DEVICE_NODE);

#if IS_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN)

ZMK_RPC_TX_OP_DEFINE(tx_op);

static int wait_for_progress(void) {
    int err = zmk_rpc_tx_op_start(&tx_op);
    if (err < 0) {
        return err;
    }

    uart_irq_tx_enable(uart_dev);

    err = zmk_rpc_tx_op_wait(&tx_op, K_MSEC(CONFIG_ZMK_STUDIO_TRANSPORT_TX_TIMEOUT_MS));
    if (err < 0) {
        uart_irq_tx_disable(uart_dev);
    }

    // A late completion is harmless, since tx_notify checks the buffer after every wait
    zmk_rpc_tx_op_release(&tx_op);

    return err;
}

static bool port_is_closed(void) {
#if IS_ENABLED(CONFIG_UART_LINE_CTRL)
    uint32_t dtr;
    return uart_line_ctrl_get(uart_dev, UART_LINE_CTRL_DTR, &dtr) == 0 && dtr == 0;
#else
    return false;
#endif
}

static int tx_notify(struct ring_buf *tx_buf, size_t added, bool msg_done, void *user_data) {
    while (msg_done ? !ring_buf_is_empty(tx_buf) : ring_buf_space_get(tx_buf) == 0) {
        int err = wait_for_progress();
        if (err < 0) {
            return port_is_closed() ? -ENOTCONN : err;
        }
    }

    return 0;
}

#else

static int tx_notify(struct ring_buf *tx_buf, size_t added, bool msg_done, void *user_data) {
    uint8_t *buf;
    uint32_t claim_len;
    while ((claim_len = ring_buf_get_claim(tx_buf, &buf, tx_buf->size)) > 0) {
        for (int i = 0; i < claim_len; i++) {
            uart_poll_out(uart_dev, buf[i]);
        }

        ring_buf_get_finish(tx_buf, claim_len);
    }

    return 0;
}

#endif

#if !IS_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN)

static void uart_rx_main(void) {
    for (;;) {
        uint8_t *buf;
        struct ring_buf *ring_buf = zmk_rpc_get_rx_buf();
        uint32_t claim_len = ring_buf_put_claim(ring_buf, &buf, 1);

        if (claim_len < 1) {
            LOG_WRN("NO CLAIM ABLE TO BE HAD");
            k_sleep(K_MSEC(1));
            continue;
        }

        if (uart_poll_in(uart_dev, buf) < 0) {
            ring_buf_put_finish(ring_buf, 0);
            k_sleep(K_MSEC(1));
        } else {
            ring_buf_put_finish(ring_buf, 1);
            zmk_rpc_rx_notify();
        }
    }
}

K_THREAD_DEFINE(uart_transport_read_thread, CONFIG_ZMK_STUDIO_TRANSPORT_UART_RX_STACK_SIZE,
                uart_rx_main, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);

#endif

static int start_rx() {
#if IS_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN)
    uart_irq_rx_enable(uart_dev);
#else
    k_thread_resume(uart_transport_read_thread);
#endif
    return 0;
}

static int stop_rx(void) {
#if IS_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN)
    uart_irq_rx_disable(uart_dev);
    uart_irq_tx_disable(uart_dev);
#else
    k_thread_suspend(uart_transport_read_thread);
#endif
    return 0;
}

static void stop_tx(void) {
#if IS_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN)
    uart_irq_tx_disable(uart_dev);
#endif
}

ZMK_RPC_TRANSPORT(uart, ZMK_TRANSPORT_USB, start_rx, stop_rx, NULL, tx_notify, stop_tx);

#if IS_ENABLED(CONFIG_UART_LINE_CTRL)

bool zmk_rpc_uart_is_port_open(void) {
    uint32_t dtr;
    return uart_line_ctrl_get(uart_dev, UART_LINE_CTRL_DTR, &dtr) == 0 && dtr != 0;
}

#endif // IS_ENABLED(CONFIG_UART_LINE_CTRL)

#if IS_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN)

static void send_from_buffer(void) {
    struct ring_buf *tx_buf = zmk_rpc_get_tx_buf();
    uint8_t *buf;
    uint32_t claim_len;
    bool moved = false;

    while ((claim_len = ring_buf_get_claim(tx_buf, &buf, tx_buf->size)) > 0) {
        // The bytes can be older than the client, for example after the cable was plugged in again
        if (!zmk_rpc_is_tx_client_connected()) {
            ring_buf_get_finish(tx_buf, 0);
            uart_irq_tx_disable(uart_dev);
            zmk_rpc_tx_op_complete(&tx_op, -ENOTCONN);
            return;
        }

        // Keep the call out of MAX, which evaluates its arguments twice
        int filled = uart_fifo_fill(uart_dev, buf, claim_len);
        uint32_t sent = MAX(filled, 0);
        ring_buf_get_finish(tx_buf, sent);
        moved = moved || sent > 0;

        if (sent < claim_len) {
            break;
        }
    }

    if (ring_buf_is_empty(tx_buf)) {
        uart_irq_tx_disable(uart_dev);
        zmk_rpc_tx_op_complete(&tx_op, 0);
    } else if (moved) {
        zmk_rpc_tx_op_complete(&tx_op, 0);
    } else if (uart_irq_tx_ready(uart_dev)) {
        // A slow host clears the ready state and calls back later. A host that is gone leaves it
        // set and takes nothing.
        uart_irq_tx_disable(uart_dev);
        zmk_rpc_tx_op_complete(&tx_op, -EIO);
    }
}

/*
 * Read characters from UART until line end is detected. Afterwards push the
 * data to the message queue.
 */
static void serial_cb(const struct device *dev, void *user_data) {
    if (!uart_irq_update(uart_dev)) {
        return;
    }

    if (uart_irq_rx_ready(uart_dev)) {
        /* read until FIFO empty */
        uint32_t last_read = 0, len = 0;
        struct ring_buf *buf = zmk_rpc_get_rx_buf();
        do {
            uint8_t *buffer;
            len = ring_buf_put_claim(buf, &buffer, buf->size);
            if (len > 0) {
                last_read = uart_fifo_read(uart_dev, buffer, len);

                ring_buf_put_finish(buf, last_read);
            } else {
                LOG_ERR("Dropping incoming RPC byte, insufficient room in the RX buffer. Bump "
                        "CONFIG_ZMK_STUDIO_RPC_RX_BUF_SIZE.");
                uint8_t dummy;
                last_read = uart_fifo_read(uart_dev, &dummy, 1);
            }
        } while (last_read && last_read == len);

        zmk_rpc_rx_notify();
    }

    if (uart_irq_tx_ready(uart_dev)) {
        send_from_buffer();
    }
}

#endif

static int uart_rpc_interface_init(void) {
    if (!device_is_ready(uart_dev)) {
        LOG_ERR("UART device not found!");
        return -ENODEV;
    }

#if IS_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN)
    /* configure interrupt and callback to receive data */
    int ret = uart_irq_callback_user_data_set(uart_dev, serial_cb, NULL);

    if (ret < 0) {
        if (ret == -ENOTSUP) {
            printk("Interrupt-driven UART API support not enabled\n");
        } else if (ret == -ENOSYS) {
            printk("UART device does not support interrupt-driven API\n");
        } else {
            printk("Error setting UART callback: %d\n", ret);
        }
        return ret;
    }
#endif // IS_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN)

    return 0;
}

SYS_INIT(uart_rpc_interface_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

#if IS_ENABLED(CONFIG_ZMK_USB)

static int uart_rpc_listener(const zmk_event_t *eh) {
    static enum zmk_usb_conn_state last_state = ZMK_USB_CONN_NONE;
    enum zmk_usb_conn_state state = as_zmk_usb_conn_state_changed(eh)->conn_state;

    // Suspend and resume raise this event with the same state and the same client
    if (state != last_state) {
        last_state = state;
        zmk_rpc_client_connected(ZMK_TRANSPORT_USB);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(uart_rpc_listener, uart_rpc_listener);
ZMK_SUBSCRIPTION(uart_rpc_listener, zmk_usb_conn_state_changed);

#endif // IS_ENABLED(CONFIG_ZMK_USB)
