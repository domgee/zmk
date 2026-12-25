/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_studio_test_uart

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/ring_buffer.h>

#include "test_uart.h"

// Follow cdc_acm.c. The ready state is cleared by every fill and set again when the transfer is
// done. A fill without a host takes nothing and leaves it as it is. Unplugging clears it, and the
// next host sets it again and runs the callback.

static const struct device *uart_dev = DEVICE_DT_INST_GET(0);

static uart_irq_callback_user_data_t irq_cb;
static void *irq_cb_data;
static bool tx_irq_enabled;
static bool rx_irq_enabled;
static bool tx_ready = true;

static enum zmk_studio_test_uart_host uart_host = TEST_UART_HOST_CONNECTED;
static bool host_port_open = true;

static uint8_t fifo[1024];
static size_t fifo_len;
static uint32_t fifo_capacity = sizeof(fifo);
static uint32_t transfer_time_ms = 1;

RING_BUF_DECLARE(rx_fifo, 1024);

static void irq_work_cb(struct k_work *work) { irq_cb(uart_dev, irq_cb_data); }

static K_WORK_DEFINE(irq_work, irq_work_cb);

static void transfer_cb(struct k_work *work) {
    if (uart_host != TEST_UART_HOST_CONNECTED) {
        return;
    }

    zmk_studio_test_uart_sent(fifo, fifo_len);
    fifo_len = 0;
    tx_ready = true;

    if (tx_irq_enabled) {
        k_work_submit(&irq_work);
    }
}

static K_WORK_DELAYABLE_DEFINE(transfer_work, transfer_cb);

static void start_transfer(void) {
    if (uart_host == TEST_UART_HOST_CONNECTED && transfer_time_ms > 0) {
        k_work_schedule(&transfer_work, K_MSEC(transfer_time_ms));
    }
}

void zmk_studio_test_uart_receive(const uint8_t *buf, size_t len) {
    ring_buf_put(&rx_fifo, buf, len);

    if (rx_irq_enabled) {
        k_work_submit(&irq_work);
    }
}

void zmk_studio_test_uart_set_speed(uint32_t fifo_size, uint32_t transfer_ms) {
    fifo_capacity = MIN(fifo_size, sizeof(fifo));
    transfer_time_ms = transfer_ms;

    if (fifo_len > 0) {
        start_transfer();
    }
}

void zmk_studio_test_uart_set_host(enum zmk_studio_test_uart_host host, bool port_open) {
    bool was_unplugged = uart_host == TEST_UART_HOST_UNPLUGGED;
    uart_host = host;
    host_port_open = port_open;

    if (host == TEST_UART_HOST_UNPLUGGED) {
        k_work_cancel_delayable(&transfer_work);
        fifo_len = 0;
        tx_ready = false;
        return;
    }

    if (was_unplugged) {
        tx_ready = true;

        if (tx_irq_enabled) {
            k_work_submit(&irq_work);
        }
    }

    if (fifo_len > 0) {
        start_transfer();
    }
}

bool zmk_studio_test_uart_is_tx_enabled(void) { return tx_irq_enabled; }

static int test_uart_fifo_fill(const struct device *dev, const uint8_t *buf, int len) {
    if (uart_host != TEST_UART_HOST_CONNECTED) {
        return 0;
    }

    size_t taken = MIN(len, fifo_capacity - MIN(fifo_len, fifo_capacity));
    memcpy(&fifo[fifo_len], buf, taken);
    fifo_len += taken;
    tx_ready = false;
    start_transfer();

    return taken;
}

static int test_uart_fifo_read(const struct device *dev, uint8_t *buf, const int size) {
    return ring_buf_get(&rx_fifo, buf, size);
}

static void test_uart_tx_enable(const struct device *dev) {
    tx_irq_enabled = true;

    if (tx_ready) {
        k_work_submit(&irq_work);
    }
}

static void test_uart_tx_disable(const struct device *dev) { tx_irq_enabled = false; }

static int test_uart_tx_ready(const struct device *dev) { return tx_irq_enabled && tx_ready; }

static void test_uart_rx_enable(const struct device *dev) {
    rx_irq_enabled = true;

    if (!ring_buf_is_empty(&rx_fifo)) {
        k_work_submit(&irq_work);
    }
}

static void test_uart_rx_disable(const struct device *dev) { rx_irq_enabled = false; }

static int test_uart_rx_ready(const struct device *dev) { return !ring_buf_is_empty(&rx_fifo); }

static int test_uart_irq_update(const struct device *dev) { return 1; }

static void test_uart_set_callback(const struct device *dev, uart_irq_callback_user_data_t cb,
                                   void *cb_data) {
    irq_cb = cb;
    irq_cb_data = cb_data;
}

static int test_uart_line_ctrl_get(const struct device *dev, uint32_t ctrl, uint32_t *val) {
    if (ctrl != UART_LINE_CTRL_DTR) {
        return -ENOTSUP;
    }

    *val = host_port_open;

    return 0;
}

static const struct uart_driver_api test_uart_api = {
    .fifo_fill = test_uart_fifo_fill,
    .fifo_read = test_uart_fifo_read,
    .irq_tx_enable = test_uart_tx_enable,
    .irq_tx_disable = test_uart_tx_disable,
    .irq_tx_ready = test_uart_tx_ready,
    .irq_rx_enable = test_uart_rx_enable,
    .irq_rx_disable = test_uart_rx_disable,
    .irq_rx_ready = test_uart_rx_ready,
    .irq_update = test_uart_irq_update,
    .irq_callback_set = test_uart_set_callback,
    .line_ctrl_get = test_uart_line_ctrl_get,
};

DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEVICE,
                      &test_uart_api);
