/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zmk/studio/rpc.h>
#include <zmk/studio/tx_op.h>

int zmk_rpc_tx_op_start(struct zmk_rpc_tx_op *op) {
    // The client can change during the wait for the part before
    if (!zmk_rpc_is_tx_client_connected()) {
        return -ENOTCONN;
    }

    if (!atomic_cas(&op->busy, 0, 1)) {
        return -EBUSY;
    }

    k_sem_reset(&op->done);

    return 0;
}

void zmk_rpc_tx_op_complete(struct zmk_rpc_tx_op *op, int err) {
    op->err = err;
    k_sem_give(&op->done);
}

void zmk_rpc_tx_op_release(struct zmk_rpc_tx_op *op) {
    atomic_clear(&op->busy);

    // A notification may wait for this
    zmk_rpc_wake();
}

int zmk_rpc_tx_op_wait(struct zmk_rpc_tx_op *op, k_timeout_t timeout) {
    if (k_sem_take(&op->done, timeout) < 0) {
        return -ETIMEDOUT;
    }

    return op->err;
}
