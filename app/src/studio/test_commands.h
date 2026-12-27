/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdint.h>

#define TEST_COMMAND_MAX_ARGS 5

// Named after the tokens of the devicetree strings, see zmk,studio-rpc-test.yaml
enum test_command {
    COMMAND_receive_frame,
    COMMAND_set_tx_mode,
    COMMAND_complete_tx,
    COMMAND_force_transport,
    COMMAND_connect_client,
    COMMAND_set_ble_subscribed,
    COMMAND_notify_unsaved,
    COMMAND_fail_encode,
    COMMAND_set_uart,
    COMMAND_set_uart_host,
    COMMAND_log_uart,
    COMMAND_set_split_cable,
    COMMAND_send_split_key,
    COMMAND_send_split_header,
    COMMAND_send_split_event,
    COMMAND_bounce_split_cable,
    COMMAND_log_split,
    COMMAND_log_leds,
    COMMAND_set_led_display,
    COMMAND_put_underglow_state,
    COMMAND_fail_led_bus,
    COMMAND_block_sleep,
    COMMAND_set_battery,
    COMMAND_send_split_battery,
    COMMAND_set_fallback_peripheral,
    COMMAND_bounce_fallback_peripheral,
    COMMAND_send_fallback_key,
    COMMAND_delay_led_preview,
    COMMAND_set_split_right,
    COMMAND_lose_split_led,
    COMMAND_set_split_right_room,
    COMMAND_restart_split_right,
    COMMAND_send_split_led_status,
    COMMAND_set_led_generation,
    COMMAND_receive_led_part,
    COMMAND_receive_led_state,
    COMMAND_send_right_rgb,
    COMMAND_led_link_ble,
    COMMAND_exit,

    // Commands for the settings store
    COMMAND_log_store,
    COMMAND_reload_store,
    COMMAND_cut_flash,
    COMMAND_clear_flash_cut,
    COMMAND_fail_store_op,
    COMMAND_change_record,
    COMMAND_change_marker,
    COMMAND_put_intent,
    COMMAND_fill_store,
    COMMAND_set_raw_binding,
    COMMAND_set_raw_combo_output,
    COMMAND_put_legacy_settings,
    COMMAND_erase_stock_settings,
    COMMAND_erase_store,
    COMMAND_garble_store,
    COMMAND_cut_matrix,
    COMMAND_fail_matrix,
    COMMAND_fail_flash_matrix,
    COMMAND_damage_entry,
    COMMAND_log_record,
    COMMAND_log_flash_calls,
    COMMAND_fail_flash,
    COMMAND_fill_stock,
    COMMAND_age_stock,
    COMMAND_fail_stock_matrix,
    COMMAND_age_store,
};

/**
 * @brief Get the number of this boot in a test with several boots.
 */
uint32_t zmk_studio_test_get_boot(void);

/**
 * @brief Let the next request for an LED preview wait this long for the key thread, after it took
 *        its client.
 */
void zmk_studio_test_delay_led_preview(uint32_t ms);

/**
 * @brief Run a command for the settings store on a thread with the priority of the RPC thread.
 */
void zmk_settings_store_test_run(enum test_command command, const uint32_t *args);
