/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

/**
 * @brief One send of a Studio transport that completes later, in a callback.
 *
 * Only the RPC thread starts a send. Every successful start is followed by exactly one release. A
 * send that timed out stays busy until its release, so a late completion never counts for the next
 * send.
 */
struct zmk_rpc_tx_op {
    struct k_sem done;
    atomic_t busy;
    int err;
};

#define ZMK_RPC_TX_OP_DEFINE(name)                                                                 \
    static struct zmk_rpc_tx_op name = {.done = Z_SEM_INITIALIZER(name.done, 0, 1)}

/**
 * @retval 0 on success.
 * @retval -ENOTCONN if the client of the message is gone.
 * @retval -EBUSY if the earlier send was not released yet.
 */
int zmk_rpc_tx_op_start(struct zmk_rpc_tx_op *op);

/**
 * @brief Report the result of the send. Safe to call from any context, also after a timeout.
 */
void zmk_rpc_tx_op_complete(struct zmk_rpc_tx_op *op, int err);

/**
 * @brief Allow the next send. Call this when no completion of this send can follow, or when an
 *        extra completion is harmless. Wakes the RPC thread.
 */
void zmk_rpc_tx_op_release(struct zmk_rpc_tx_op *op);

/**
 * @brief Wait for the completion.
 * @return The result passed to zmk_rpc_tx_op_complete, or -ETIMEDOUT.
 */
int zmk_rpc_tx_op_wait(struct zmk_rpc_tx_op *op, k_timeout_t timeout);
