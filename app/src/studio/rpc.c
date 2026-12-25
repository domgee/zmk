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
#include <zmk/studio/core.h>
#include <zmk/studio/rpc.h>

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

void zmk_rpc_rx_notify(void) { k_sem_give(&rpc_wake_sem); }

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

static bool rpc_tx_buffer_write(pb_ostream_t *stream, const uint8_t *buf, size_t count) {
    void *user_data = stream->state;
    size_t written = 0;

    bool escape_byte_already_written = false;
    do {
        uint32_t write_idx = 0;

        uint8_t *write_buf;
        uint32_t claim_len = ring_buf_put_claim(&rpc_tx_buf, &write_buf, count - written);

        if (claim_len == 0) {
            continue;
        }

        int escapes_written = 0;
        for (int i = 0; i < claim_len && write_idx < claim_len; i++) {
            uint8_t b = buf[written + i];
            switch (b) {
            case FRAMING_EOF:
            case FRAMING_ESC:
            case FRAMING_SOF:
                // Care to be taken. We may need to write the escape byte,
                // but that's the last available spot for this claim, so we track
                // if the escape has already been written in the previous iteration
                // of our loop.
                if (!escape_byte_already_written) {
                    escapes_written++;
                    write_buf[write_idx++] = FRAMING_ESC;
                    escape_byte_already_written = true;
                    if (write_idx >= claim_len) {
                        LOG_WRN("Skipping on, no room to write escape and real byte");
                        continue;
                    }
                }
            default:
                write_buf[write_idx++] = b;
                escape_byte_already_written = false;
                break;
            }
        }

        ring_buf_put_finish(&rpc_tx_buf, write_idx);

        written += (write_idx - escapes_written);

        selected_transport->tx_notify(&rpc_tx_buf, write_idx, false, user_data);
    } while (written < count);

    return true;
}

static pb_ostream_t pb_ostream_for_tx_buf(void *user_data) {
    pb_ostream_t stream = {&rpc_tx_buffer_write, (void *)user_data, SIZE_MAX, 0};
    return stream;
}

static int send_response(const zmk_studio_Response *resp) {
    if (!selected_transport) {
        return 0;
    }

    void *user_data = selected_transport->tx_user_data ? selected_transport->tx_user_data() : NULL;

    pb_ostream_t stream = pb_ostream_for_tx_buf(user_data);

    uint8_t framing_byte = FRAMING_SOF;
    ring_buf_put(&rpc_tx_buf, &framing_byte, 1);

    selected_transport->tx_notify(&rpc_tx_buf, 1, false, user_data);

    /* Now we are ready to encode the message! */
    bool status = pb_encode(&stream, &zmk_studio_Response_msg, resp);

    if (!status) {
#if !IS_ENABLED(CONFIG_NANOPB_NO_ERRMSG)
        LOG_ERR("Failed to encode the message %s", stream.errmsg);
#endif // !IS_ENABLED(CONFIG_NANOPB_NO_ERRMSG)
        return -EINVAL;
    }

    framing_byte = FRAMING_EOF;
    ring_buf_put(&rpc_tx_buf, &framing_byte, 1);

    selected_transport->tx_notify(&rpc_tx_buf, 1, true, user_data);

    return 0;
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

    k_sem_give(&rpc_wake_sem);
}

static void send_pending_notifications(void) {
    for (int kind = 0; kind < NOTIFICATION_KIND_COUNT; kind++) {
        zmk_studio_Response resp = zmk_studio_Response_init_zero;
        resp.which_type = zmk_studio_Response_notification_tag;
        bool pending = false;

        K_SPINLOCK(&notifications_lock) {
            pending = notification_pending[kind];
            notification_pending[kind] = false;
            resp.type.notification = notifications[kind];
        }

        if (!pending) {
            continue;
        }

        int err = send_response(&resp);
        if (err < 0) {
            LOG_WRN("Failed to send a notification %d", err);
        }
    }
}

static void answer_request(void) {
#if IS_ENABLED(CONFIG_THREAD_ANALYZER)
    thread_analyzer_print();
#endif // IS_ENABLED(CONFIG_THREAD_ANALYZER)
    zmk_studio_Response resp = answer_frame();

    int err = send_response(&resp);
#if IS_ENABLED(CONFIG_THREAD_ANALYZER)
    thread_analyzer_print();
#endif // IS_ENABLED(CONFIG_THREAD_ANALYZER)
    if (err < 0) {
        LOG_ERR("Failed to send the RPC response %d", err);
    }
}

static void rpc_main(void) {
    for (;;) {
        k_sem_take(&rpc_wake_sem, K_FOREVER);

        bool received;
        do {
            // Switch only between frames, so a frame never moves to another transport
            if (atomic_clear(&transport_changed)) {
                refresh_selected_transport();
            }

            send_pending_notifications();

            received = receive_frame();
            if (received) {
                answer_request();
            }
        } while (received);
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
    k_sem_give(&rpc_wake_sem);

#if IS_ENABLED(CONFIG_ZMK_STUDIO_LOCK_ON_DISCONNECT)
    zmk_studio_core_lock();
#endif
}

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
