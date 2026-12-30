/*
 * Copyright (c) 2026 Tofu SenseCAP Watcher Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"
#include "muse_state.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    lv_obj_t *face;
    int width;
    int height;
    bool round;
    bool has_audio;
    lv_event_cb_t on_volume_swipe;
} muse_charm_cfg_t;

/* Build the Charm-like pastel face with Tofu front and center. */
void muse_charm_ui_build(const muse_charm_cfg_t *cfg);

/* Update Tofu animations, pastel state aura, status pill, captions, and pills. */
void muse_charm_ui_tick(muse_mode_t mode, float now_s, float level, float happy,
                        bool in_call, bool working, const char *caption,
                        const char *review_pos, bool wifi_ok, int battery_pct,
                        bool usb_power, bool charging, bool speaker_on,
                        bool paired, const char *ble_name,
                        int wifi_ping_ms, int wifi_rssi);

/* Trigger Tofu's cute tap bounce & heart pop. */
void muse_charm_ui_pet(float now_s);

/* Apply light/dark Charm palette refresh when theme changes. */
void muse_charm_ui_apply_theme(bool dark);

/* Return the Charm caption card's safe text width/lines for reply paging. */
int muse_charm_ui_caption_width(void);
const lv_font_t *muse_charm_ui_caption_font(void);

#ifdef __cplusplus
}
#endif
