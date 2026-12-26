/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_combos) || IS_ENABLED(CONFIG_ZMK_COMBO_RUNTIME)

/**
 * @brief Settle the keys that wait for a combo, as their timeout would. Runs on the key thread.
 *
 * @retval -EBUSY if keys are still pending.
 */
int zmk_combo_drain_pending(void);

#else

// Without combos no key ever waits
static inline int zmk_combo_drain_pending(void) { return 0; }

#endif
