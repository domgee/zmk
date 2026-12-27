/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include "msg_framing.h"

#include <pb_encode.h>
#include <pb_decode.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/debug/thread_analyzer.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/settings_store.h>
#include <zmk/studio/core.h>
#include <zmk/studio/rpc.h>

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
#include <zmk/led_display.h>
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)

ZMK_EVENT_IMPL(zmk_studio_rpc_notification);

static struct zmk_rpc_subsystem *find_subsystem_for_choice(uint8_t choice) {
    STRUCT_SECTION_FOREACH(zmk_rpc_subsystem, sub) {
        if (sub->subsystem_choice == choice) {
            return sub;
        }
    }

    return NULL;
}

zmk_studio_Response zmk_rpc_subsystem_delegate_to_subs(const struct zmk_rpc_subsystem *subsys,
                                                       const zmk_studio_Request *req,
                                                       uint8_t which_req) {
    LOG_DBG("Got subsystem func for %d", subsys->subsystem_choice);

    for (int i = subsys->handlers_start_index; i <= subsys->handlers_end_index; i++) {
        struct zmk_rpc_subsystem_handler *sub_handler;
        STRUCT_SECTION_GET(zmk_rpc_subsystem_handler, i, &sub_handler);
        if (sub_handler->request_choice == which_req) {
            if (sub_handler->security == ZMK_STUDIO_RPC_HANDLER_SECURED &&
                zmk_studio_core_get_lock_state() != ZMK_STUDIO_CORE_LOCK_STATE_UNLOCKED) {
                return ZMK_RPC_RESPONSE(meta, simple_error,
                                        zmk_meta_ErrorConditions_UNLOCK_REQUIRED);
            }
            return sub_handler->func(req);
        }
    }
    LOG_ERR("No handler func found for %d", which_req);
    return ZMK_RPC_RESPONSE(meta, simple_error, zmk_meta_ErrorConditions_RPC_NOT_FOUND);
}

static zmk_studio_Response handle_request(const zmk_studio_Request *req) {
    zmk_studio_core_reschedule_lock_timeout();
    struct zmk_rpc_subsystem *sub = find_subsystem_for_choice(req->which_subsystem);
    zmk_studio_Response resp;
    if (sub) {
        resp = sub->func(sub, req);
    } else {
        LOG_WRN("No subsystem found for choice %d", req->which_subsystem);
        resp = ZMK_RPC_SIMPLE_ERR(RPC_NOT_FOUND);
    }

    resp.type.request_response.request_id = req->request_id;

    return resp;
}

RING_BUF_DECLARE(rpc_rx_buf, CONFIG_ZMK_STUDIO_RPC_RX_BUF_SIZE);

// Wakes the RPC thread for received bytes, a pending notification or a changed transport
static K_SEM_DEFINE(rpc_wake_sem, 0, 1);

#ifndef zmk_studio_Request_size
#error "The size of the largest request is unknown. Give every request field a maximum size."
#endif

// Every byte of a request may need an escape byte
BUILD_ASSERT(2 * zmk_studio_Request_size + 2 <= CONFIG_ZMK_STUDIO_RPC_RX_BUF_SIZE,
             "CONFIG_ZMK_STUDIO_RPC_RX_BUF_SIZE is too small for the largest request");

static enum studio_framing_state rpc_framing_state;

static uint8_t req_buf[zmk_studio_Request_size];
static size_t req_len;
static bool req_too_long;

// Only used on the RPC thread once it runs
static struct zmk_rpc_transport *selected_transport;

static atomic_t wanted_transport;
static atomic_t transport_changed;

struct ring_buf *zmk_rpc_get_rx_buf(void) { return &rpc_rx_buf; }

void zmk_rpc_wake(void) { k_sem_give(&rpc_wake_sem); }

void zmk_rpc_rx_notify(void) { zmk_rpc_wake(); }

/**
 * @retval true if the byte ended a frame.
 */
