/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zephyr/kernel.h>

/**
 * @brief Receive bytes from the host.
 */
void zmk_studio_test_uart_receive(const uint8_t *buf, size_t len);

/**
 * @brief Take up to fifo_size bytes and send them after the given time, or never when it is 0.
 */
void zmk_studio_test_uart_set_speed(uint32_t fifo_size, uint32_t transfer_ms);

enum zmk_studio_test_uart_host {
    TEST_UART_HOST_SUSPENDED,
    TEST_UART_HOST_CONNECTED,
    TEST_UART_HOST_UNPLUGGED,
};

void zmk_studio_test_uart_set_host(enum zmk_studio_test_uart_host host, bool port_open);

bool zmk_studio_test_uart_is_tx_enabled(void);

/**
 * @brief Called with the bytes that reached the host.
 */
void zmk_studio_test_uart_sent(const uint8_t *buf, size_t len);
