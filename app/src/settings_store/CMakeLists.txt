# Copyright (c) 2026 The ZMK Contributors
# SPDX-License-Identifier: MIT

zephyr_linker_sources(SECTIONS ../../include/linker/zmk-settings-features.ld)

target_sources(app PRIVATE store.c)
target_sources(app PRIVATE apply.c)
target_sources(app PRIVATE flash_guard.c)
target_sources(app PRIVATE legacy_cleanup.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_TRANSPORT_TEST app PRIVATE test_store.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_TRANSPORT_TEST app PRIVATE test_flash_cut.c)