static bool process_rx_byte(uint8_t b) {
    if (studio_framing_process_byte(&rpc_framing_state, b)) {
        if (req_len < sizeof(req_buf)) {
            req_buf[req_len++] = b;
        } else {
            req_too_long = true;
        }

        return false;
    }

    if (rpc_framing_state == FRAMING_STATE_AWAITING_DATA) {
        // Start over, also when a start byte cuts off an unfinished frame
        req_len = 0;
        req_too_long = false;
    }

    if (rpc_framing_state != FRAMING_STATE_EOF) {
        return false;
    }

    rpc_framing_state = FRAMING_STATE_IDLE;

    return true;
}

/**
 * @brief Take bytes out of the RX buffer up to the end of a frame.
 * @retval true if a complete frame was received.
 */
static bool receive_frame(void) {
    uint8_t *buffer;
    uint32_t len;

    while ((len = ring_buf_get_claim(&rpc_rx_buf, &buffer, CONFIG_ZMK_STUDIO_RPC_RX_BUF_SIZE)) >
           0) {
        uint32_t used = 0;
        bool complete = false;
        while (used < len && !complete) {
            complete = process_rx_byte(buffer[used++]);
        }

        ring_buf_get_finish(&rpc_rx_buf, used);

        if (complete) {
            return true;
        }
    }

    return false;
}

RING_BUF_DECLARE(rpc_tx_buf, CONFIG_ZMK_STUDIO_RPC_TX_BUF_SIZE);

struct ring_buf *zmk_rpc_get_tx_buf(void) { return &rpc_tx_buf; }

// State of the frame being sent, only used on the RPC thread
static void *tx_user_data;
static size_t tx_added;
static bool tx_moved;
static int tx_err;

// The client of the frame being sent, also read by the callbacks of the transports
static enum zmk_transport tx_transport;
static atomic_t tx_client;

#define TRANSPORT_COUNT (ZMK_TRANSPORT_BLE + 1)

// Counts the clients of each transport, so a frame knows whether its client is still there
static atomic_t clients[TRANSPORT_COUNT];

// The client whose last frame was cut off, only used on the RPC thread
static struct {
    bool is_set;
    atomic_val_t client;
} cut_frames[TRANSPORT_COUNT];

// The client whose request is being answered, only used on the RPC thread
static struct {
    enum zmk_transport transport;
    atomic_val_t client;
} request_client;

void zmk_rpc_client_connected(enum zmk_transport transport) {
    atomic_inc(&clients[transport]);

#if IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
    // The client that is gone may have left a preview on the LEDs
    zmk_led_display_preview_client_changed();
#endif // IS_ENABLED(CONFIG_ZMK_LED_COLORS_CENTRAL)
}

uint32_t zmk_rpc_get_request_client(enum zmk_transport *transport) {
    *transport = request_client.transport;

    return request_client.client;
}

bool zmk_rpc_is_client_connected(enum zmk_transport transport, uint32_t client) {
    return (uint32_t)atomic_get(&clients[transport]) == client;
}

bool zmk_rpc_is_tx_client_connected(void) {
    return atomic_get(&clients[tx_transport]) == atomic_get(&tx_client);
}

static bool is_last_frame_cut(void) {
    return cut_frames[tx_transport].is_set &&
           cut_frames[tx_transport].client == atomic_get(&tx_client);
}

static bool tx_flush(bool msg_done) {
    // Do not send the rest of a frame to another client
    if (!zmk_rpc_is_tx_client_connected()) {
        tx_err = -ENOTCONN;
        return false;
    }

    uint32_t queued = ring_buf_size_get(&rpc_tx_buf);
    int err = selected_transport->tx_notify(&rpc_tx_buf, tx_added, msg_done, tx_user_data);
    tx_moved = tx_moved || ring_buf_size_get(&rpc_tx_buf) < queued;

    if (err >= 0 && !msg_done && ring_buf_space_get(&rpc_tx_buf) == 0) {
        err = -ENOSPC;
    }

    tx_added = 0;
    tx_err = MIN(err, 0);

    return tx_err == 0;
}

static bool tx_write(const uint8_t *buf, size_t len) {
    // An encode callback can go on after a failed write
    if (tx_err < 0) {
        return false;
    }

    while (len > 0) {
        uint32_t written = ring_buf_put(&rpc_tx_buf, buf, len);
        buf += written;
        len -= written;
        tx_added += written;

        if (len > 0 && !tx_flush(false)) {
            return false;
        }
    }

    return true;
}

