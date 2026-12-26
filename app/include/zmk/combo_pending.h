/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>

// The most key presses that zmk_combo_peek looks at
#define ZMK_COMBO_PEEK_MAX_KEYS                                                                    \
    COND_CODE_1(IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME), (CONFIG_ZMK_COMBO_RUNTIME_MAX_KEYS), (8))

struct zmk_combo_peek_key {
    int32_t position;
    int64_t timestamp;
};

struct zmk_combo_peek_result {
    // Presses at the start that form the longest complete combo so far, 0 for none
    uint8_t complete_len;
    // Whether a combo can still take another key
    bool pending;
    // End of the window of the last combo that is still possible
    int64_t expires_at;
};

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_combos) || IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

/**
 * @brief Settle the keys that wait for a combo, as their timeout would. Runs on the key thread.
 *
 * @retval -EBUSY if keys are still pending.
 */
int zmk_combo_drain_pending(void);

/**
 * @brief Get what the combos would do with key presses that did not reach them yet, in the order
 *        of the presses, without changing anything. Runs on the key thread.
 *
 * @param typed_at Time of a key that is typed in front of these presses, for the idle requirement
 *                 of a combo. INT64_MIN for none.
 */
void zmk_combo_peek(const struct zmk_combo_peek_key *keys, uint8_t count, int64_t typed_at,
                    struct zmk_combo_peek_result *result);

#else

// Without combos no key ever waits
static inline int zmk_combo_drain_pending(void) { return 0; }

// Without combos every press is a key of its own
static inline void zmk_combo_peek(const struct zmk_combo_peek_key *keys, uint8_t count,
                                  int64_t typed_at, struct zmk_combo_peek_result *result) {
    *result = (struct zmk_combo_peek_result){0};
}

#endif
