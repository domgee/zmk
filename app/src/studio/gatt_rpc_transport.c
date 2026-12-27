/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <sys/types.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/sys/ring_buffer.h>

#include <zmk/ble.h>
#include <zmk/event_manager.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/studio/rpc.h>
#include <zmk/studio/tx_op.h>

#include "uuid.h"

#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

static bool handling_rx = false;

static atomic_t is_subscribed;

bool zmk_rpc_ble_is_subscribed(void) { return atomic_get(&is_subscribed) != 0; }

static void rpc_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value) {
    ARG_UNUSED(attr);

    bool notif_enabled = (value == BT_GATT_CCC_INDICATE);
    atomic_set(&is_subscribed, notif_enabled);

    LOG_INF("RPC Notifications %s", notif_enabled ? "enabled" : "disabled");

    // Also without notifications, since then no client reads from here anymore and what the
    // last one started has to end
    zmk_rpc_client_connected(ZMK_TRANSPORT_BLE);

#if CONFIG_ZMK_STUDIO_TRANSPORT_BLE_PREF_LATENCY < CONFIG_BT_PERIPHERAL_PREF_LATENCY
    struct bt_conn *conn = zmk_ble_active_profile_conn();
    if (conn) {
        uint8_t latency = notif_enabled ? CONFIG_ZMK_STUDIO_TRANSPORT_BLE_PREF_LATENCY
                                        : CONFIG_BT_PERIPHERAL_PREF_LATENCY;

        int ret = bt_conn_le_param_update(
            conn,
            BT_LE_CONN_PARAM(CONFIG_BT_PERIPHERAL_PREF_MIN_INT, CONFIG_BT_PERIPHERAL_PREF_MAX_INT,
                             latency, CONFIG_BT_PERIPHERAL_PREF_TIMEOUT));
        if (ret < 0) {
            LOG_WRN("Failed to request lower latency while studio is active (%d)", ret);
        }

        bt_conn_unref(conn);
    }
#endif
}

static ssize_t read_rpc_resp(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                             uint16_t len, uint16_t offset) {

    LOG_DBG("Read response for length %d at offset %d", len, offset);
    return 0;
}

static ssize_t write_rpc_req(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
                             uint16_t len, uint16_t offset, uint8_t flags) {
    if (!handling_rx) {
        return len;
    }

    struct ring_buf *rpc_buf = zmk_rpc_get_rx_buf();
    if (ring_buf_space_get(rpc_buf) < len) {
        LOG_WRN("Refusing %d bytes, no room in the RX buffer", len);
        return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
    }

    ring_buf_put(rpc_buf, buf, len);

    zmk_rpc_rx_notify();

    return len;
}

BT_GATT_SERVICE_DEFINE(
    rpc_interface, BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_128(ZMK_STUDIO_BT_SERVICE_UUID)),
    BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(ZMK_STUDIO_BT_RPC_CHRC_UUID),
                           BT_GATT_CHRC_WRITE | BT_GATT_CHRC_READ | BT_GATT_CHRC_INDICATE,
                           BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT, read_rpc_resp,
                           write_rpc_req, NULL),
    BT_GATT_CCC(rpc_ccc_cfg_changed, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT));

static int gatt_start_rx() {
    handling_rx = true;
    return 0;
}

static int gatt_stop_rx(void) {
    handling_rx = false;
    return 0;
}

// An indication has a 3 byte header
#define TX_CHUNK_MAX MIN(CONFIG_BT_L2CAP_TX_MTU - 3, CONFIG_ZMK_STUDIO_RPC_TX_BUF_SIZE)

ZMK_RPC_TX_OP_DEFINE(tx_op);

static void indicate_done(struct bt_conn *conn, struct bt_gatt_indicate_params *params,
                          uint8_t err) {
    zmk_rpc_tx_op_complete(&tx_op, err == 0 ? 0 : -EIO);
}

// Called after indicate_done on the same thread, also when the connection is lost
static void indicate_destroyed(struct bt_gatt_indicate_params *params) {
    zmk_rpc_tx_op_release(&tx_op);
}

static int send_chunk(struct bt_conn *conn, struct ring_buf *tx_buf, size_t len) {
    // The Bluetooth stack uses the parameters until indicate_destroyed
    static struct bt_gatt_indicate_params params = {
        .attr = &rpc_interface.attrs[1],
        .func = indicate_done,
        .destroy = indicate_destroyed,
    };
    static uint8_t chunk[TX_CHUNK_MAX];

    int err = zmk_rpc_tx_op_start(&tx_op);
    if (err < 0) {
        return err;
    }

    params.data = chunk;
    params.len = ring_buf_peek(tx_buf, chunk, len);

    err = bt_gatt_indicate(conn, &params);
    if (err < 0) {
        // No callback follows a refused send
        zmk_rpc_tx_op_release(&tx_op);
        return err == -EBUSY ? -EIO : err;
    }

    // Take the bytes only now, so a refused send does not count as a part of the message
    ring_buf_get(tx_buf, NULL, params.len);

    // Keep the operation busy after a timeout, since the confirmation can still arrive
    return zmk_rpc_tx_op_wait(&tx_op, K_MSEC(CONFIG_ZMK_STUDIO_TRANSPORT_TX_TIMEOUT_MS));
}

static void *gatt_tx_user_data(void) {
    struct bt_conn *conn = zmk_ble_active_profile_conn();
    if (conn) {
        bt_conn_unref(conn);
    }

    // Only compared with later, never used as a connection
    return conn;
}

static int gatt_tx_notify(struct ring_buf *tx_buf, size_t added, bool msg_done, void *user_data) {
    struct bt_conn *conn = zmk_ble_active_profile_conn();
    if (!conn) {
        return -ENOTCONN;
    }

    int err = 0;
    if (conn != user_data) {
        LOG_WRN("The client changed, dropping the rest of the message");
        err = -ENOTCONN;
        goto exit;
    }

    uint16_t mtu = bt_gatt_get_mtu(conn);
    if (mtu <= 3) {
        err = -ENOTCONN;
        goto exit;
    }

    size_t chunk_size = MIN(mtu - 3, TX_CHUNK_MAX);
    size_t left;
    while ((left = ring_buf_size_get(tx_buf)) >= chunk_size || (msg_done && left > 0)) {
        err = send_chunk(conn, tx_buf, MIN(left, chunk_size));
        if (err < 0) {
            LOG_WRN("Failed to send a part of a message %d", err);
            goto exit;
        }
    }

exit:
    bt_conn_unref(conn);
    return err;
}

ZMK_RPC_TRANSPORT(gatt, ZMK_TRANSPORT_BLE, gatt_start_rx, gatt_stop_rx, gatt_tx_user_data,
                  gatt_tx_notify, NULL);

static int gatt_rpc_listener(const zmk_event_t *eh) {
    zmk_rpc_client_connected(ZMK_TRANSPORT_BLE);

#if IS_ENABLED(CONFIG_ZMK_STUDIO_LOCK_ON_DISCONNECT)
    struct bt_conn *conn = zmk_ble_active_profile_conn();

    if (!conn) {
        zmk_studio_core_lock();
    } else {
        bt_conn_unref(conn);
    }
#endif

    return 0;
}

ZMK_LISTENER(gatt_rpc_listener, gatt_rpc_listener);
ZMK_SUBSCRIPTION(gatt_rpc_listener, zmk_ble_active_profile_changed);