static bool tx_write_byte(uint8_t b) { return tx_write(&b, 1); }

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
static size_t test_encode_limit = SIZE_MAX;

void zmk_rpc_test_fail_encode(size_t limit) { test_encode_limit = limit; }
#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

static bool rpc_tx_buffer_write(pb_ostream_t *stream, const uint8_t *buf, size_t count) {
    size_t start = 0;

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
    if (stream->bytes_written + count > test_encode_limit) {
        test_encode_limit = SIZE_MAX;
        return false;
    }
#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

    for (size_t i = 0; i < count; i++) {
        switch (buf[i]) {
        case FRAMING_SOF:
        case FRAMING_ESC:
        case FRAMING_EOF:
            if (!tx_write(&buf[start], i - start) || !tx_write_byte(FRAMING_ESC)) {
                return false;
            }
            start = i;
            break;
        default:
            break;
        }
    }

    return tx_write(&buf[start], count - start);
}

static bool send_frame(const zmk_studio_Response *resp) {
    pb_ostream_t stream = {&rpc_tx_buffer_write, NULL, SIZE_MAX, 0};

    // End an escape that the cut may have left open. Send this byte only after a cut, since the
    // official app stops reading at a start byte inside a frame.
    if (is_last_frame_cut() && !tx_write_byte(FRAMING_SOF)) {
        return false;
    }

    if (!tx_write_byte(FRAMING_SOF)) {
        return false;
    }

    if (!pb_encode(&stream, &zmk_studio_Response_msg, resp)) {
#if !IS_ENABLED(CONFIG_NANOPB_NO_ERRMSG)
        LOG_ERR("Failed to encode the message %s", stream.errmsg);
#endif // !IS_ENABLED(CONFIG_NANOPB_NO_ERRMSG)
        return false;
    }

    return tx_write_byte(FRAMING_EOF) && tx_flush(true);
}

// Keep the error message out of the stack frame that sends every response
static __attribute__((noinline)) bool send_encode_error(uint32_t request_id) {
    zmk_studio_Response error = ZMK_RPC_SIMPLE_ERR(MSG_ENCODE_FAILED);
    error.type.request_response.request_id = request_id;

    return send_frame(&error);
}

static int send_response(const zmk_studio_Response *resp) {
    if (!selected_transport) {
        return 0;
    }

    tx_transport = selected_transport->transport;
    atomic_set(&tx_client, atomic_get(&clients[tx_transport]));
    tx_user_data = selected_transport->tx_user_data ? selected_transport->tx_user_data() : NULL;
    tx_added = 0;
    tx_moved = false;
    tx_err = 0;

    bool sent = send_frame(resp);

    if (!sent && tx_err == 0 && resp->which_type == zmk_studio_Response_request_response_tag) {
        // The transport works, so tell the client to stop waiting. The start byte of this frame
        // makes the client drop the unfinished one.
        sent = send_encode_error(resp->type.request_response.request_id);
    }

    if (sent) {
        cut_frames[tx_transport].is_set = false;
        return 0;
    }

    if (selected_transport->tx_stop) {
        selected_transport->tx_stop();
    }

    ring_buf_reset(&rpc_tx_buf);

    // A client that got nothing of the frame needs no extra start byte. Keep an older cut, since
    // the next frame still has to end it.
    if (tx_moved && tx_err != -ENOTCONN) {
        cut_frames[tx_transport].is_set = true;
        cut_frames[tx_transport].client = atomic_get(&tx_client);
    }

    return tx_err < 0 ? tx_err : -EINVAL;
}

static zmk_studio_Response answer_frame(void) {
    zmk_studio_Request req = zmk_studio_Request_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(req_buf, req_len);

    if (req_too_long || !pb_decode(&stream, &zmk_studio_Request_msg, &req)) {
        LOG_WRN("Failed to decode a request of %d bytes", req_len);
        return ZMK_RPC_SIMPLE_ERR(MSG_DECODE_FAILED);
    }

    return handle_request(&req);
}

static void refresh_selected_transport(void) {
    enum zmk_transport transport = atomic_get(&wanted_transport);

    if (selected_transport && selected_transport->transport == transport) {
        return;
    }

    if (selected_transport) {
        if (selected_transport->rx_stop) {
            selected_transport->rx_stop();
        }

        selected_transport = NULL;

        // Drop the old client's bytes so its request is not answered to the new client
        ring_buf_reset(&rpc_rx_buf);
        rpc_framing_state = FRAMING_STATE_IDLE;
    }

    STRUCT_SECTION_FOREACH(zmk_rpc_transport, t) {
        if (t->transport == transport) {
            selected_transport = t;
            if (selected_transport->rx_start) {
                selected_transport->rx_start();
            }
            break;
        }
    }

    if (!selected_transport) {
        LOG_WRN("Failed to select a transport!");
    }
}

enum notification_kind {
    NOTIFICATION_LOCK_STATE,
    NOTIFICATION_UNSAVED_CHANGES,
    NOTIFICATION_OTHER,
    NOTIFICATION_KIND_COUNT,
};

// Keep only the latest value of each kind, so the client ends with the current state and nothing
// fills up while a client is slow
static struct k_spinlock notifications_lock;
static zmk_studio_Notification notifications[NOTIFICATION_KIND_COUNT];
static bool notification_pending[NOTIFICATION_KIND_COUNT];

static enum notification_kind get_notification_kind(const zmk_studio_Notification *n) {
    if (n->which_subsystem == zmk_studio_Notification_core_tag &&
        n->subsystem.core.which_notification_type == zmk_core_Notification_lock_state_changed_tag) {
        return NOTIFICATION_LOCK_STATE;
    }

    if (n->which_subsystem == zmk_studio_Notification_keymap_tag &&
        n->subsystem.keymap.which_notification_type ==
            zmk_keymap_Notification_unsaved_changes_status_changed_tag) {
        return NOTIFICATION_UNSAVED_CHANGES;
    }

    return NOTIFICATION_OTHER;
}

static void store_notification(const zmk_studio_Notification *n) {
    enum notification_kind kind = get_notification_kind(n);

    K_SPINLOCK(&notifications_lock) {
        notifications[kind] = *n;
        notification_pending[kind] = true;
    }

    zmk_rpc_wake();
}

/**
 * @brief Send one pending notification.
 * @retval true if there may be more to send.
 */
static __attribute__((noinline)) bool send_next_notification(void) {
    zmk_studio_Response resp = zmk_studio_Response_init_zero;
    resp.which_type = zmk_studio_Response_notification_tag;
    int kind = 0;

    K_SPINLOCK(&notifications_lock) {
        while (kind < NOTIFICATION_KIND_COUNT && !notification_pending[kind]) {
            kind++;
        }

        if (kind < NOTIFICATION_KIND_COUNT) {
            notification_pending[kind] = false;
            resp.type.notification = notifications[kind];
        }
    }

    if (kind == NOTIFICATION_KIND_COUNT) {
        return false;
    }

    int err = send_response(&resp);
    if (err == -EBUSY) {
        // Try again when the earlier send is released, which wakes this thread. The slot holds the
        // latest value, also when it changed meanwhile.
        K_SPINLOCK(&notifications_lock) { notification_pending[kind] = true; }

        return false;
    }

    if (err < 0) {
        LOG_WRN("Failed to send a notification %d", err);
    }

    return true;
}

// Only used on the RPC thread
static zmk_rpc_after_response_func after_response;

void zmk_rpc_after_response(zmk_rpc_after_response_func func) { after_response = func; }

static __attribute__((noinline)) void answer_request(void) {
#if IS_ENABLED(CONFIG_THREAD_ANALYZER)
    thread_analyzer_print();
#endif // IS_ENABLED(CONFIG_THREAD_ANALYZER)
    // Take the client before the request is handled, so what the request starts can end with it
    if (selected_transport) {
        request_client.transport = selected_transport->transport;
        request_client.client = atomic_get(&clients[request_client.transport]);
    }

    // Hold the store until the response is sent, since it is encoded from the live settings
    zmk_settings_store_lock();
    zmk_studio_Response resp = answer_frame();

    int err = send_response(&resp);
    zmk_settings_store_unlock();
#if IS_ENABLED(CONFIG_THREAD_ANALYZER)
    thread_analyzer_print();
#endif // IS_ENABLED(CONFIG_THREAD_ANALYZER)
    if (err < 0) {
        LOG_ERR("Failed to send the RPC response %d", err);
    }

    zmk_rpc_after_response_func func = after_response;
    after_response = NULL;
    if (func) {
        func(err >= 0);
    }
}

/**
 * @brief Send or answer one message.
 * @retval false if there is nothing left to do until the next wake up.
 */
static bool process_next(void) {
    // Check before every message, so a frame never moves to another transport and no message goes
    // to the old one
    if (atomic_clear(&transport_changed)) {
        refresh_selected_transport();
    }

    if (send_next_notification()) {
        return true;
    }

    if (receive_frame()) {
        answer_request();
        return true;
    }

    return false;
}

static void rpc_main(void) {
    for (;;) {
        k_sem_take(&rpc_wake_sem, K_FOREVER);

        while (process_next()) {
        }
    }
}

K_THREAD_DEFINE(studio_rpc_thread, CONFIG_ZMK_STUDIO_RPC_THREAD_STACK_SIZE, rpc_main, NULL, NULL,
                NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);

static int zmk_rpc_init(void) {
    int prev_choice = -1;
    struct zmk_rpc_subsystem *prev_sub = NULL;
    int i = 0;

    STRUCT_SECTION_FOREACH(zmk_rpc_subsystem_handler, handler) {
        struct zmk_rpc_subsystem *sub = find_subsystem_for_choice(handler->subsystem_choice);

        __ASSERT(sub != NULL, "RPC Handler for unknown subsystem choice %d",
                 handler->subsystem_choice);

        if (prev_choice < 0) {
            sub->handlers_start_index = i;
        } else if ((prev_choice != handler->subsystem_choice) && prev_sub) {
            prev_sub->handlers_end_index = i - 1;
            sub->handlers_start_index = i;
        }

        prev_choice = handler->subsystem_choice;
        prev_sub = sub;
        i++;
    }

    if (prev_sub) {
        prev_sub->handlers_end_index = i - 1;
    }

    atomic_set(&wanted_transport, zmk_endpoints_selected().transport);
    refresh_selected_transport();

    return 0;
}

SYS_INIT(zmk_rpc_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

static void change_transport(enum zmk_transport transport) {
    if (atomic_set(&wanted_transport, transport) == transport) {
        return;
    }

    atomic_set(&transport_changed, 1);

#if IS_ENABLED(CONFIG_ZMK_STUDIO_LOCK_ON_DISCONNECT)
    zmk_studio_core_lock();
#endif

    zmk_rpc_wake();
}

#if IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)
void zmk_rpc_test_force_transport(enum zmk_transport transport) { change_transport(transport); }
#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_TRANSPORT_TEST)

static int studio_rpc_listener_cb(const zmk_event_t *eh) {
    struct zmk_endpoint_changed *ep_changed = as_zmk_endpoint_changed(eh);
    if (ep_changed) {
        change_transport(ep_changed->endpoint.transport);
        return ZMK_EV_EVENT_BUBBLE;
    }

    struct zmk_studio_rpc_notification *rpc_notify = as_zmk_studio_rpc_notification(eh);
    if (rpc_notify) {
        store_notification(&rpc_notify->notification);
        return ZMK_EV_EVENT_BUBBLE;
    }

    zmk_studio_Notification n = zmk_studio_Notification_init_zero;
    STRUCT_SECTION_FOREACH(zmk_rpc_event_mapper, mapper) {
        int ret = mapper->func(eh, &n);
        if (ret >= 0) {
            raise_zmk_studio_rpc_notification(
                (struct zmk_studio_rpc_notification){.notification = n});
            break;
        }
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(studio_rpc, studio_rpc_listener_cb);
ZMK_SUBSCRIPTION(studio_rpc, zmk_endpoint_changed);
ZMK_SUBSCRIPTION(studio_rpc, zmk_studio_rpc_notification);
