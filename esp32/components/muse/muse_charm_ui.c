/*
 * Copyright (c) 2026 Tofu SenseCAP Watcher Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "muse_charm_ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

#include "sdkconfig.h"
#include "muse_board.h"
#include "muse_input.h"
#include "muse_latest_reply.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_text.h"
#include "muse_voice.h"
#if CONFIG_MUSE_TOFU_AVATAR
#include "muse_tofu_sprites.h"
#endif

/* Soft Charm pastel palettes (Light cream-blush default + soft Dark plum). */
typedef struct {
    uint32_t bg;
    uint32_t pill_bg;
    uint32_t pill_border;
    uint32_t btn_bg;
    uint32_t btn_pressed;
    uint32_t text;
    uint32_t text_dim;
    uint32_t aura_idle;
    uint32_t aura_listen;
    uint32_t aura_think;
    uint32_t aura_speak;
    uint32_t aura_err;
    uint32_t ring_bg;
    uint32_t ring_idle;
    uint32_t ring_listen;
    uint32_t ring_think;
    uint32_t ring_speak;
    uint32_t ring_err;
    uint32_t call_idle_bg;
    uint32_t call_idle_fg;
    uint32_t call_live_bg;
    uint32_t call_live_fg;
    uint32_t mute_off_bg;
    uint32_t mute_off_fg;
} charm_palette_t;

static const charm_palette_t PAL_LIGHT = {
    .bg           = 0xFFF5EE,   /* warm milk cream */
    .pill_bg      = 0xFFFFFF,
    .pill_border  = 0xF2D8E0,
    .btn_bg       = 0xFFFFFF,
    .btn_pressed  = 0xFDE4EC,
    .text         = 0x3D2C3E,   /* warm plum-charcoal */
    .text_dim     = 0x8F7688,
    .aura_idle    = 0xFFE5DC,   /* soft peach blush */
    .aura_listen  = 0xD8EEFF,   /* soft sky blue */
    .aura_think   = 0xECE0FF,   /* soft lavender */
    .aura_speak   = 0xD8F5E8,   /* soft mint cream */
    .aura_err     = 0xFFDCE0,   /* soft rose */
    .ring_bg      = 0xF7E4EA,
    .ring_idle    = 0xF49DB4,   /* sakura pink */
    .ring_listen  = 0x62B6FF,
    .ring_think   = 0xB388FF,
    .ring_speak   = 0x4BD4A0,
    .ring_err     = 0xF46B7A,
    .call_idle_bg = 0xFFE6EE,
    .call_idle_fg = 0xD95980,
    .call_live_bg = 0xFF6B7B,
    .call_live_fg = 0xFFFFFF,
    .mute_off_bg  = 0xFFE2E6,
    .mute_off_fg  = 0xD6455D,
};

static const charm_palette_t PAL_DARK = {
    .bg           = 0x1D1726,   /* cozy plum night */
    .pill_bg      = 0x2B2238,
    .pill_border  = 0x453759,
    .btn_bg       = 0x2C233A,
    .btn_pressed  = 0x3E3152,
    .text         = 0xF9EFF4,
    .text_dim     = 0xB7A3BD,
    .aura_idle    = 0x33243B,
    .aura_listen  = 0x1D334C,
    .aura_think   = 0x32244D,
    .aura_speak   = 0x1E3A36,
    .aura_err     = 0x44222D,
    .ring_bg      = 0x2F253E,
    .ring_idle    = 0xE688A7,
    .ring_listen  = 0x64B8FF,
    .ring_think   = 0xBA8FFF,
    .ring_speak   = 0x5CE0AE,
    .ring_err     = 0xFF6F7E,
    .call_idle_bg = 0x3A273D,
    .call_idle_fg = 0xF49DB4,
    .call_live_bg = 0xE85568,
    .call_live_fg = 0xFFFFFF,
    .mute_off_bg  = 0x482530,
    .mute_off_fg  = 0xFF7D8C,
};

static const charm_palette_t *s_pal = &PAL_LIGHT;
static bool s_dark;
static int s_w, s_h;

static lv_obj_t *s_face;
static lv_obj_t *s_halo;
static lv_obj_t *s_aura;
static lv_obj_t *s_tofu;
static lv_obj_t *s_dots[3];
static lv_obj_t *s_top_pill;
static lv_obj_t *s_wifi_dot;
static lv_obj_t *s_status_lbl;
static lv_obj_t *s_batt_lbl;
static lv_obj_t *s_ping_lbl;
static char s_last_ping[40];
static lv_obj_t *s_call_btn, *s_call_lbl;
static lv_obj_t *s_flash_btn, *s_flash_overlay;
static bool s_flash_on;
static lv_obj_t *s_mute_btn, *s_mute_lbl;   /* speaker mute (right button) */
static lv_obj_t *s_mic_btn, *s_mic_lbl;     /* in-call mic mute pill */
static int s_last_mic_muted = -1;
static lv_obj_t *s_cap_card, *s_cap_lbl, *s_rev_lbl;

static int s_tofu_base_y;
static int s_aura_base_d;
static float s_pet_until;
static float s_pet_start;
static uint8_t s_pet_kind;
static float s_greet_start = -1.0f;
static muse_mode_t s_last_mode = (muse_mode_t)-1;
static bool s_last_in_call;
static bool s_last_speaker = true;
static int s_last_aura_d;
static int s_last_tofu_x, s_last_tofu_y;
static char s_last_caption[MUSE_CAPTION_MAX];
static char s_last_status[48];
static char s_last_batt[24];
static char s_last_rev[24];

#if CONFIG_MUSE_TOFU_AVATAR
/* Decoded-frame cache: idle/talk/shy/kiss cycle many frames, so an
 * LRU of 12 in PSRAM (~1.7MB, speed over RAM) avoids re-decoding RLE. */
#define TOFU_CACHE_SLOTS 12
static uint8_t *s_tofu_cache[TOFU_CACHE_SLOTS];
static int s_tofu_cache_id[TOFU_CACHE_SLOTS] = {-1, -1, -1, -1};
static uint8_t s_tofu_cache_age[TOFU_CACHE_SLOTS];
static lv_image_dsc_t s_tofu_dsc;
static int s_last_frame = -1;

static uint8_t *tofu_cache_slot(int id, bool *hit)
{
    int victim = 0;
    for (int i = 0; i < TOFU_CACHE_SLOTS; i++) {
        if (s_tofu_cache[i] && s_tofu_cache_id[i] == id) {
            s_tofu_cache_age[i] = 0;
            *hit = true;
            return s_tofu_cache[i];
        }
        if (s_tofu_cache_age[i] > s_tofu_cache_age[victim]) victim = i;
    }
    *hit = false;
    if (!s_tofu_cache[victim]) {
        size_t cap = (size_t)TOFU_SPRITE_MAX_W * (size_t)TOFU_SPRITE_MAX_H * 3u;
#ifdef ESP_PLATFORM
        s_tofu_cache[victim] = (uint8_t *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_tofu_cache[victim])
            s_tofu_cache[victim] = (uint8_t *)heap_caps_malloc(cap, MALLOC_CAP_8BIT);
#else
        s_tofu_cache[victim] = (uint8_t *)malloc(cap);
#endif
        if (!s_tofu_cache[victim]) return NULL;
    }
    for (int i = 0; i < TOFU_CACHE_SLOTS; i++) if (s_tofu_cache_age[i] < 250) s_tofu_cache_age[i]++;
    s_tofu_cache_age[victim] = 0;
    s_tofu_cache_id[victim] = id;
    return s_tofu_cache[victim];
}

static void set_tofu_frame(tofu_frame_id_t id)
{
    if (!s_tofu || (int)id == s_last_frame || id >= TOFU_FRAME_COUNT) return;
    bool cache_hit = false;
    uint8_t *buf = tofu_cache_slot((int)id, &cache_hit);
    if (!buf) return;

    const tofu_sprite_frame_t *f = &g_tofu_frames[id];
    uint32_t px_count = (uint32_t)f->w * (uint32_t)f->h;
    uint8_t *rgb_out = buf;
    uint8_t *a_out = buf + px_count * 2u;
    const uint8_t *pal = f->palette;
    const uint8_t *in = f->rle;
    uint32_t in_pos = 0;
    uint32_t out_px = 0;

    while (!cache_hit && in_pos < f->rle_size && out_px < px_count) {
        uint8_t ctrl = in[in_pos++];
        if (ctrl & 0x80u) {
            uint32_t count = (uint32_t)(ctrl & 0x7Fu) + 3u;
            if (in_pos >= f->rle_size) break;
            uint8_t idx = in[in_pos++];
            const uint8_t *e = &pal[(uint32_t)idx * 3u];
            uint8_t lo = e[0], hi = e[1], al = e[2];
            if (out_px + count > px_count) count = px_count - out_px;
            {
                uint16_t px = (uint16_t)lo | ((uint16_t)hi << 8);
                uint16_t *rgb16 = (uint16_t *)(rgb_out + out_px * 2u);
                for (uint32_t k = 0; k < count; k++) rgb16[k] = px;
                memset(a_out + out_px, al, count);
                out_px += count;
            }
        } else {
            uint32_t count = (uint32_t)ctrl + 1u;
            if (in_pos + count > f->rle_size) count = f->rle_size - in_pos;
            if (out_px + count > px_count) count = px_count - out_px;
            for (uint32_t k = 0; k < count; k++) {
                uint8_t idx = in[in_pos++];
                const uint8_t *e = &pal[(uint32_t)idx * 3u];
                uint32_t p = out_px++;
                rgb_out[p * 2u + 0u] = e[0];
                rgb_out[p * 2u + 1u] = e[1];
                a_out[p] = e[2];
            }
        }
    }

    s_tofu_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_tofu_dsc.header.cf = LV_COLOR_FORMAT_RGB565A8;
    s_tofu_dsc.header.flags = 0;
    s_tofu_dsc.header.w = f->w;
    s_tofu_dsc.header.h = f->h;
    s_tofu_dsc.header.stride = (uint32_t)f->w * 2u;
    s_tofu_dsc.data_size = px_count * 3u;
    s_tofu_dsc.data = buf;

    s_last_frame = (int)id;
    lv_image_set_src(s_tofu, &s_tofu_dsc);
    lv_obj_invalidate(s_tofu);
}

static tofu_frame_id_t select_tofu_frame(muse_mode_t mode, float now_s, float level,
                                         bool petting, bool greeting)
{
    if (petting) {
        /* Shy/kiss play through their Canva frames (smooth, no hop). */
        float dt = now_s - s_pet_start;
        int step = (int)(dt * 5.0f);
        if (s_pet_kind % 2u) {
            static const tofu_frame_id_t kiss[] = {TOFU_FRAME_KISS_0, TOFU_FRAME_KISS_1, TOFU_FRAME_KISS_2, TOFU_FRAME_KISS_1};
            return kiss[step < 0 ? 0 : step > 3 ? 3 : step];
        }
        static const tofu_frame_id_t shy[] = {TOFU_FRAME_SHY_0, TOFU_FRAME_SHY_1, TOFU_FRAME_SHY_2, TOFU_FRAME_SHY_3, TOFU_FRAME_SHY_2, TOFU_FRAME_SHY_1};
        return shy[step < 0 ? 0 : step > 5 ? 5 : step];
    }

    switch (mode) {
    case MUSE_MODE_LISTENING:
        if (level > 0.35f) return TOFU_FRAME_LISTEN_1;
        return (((int)(now_s * 1.4f)) & 1) ? TOFU_FRAME_LISTEN_1 : TOFU_FRAME_LISTEN_0;

    case MUSE_MODE_THINKING: {
        int step = ((int)(now_s * 1.3f)) % 3;
        return (step == 0) ? TOFU_FRAME_THINK_0
             : (step == 1) ? TOFU_FRAME_THINK_1
                           : TOFU_FRAME_THINK_2;
    }

    case MUSE_MODE_SPEAKING: {
        /* Live audio-level lip-sync only: a silent turn (paced text, no
         * sound) must not fake talking with fallback mouth motion. */
        float energy = level;
        if (energy >= 0.55f) return TOFU_FRAME_TALK_3;
        if (energy >= 0.34f) return TOFU_FRAME_TALK_2;
        if (energy >= 0.14f) return TOFU_FRAME_TALK_1;
        return TOFU_FRAME_TALK_0;
    }

    case MUSE_MODE_ERROR:
        return TOFU_FRAME_SLEEPY_0;

    default: {
        if (greeting) {
            float dt = now_s - s_greet_start;
            if (dt < 0.7f) {
                static const tofu_frame_id_t wake[] = {TOFU_FRAME_WAKE_0, TOFU_FRAME_WAKE_1, TOFU_FRAME_WAKE_2, TOFU_FRAME_WAKE_3};
                int wi = (int)(dt * 6.0f); return wake[wi > 3 ? 3 : wi];
            }
            {
                static const tofu_frame_id_t wave[] = {TOFU_FRAME_WAVE_0, TOFU_FRAME_WAVE_1, TOFU_FRAME_WAVE_2, TOFU_FRAME_WAVE_3, TOFU_FRAME_WAVE_2, TOFU_FRAME_WAVE_1};
                return wave[((int)(dt * 6.0f)) % 6];
            }
        }
        /* Natural blink every 4.4 s (half -> closed -> half over 0.24 s). */
        float phase = fmodf(now_s, 4.4f);
        if (phase < 0.0f) phase += 4.4f;
        if (phase > 4.16f && phase <= 4.22f) return TOFU_FRAME_BLINK_HALF;
        if (phase > 4.22f && phase <= 4.34f) return TOFU_FRAME_BLINK_CLOSED;
        if (phase > 4.34f) return TOFU_FRAME_BLINK_HALF;
        {
            static const tofu_frame_id_t idle[] = {TOFU_FRAME_IDLE_0, TOFU_FRAME_IDLE_1, TOFU_FRAME_IDLE_2, TOFU_FRAME_IDLE_3, TOFU_FRAME_IDLE_2, TOFU_FRAME_IDLE_1};
            return idle[((int)(now_s * 2.2f)) % 6];   /* gentle ping-pong sway */
        }
    }
    }
}
#endif

#define CAPTION_CARD_W 244
#define BTN_D 56

/* Replace common Unicode punctuation absent from Montserrat ASCII subsets
 * (em/en dash, curly quotes, ellipsis) so captions never show missing-glyph boxes. */
static void sanitize_caption(const char *src, char *dst, size_t cap)
{
    size_t out = 0;
    const unsigned char *p = (const unsigned char *)(src ? src : "");
    while (*p && out + 1 < cap) {
        if (p[0] == 0xE2 && p[1] == 0x80) {
            if (p[2] == 0x94 || p[2] == 0x93) {          /* em/en dash */
                dst[out++] = '-';
                p += 3;
                continue;
            } else if (p[2] == 0x98 || p[2] == 0x99) {   /* curly single quotes */
                dst[out++] = '\'';
                p += 3;
                continue;
            } else if (p[2] == 0x9C || p[2] == 0x9D) {   /* curly double quotes */
                dst[out++] = '"';
                p += 3;
                continue;
            } else if (p[2] == 0xA6 && out + 3 < cap) {  /* ellipsis */
                dst[out++] = '.';
                dst[out++] = '.';
                dst[out++] = '.';
                p += 3;
                continue;
            }
        }
        dst[out++] = (char)*p++;
    }
    dst[out] = '\0';
}

int muse_charm_ui_caption_width(void)
{
    return CAPTION_CARD_W - 28;
}

const lv_font_t *muse_charm_ui_caption_font(void)
{
    return &lv_font_montserrat_16;
}

static uint32_t aura_color_for(muse_mode_t mode, bool working)
{
    if (working && mode == MUSE_MODE_THINKING) return s_pal->aura_idle;
    switch (mode) {
    case MUSE_MODE_LISTENING: return s_pal->aura_listen;
    case MUSE_MODE_THINKING:  return s_pal->aura_think;
    case MUSE_MODE_SPEAKING:  return s_pal->aura_speak;
    case MUSE_MODE_ERROR:     return s_pal->aura_err;
    default:                  return s_pal->aura_idle;
    }
}

static uint32_t ring_color_for(muse_mode_t mode, bool working)
{
    if (working && mode == MUSE_MODE_THINKING) return 0xFFB067;
    switch (mode) {
    case MUSE_MODE_LISTENING: return s_pal->ring_listen;
    case MUSE_MODE_THINKING:  return s_pal->ring_think;
    case MUSE_MODE_SPEAKING:  return s_pal->ring_speak;
    case MUSE_MODE_ERROR:     return s_pal->ring_err;
    default:                  return s_pal->ring_idle;
    }
}

static void on_tofu_clicked(lv_event_t *e)
{
    (void)e;
    /* No make_happy: a touch is shy/kiss only, with no hop (Phase 2). */
    s_pet_start = -1.0f;   /* latched on next tick with current time */
}

static void on_call_clicked(lv_event_t *e)
{
    (void)e;
    muse_input_toggle_call();
}

static void on_mute_clicked(lv_event_t *e)
{
    (void)e;
    bool next = !muse_settings_speaker_on();
    muse_settings_set_speaker_on(next);
    if (muse_state_mode(NULL) == MUSE_MODE_IDLE) {
        muse_state_set_hint(next ? "Speaker on" : "Muted");
    }
}

/* In-call mic mute: tap to stop sending mic audio (loud rooms), tap again
 * to resume listening. Reply audio keeps playing either way. */
static void on_mic_clicked(lv_event_t *e)
{
    (void)e;
    (void)muse_voice_call_toggle_mic_mute();
    s_last_mic_muted = -1;   /* restyle on the next tick */
}

static void style_pill_btn(lv_obj_t *btn, uint32_t bg, uint32_t border)
{
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(border), 0);
}

void muse_charm_ui_apply_theme(bool dark)
{
    s_dark = dark;
    s_pal = dark ? &PAL_DARK : &PAL_LIGHT;
    if (!s_face) return;

    lv_obj_set_style_bg_color(s_face, lv_color_hex(s_pal->bg), 0);
    lv_obj_set_style_arc_color(s_halo, lv_color_hex(s_pal->ring_bg), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_top_pill, lv_color_hex(s_pal->pill_bg), 0);
    lv_obj_set_style_border_color(s_top_pill, lv_color_hex(s_pal->pill_border), 0);
    lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(s_pal->text), 0);
    lv_obj_set_style_text_color(s_batt_lbl, lv_color_hex(s_pal->text_dim), 0);
    if (s_ping_lbl) {
        lv_obj_set_style_bg_color(s_ping_lbl, lv_color_hex(s_pal->pill_bg), 0);
        s_last_ping[0] = '\0';   /* recolour next tick */
    }

    lv_obj_set_style_bg_color(s_cap_card, lv_color_hex(s_pal->pill_bg), 0);
    lv_obj_set_style_border_color(s_cap_card, lv_color_hex(s_pal->pill_border), 0);
    lv_obj_set_style_text_color(s_cap_lbl, lv_color_hex(s_pal->text), 0);
    lv_obj_set_style_text_color(s_rev_lbl, lv_color_hex(s_pal->text_dim), 0);

    style_pill_btn(s_call_btn, s_last_in_call ? s_pal->call_live_bg : s_pal->call_idle_bg,
                   s_last_in_call ? s_pal->call_live_bg : s_pal->pill_border);
    lv_obj_set_style_text_color(s_call_lbl,
                                lv_color_hex(s_last_in_call ? s_pal->call_live_fg : s_pal->call_idle_fg), 0);
    if (s_mute_btn) {
        style_pill_btn(s_mute_btn, s_last_speaker ? s_pal->btn_bg : s_pal->mute_off_bg, s_pal->pill_border);
        lv_obj_set_style_text_color(s_mute_lbl,
                                    lv_color_hex(s_last_speaker ? s_pal->text : s_pal->mute_off_fg), 0);
    }

    s_last_mic_muted = -1;   /* mic pill recolours next tick */
    s_last_mode = (muse_mode_t)-1;   /* force state colors refresh next tick */
}

void muse_charm_ui_pet(float now_s)
{
    s_pet_start = now_s;
    s_pet_until = now_s + 1.35f;
    s_pet_kind = (uint8_t)((s_pet_kind + 1u) % 2u);   /* shy, kiss, shy, ... */
}

static void flashlight_set(bool on)
{
    s_flash_on = on;
    if (s_flash_overlay) lv_obj_set_flag(s_flash_overlay, LV_OBJ_FLAG_HIDDEN, !on);
    if (muse_board && muse_board->set_brightness) {
        muse_board->set_brightness(on ? 100 : muse_settings_brightness());
    }
    if (on) muse_state_poke();   /* stay awake while lit */
}
static void on_flash_clicked(lv_event_t *e) { (void)e; flashlight_set(!s_flash_on); }
static void on_chat_clicked(lv_event_t *e) { (void)e; muse_latest_reply_goto("chat"); }

void muse_charm_ui_build(const muse_charm_cfg_t *cfg)
{
    s_face = cfg->face;
    s_w = cfg->width;
    s_h = cfg->height;
    s_dark = false;
    s_pal = &PAL_LIGHT;
    s_last_mode = (muse_mode_t)-1;
    s_last_in_call = false;
    s_last_speaker = true;
    s_last_caption[0] = '\0';
    s_last_status[0] = '\0';
    s_last_batt[0] = '\0';
    s_last_rev[0] = '\0';
    s_pet_start = 0;
    s_pet_until = 0;
    s_pet_kind = 1; /* first tap cycles to 0 (shy), then kiss */
    s_greet_start = -1.0f;
#if CONFIG_MUSE_TOFU_AVATAR
    s_last_frame = -1;
#endif

    lv_obj_set_style_bg_color(s_face, lv_color_hex(s_pal->bg), 0);
    lv_obj_set_style_bg_opa(s_face, LV_OPA_COVER, 0);

    /* Soft circular pastel backdrop aura behind Tofu. */
    s_aura_base_d = 236;
    s_last_aura_d = s_aura_base_d;
    s_aura = lv_obj_create(s_face);
    lv_obj_remove_style_all(s_aura);
    lv_obj_set_size(s_aura, s_aura_base_d, s_aura_base_d);
    lv_obj_set_style_radius(s_aura, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_aura, lv_color_hex(s_pal->aura_idle), 0);
    lv_obj_set_style_bg_opa(s_aura, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_aura, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(s_aura, LV_ALIGN_CENTER, 0, -2);

    /* Soft rim halo arc around the 412 px circular bezel. */
    int d = (s_w < s_h ? s_w : s_h) - 8;
    s_halo = lv_arc_create(s_face);
    lv_obj_set_size(s_halo, d, d);
    lv_obj_center(s_halo);
    lv_arc_set_bg_angles(s_halo, 0, 360);
    lv_arc_set_rotation(s_halo, 270);
    lv_arc_set_range(s_halo, 0, 1000);
    lv_arc_set_value(s_halo, 1000);
    lv_obj_remove_style(s_halo, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_halo, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_halo, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_halo, lv_color_hex(s_pal->ring_bg), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_halo, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_halo, true, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_halo, lv_color_hex(s_pal->ring_idle), LV_PART_INDICATOR);

    /* Tofu anime character — front and center! */
    s_tofu_base_y = 14;
    s_last_tofu_x = 0;
    s_last_tofu_y = s_tofu_base_y;
    s_tofu = lv_image_create(s_face);
#if CONFIG_MUSE_TOFU_AVATAR
    set_tofu_frame(TOFU_FRAME_IDLE_0);
#endif
    lv_obj_align(s_tofu, LV_ALIGN_CENTER, 0, s_tofu_base_y);
    lv_obj_add_flag(s_tofu, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_tofu, 24);
    lv_obj_add_event_cb(s_tofu, on_tofu_clicked, LV_EVENT_SHORT_CLICKED, NULL);
    if (cfg->on_volume_swipe) {
        lv_obj_add_event_cb(s_tofu, cfg->on_volume_swipe, LV_EVENT_ALL, NULL);
    }

    /* Three floating pastel thinking dots beside Tofu's head. */
    static const uint32_t DOT_COLS[3] = { 0xF49DB4, 0xB388FF, 0x62B6FF };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *dot = lv_obj_create(s_face);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 10, 10);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(DOT_COLS[i]), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
        lv_obj_align(dot, LV_ALIGN_CENTER, 58 + i * 15, -96);
        s_dots[i] = dot;
    }

    /* Top compact status pill inside the upper safe chord. */
    s_top_pill = lv_obj_create(s_face);
    lv_obj_remove_style_all(s_top_pill);
    lv_obj_remove_flag(s_top_pill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_top_pill, LV_SIZE_CONTENT, 28);
    lv_obj_set_style_radius(s_top_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_top_pill, lv_color_hex(s_pal->pill_bg), 0);
    lv_obj_set_style_bg_opa(s_top_pill, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_top_pill, 1, 0);
    lv_obj_set_style_border_color(s_top_pill, lv_color_hex(s_pal->pill_border), 0);
    lv_obj_set_style_pad_hor(s_top_pill, 12, 0);
    lv_obj_set_style_pad_ver(s_top_pill, 3, 0);
    lv_obj_set_flex_flow(s_top_pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_top_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_top_pill, 7, 0);
    lv_obj_align(s_top_pill, LV_ALIGN_TOP_MID, 0, 14);

    s_wifi_dot = lv_obj_create(s_top_pill);
    lv_obj_remove_style_all(s_wifi_dot);
    lv_obj_set_size(s_wifi_dot, 8, 8);
    lv_obj_set_style_radius(s_wifi_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_wifi_dot, lv_color_hex(0x4BD4A0), 0);
    lv_obj_set_style_bg_opa(s_wifi_dot, LV_OPA_COVER, 0);

    s_status_lbl = lv_label_create(s_top_pill);
    lv_obj_set_style_text_font(s_status_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(s_pal->text), 0);
    lv_label_set_text(s_status_lbl, "Tofu");

    s_batt_lbl = lv_label_create(s_top_pill);
    lv_obj_set_style_text_font(s_batt_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_batt_lbl, lv_color_hex(s_pal->text_dim), 0);
    lv_label_set_text(s_batt_lbl, "");

    /* Wi-Fi ping (gateway) + signal, so slow replies can be blamed
     * correctly: green fast, amber slow, red timeout/very slow. */
    s_ping_lbl = lv_label_create(s_face);
    lv_obj_set_style_text_font(s_ping_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_ping_lbl, lv_color_hex(s_pal->text_dim), 0);
    lv_obj_set_style_bg_color(s_ping_lbl, lv_color_hex(s_pal->pill_bg), 0);
    lv_obj_set_style_bg_opa(s_ping_lbl, LV_OPA_80, 0);
    lv_obj_set_style_radius(s_ping_lbl, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(s_ping_lbl, 8, 0);
    lv_obj_set_style_pad_ver(s_ping_lbl, 2, 0);
    lv_obj_remove_flag(s_ping_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_ping_lbl, LV_ALIGN_TOP_MID, 0, 48);
    lv_label_set_text(s_ping_lbl, "WiFi --ms");
    s_last_ping[0] = '\0';

    /* Left floating Call / Live Voice button (cleanly clear of Tofu). */
    s_call_btn = lv_obj_create(s_face);
    lv_obj_remove_style_all(s_call_btn);
    lv_obj_remove_flag(s_call_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_call_btn, BTN_D, BTN_D);
    lv_obj_set_style_radius(s_call_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_call_btn, lv_color_hex(s_pal->call_idle_bg), 0);
    lv_obj_set_style_bg_opa(s_call_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_call_btn, 2, 0);
    lv_obj_set_style_border_color(s_call_btn, lv_color_hex(s_pal->pill_border), 0);
    lv_obj_set_ext_click_area(s_call_btn, 14);
    lv_obj_align(s_call_btn, LV_ALIGN_CENTER, -132, 0);
    lv_obj_add_event_cb(s_call_btn, on_call_clicked, LV_EVENT_CLICKED, NULL);

    s_call_lbl = lv_label_create(s_call_btn);
    lv_obj_set_style_text_font(s_call_lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_call_lbl, lv_color_hex(s_pal->call_idle_fg), 0);
    lv_label_set_text(s_call_lbl, LV_SYMBOL_CALL);
    lv_obj_center(s_call_lbl);

    /* Right floating Volume / Mute button. */
    if (cfg->has_audio) {
        s_mute_btn = lv_obj_create(s_face);
        lv_obj_remove_style_all(s_mute_btn);
        lv_obj_remove_flag(s_mute_btn, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(s_mute_btn, BTN_D, BTN_D);
        lv_obj_set_style_radius(s_mute_btn, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_mute_btn, lv_color_hex(s_pal->btn_bg), 0);
        lv_obj_set_style_bg_opa(s_mute_btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_mute_btn, 2, 0);
        lv_obj_set_style_border_color(s_mute_btn, lv_color_hex(s_pal->pill_border), 0);
        lv_obj_set_ext_click_area(s_mute_btn, 14);
        lv_obj_align(s_mute_btn, LV_ALIGN_CENTER, 132, 0);
        lv_obj_add_event_cb(s_mute_btn, on_mute_clicked, LV_EVENT_CLICKED, NULL);

        s_mute_lbl = lv_label_create(s_mute_btn);
        lv_obj_set_style_text_font(s_mute_lbl, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(s_mute_lbl, lv_color_hex(s_pal->text), 0);
        lv_label_set_text(s_mute_lbl, LV_SYMBOL_VOLUME_MAX);
        lv_obj_center(s_mute_lbl);
    }

    /* Frosted translucent lower caption pill (hidden when empty). */
    s_cap_card = lv_obj_create(s_face);
    lv_obj_remove_style_all(s_cap_card);
    lv_obj_remove_flag(s_cap_card, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_width(s_cap_card, CAPTION_CARD_W);
    lv_obj_set_height(s_cap_card, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(s_cap_card, 92, 0);   /* a full 3-line page fits: no dots truncation */
    lv_obj_set_style_radius(s_cap_card, 18, 0);
    lv_obj_set_style_bg_color(s_cap_card, lv_color_hex(s_pal->pill_bg), 0);
    lv_obj_set_style_bg_opa(s_cap_card, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_cap_card, 1, 0);
    lv_obj_set_style_border_color(s_cap_card, lv_color_hex(s_pal->pill_border), 0);
    lv_obj_set_style_pad_hor(s_cap_card, 14, 0);
    lv_obj_set_style_pad_ver(s_cap_card, 7, 0);
    lv_obj_align(s_cap_card, LV_ALIGN_BOTTOM_MID, 0, -48);
    lv_obj_add_flag(s_cap_card, LV_OBJ_FLAG_HIDDEN);

    s_cap_lbl = lv_label_create(s_cap_card);
    lv_obj_set_width(s_cap_lbl, CAPTION_CARD_W - 28);
    lv_obj_set_style_text_font(s_cap_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_cap_lbl, lv_color_hex(s_pal->text), 0);
    lv_obj_set_style_text_align(s_cap_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(s_cap_lbl, 2, 0);
    lv_label_set_long_mode(s_cap_lbl, LV_LABEL_LONG_MODE_WRAP);   /* wheel pages whole lines; never dots */
    lv_label_set_text(s_cap_lbl, "");

    s_rev_lbl = lv_label_create(s_face);
    lv_obj_set_style_text_font(s_rev_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_rev_lbl, lv_color_hex(s_pal->text_dim), 0);
    lv_obj_remove_flag(s_rev_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_rev_lbl, LV_ALIGN_BOTTOM_MID, 0, -22);
    lv_obj_add_flag(s_rev_lbl, LV_OBJ_FLAG_HIDDEN);

    /* Flashlight: tap the sun button for a full-white max-brightness screen,
     * tap anywhere on the white to turn it off (brightness restored). */
    s_flash_btn = lv_obj_create(s_face);
    lv_obj_remove_style_all(s_flash_btn);
    lv_obj_remove_flag(s_flash_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_flash_btn, 44, 44);
    lv_obj_set_style_radius(s_flash_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_flash_btn, lv_color_hex(s_pal->btn_bg), 0);
    lv_obj_set_style_bg_opa(s_flash_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_flash_btn, 2, 0);
    lv_obj_set_style_border_color(s_flash_btn, lv_color_hex(s_pal->pill_border), 0);
    lv_obj_set_ext_click_area(s_flash_btn, 12);
    lv_obj_align(s_flash_btn, LV_ALIGN_CENTER, 118, 92);
    lv_obj_add_event_cb(s_flash_btn, on_flash_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *flash_lbl = lv_label_create(s_flash_btn);
    lv_obj_set_style_text_font(flash_lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(flash_lbl, lv_color_hex(s_pal->text), 0);
    lv_label_set_text(flash_lbl, LV_SYMBOL_EYE_OPEN);
    lv_obj_center(flash_lbl);

    /* CHAT: clearly visible entry to the live main-chat page (it used to be
     * only the renamed History tile, four swipes left of the face). */
    lv_obj_t *chat_btn = lv_obj_create(s_face);
    lv_obj_remove_style_all(chat_btn);
    lv_obj_remove_flag(chat_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(chat_btn, 84, 44);
    lv_obj_set_style_radius(chat_btn, 22, 0);
    lv_obj_set_style_bg_color(chat_btn, lv_color_hex(0xa77dff), 0);
    lv_obj_set_style_bg_opa(chat_btn, LV_OPA_COVER, 0);
    lv_obj_set_ext_click_area(chat_btn, 12);
    lv_obj_align(chat_btn, LV_ALIGN_CENTER, -108, 92);
    lv_obj_add_event_cb(chat_btn, on_chat_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *chat_lbl = lv_label_create(chat_btn);
    lv_obj_set_style_text_font(chat_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(chat_lbl, lv_color_white(), 0);
    lv_label_set_text(chat_lbl, "CHAT");
    lv_obj_center(chat_lbl);

    /* In-call mic mute pill: only visible during a hands-free call, so it
     * never competes with the speaker-mute button outside one. Red and
     * labelled "Mic muted" while muted; tap again to unmute. */
    s_mic_btn = lv_obj_create(s_face);
    lv_obj_remove_style_all(s_mic_btn);
    lv_obj_remove_flag(s_mic_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_mic_btn, 124, 44);
    lv_obj_set_style_radius(s_mic_btn, 22, 0);
    lv_obj_set_style_bg_color(s_mic_btn, lv_color_hex(s_pal->btn_bg), 0);
    lv_obj_set_style_bg_opa(s_mic_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_mic_btn, 2, 0);
    lv_obj_set_style_border_color(s_mic_btn, lv_color_hex(s_pal->pill_border), 0);
    lv_obj_set_ext_click_area(s_mic_btn, 12);
    lv_obj_align(s_mic_btn, LV_ALIGN_CENTER, 0, -122);
    lv_obj_add_event_cb(s_mic_btn, on_mic_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_mic_btn, LV_OBJ_FLAG_HIDDEN);
    s_mic_lbl = lv_label_create(s_mic_btn);
    lv_obj_set_style_text_font(s_mic_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_mic_lbl, lv_color_hex(s_pal->text), 0);
    lv_label_set_text(s_mic_lbl, "Mute mic");
    lv_obj_center(s_mic_lbl);
    s_last_mic_muted = -1;

    s_flash_overlay = lv_obj_create(s_face);
    lv_obj_remove_style_all(s_flash_overlay);
    lv_obj_set_size(s_flash_overlay, s_w, s_h);
    lv_obj_center(s_flash_overlay);
    lv_obj_set_style_bg_color(s_flash_overlay, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(s_flash_overlay, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(s_flash_overlay, on_flash_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_flash_overlay, LV_OBJ_FLAG_HIDDEN);
    s_flash_on = false;
}

/* Integer sine: sin(now_s * milli/1000) * 256, 64-entry table. */
static int sin_q8(float now_s, int milli)
{
    static const int8_t tab[16] = {0,25,50,74,98,120,141,160,177,192,204,213,221,226,230,231};
    int phase = (int)(now_s * (float)milli * 0.010186f) & 63;  /* turns*64 approx */
    int q = phase >> 4, r = phase & 15;
    int v = (q & 1) ? tab[15 - r] : tab[r];
    return ((q & 2) ? -v : v) * 256 / 231;
}

void muse_charm_ui_tick(muse_mode_t mode, float now_s, float level, float happy,
                        bool in_call, bool working, const char *caption,
                        const char *review_pos, bool wifi_ok, int battery_pct,
                        bool usb_power, bool charging, bool speaker_on,
                        bool paired, const char *ble_name,
                        int wifi_ping_ms, int wifi_rssi)
{
    if (!s_face) return;
    if (s_flash_on) muse_state_poke();

    if (s_greet_start < 0.0f) {
        s_greet_start = now_s;
    }
    if (s_pet_start < 0.0f) {
        muse_charm_ui_pet(now_s);
    }

    /* Update per-mode colors & bezel halo. */
    if (mode != s_last_mode) {
        s_last_mode = mode;
        lv_obj_set_style_bg_color(s_aura, lv_color_hex(aura_color_for(mode, working)), 0);
        lv_obj_set_style_arc_color(s_halo, lv_color_hex(ring_color_for(mode, working)), LV_PART_INDICATOR);
    }

    /* Bezel halo: gentle full ring when idle, spinning pastel arc when thinking,
     * audio-reactive progress ring when listening/speaking. */
    {
        static int s_halo_a0 = -1, s_halo_a1 = -1;
        int a0 = 0, a1 = 360;
        if (mode == MUSE_MODE_THINKING) {
            a0 = ((int)(now_s * 240.0f) / 6 * 6) % 360;  /* 6-degree steps: fewer dirty rects */
            a1 = a0 + 84;
        } else if (mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_SPEAKING) {
            int span = 120 + (int)(level * 240.0f);
            if (span > 360) span = 360;
            span = span / 8 * 8;
            a0 = 360 - span / 2; a1 = span / 2;
        }
        if (a0 != s_halo_a0 || a1 != s_halo_a1) {
            s_halo_a0 = a0; s_halo_a1 = a1;
            lv_arc_set_angles(s_halo, a0, a1);
        }
    }

    /* Animate Tofu's pose & pastel aura disc. */
    int tx = 0;
    int ty = s_tofu_base_y;
    int aura_d = s_aura_base_d;

    if (mode == MUSE_MODE_LISTENING) {
        ty -= 3 + (int)(level * 4.0f);
        aura_d = s_aura_base_d + 8 + (int)(level * 26.0f);
    } else if (mode == MUSE_MODE_THINKING) {
        tx = sin_q8(now_s, 2200) * 2 / 256;
        ty -= (sin_q8(now_s, 2000) + 256) * 2 / 256;
        aura_d = s_aura_base_d + sin_q8(now_s, 2600) * 8 / 256;
    } else if (mode == MUSE_MODE_SPEAKING) {
        int sn = sin_q8(now_s, 5000); if (sn < 0) sn = -sn;
        ty -= (int)(level * 6.0f) + sn * 3 / 512;
        aura_d = s_aura_base_d + 6 + (int)(level * 22.0f);
    } else {
        int sn = sin_q8(now_s, 2100);
        ty += sn * 5 / 512;
        aura_d = s_aura_base_d + sn * 4 / 256;
    }

    /* Touch reaction (shy/kiss) in place: no hop, and a happy state from a
     * finished turn never poses as a touch. Gentle breathing above stays. */
    (void)happy;
    bool petting = s_pet_until > now_s;
    bool greeting = (mode == MUSE_MODE_IDLE) && (now_s - s_greet_start >= 0.0f)
                    && (now_s - s_greet_start < 2.2f);

#if CONFIG_MUSE_TOFU_AVATAR
    tofu_frame_id_t frame = select_tofu_frame(mode, now_s, level, petting, greeting);
    set_tofu_frame(frame);
    ty += g_tofu_frames[frame].y_off;
#else
    (void)greeting;
#endif

    /* Smooth motion: ease position/aura toward targets instead of snapping
     * with the audio level (level itself is EMA-smoothed first). */
    {
        static float s_level_smooth, s_tx_f, s_ty_f, s_aura_f;
        static bool s_smooth_init;
        if (!s_smooth_init) { s_tx_f = tx; s_ty_f = ty; s_aura_f = aura_d; s_smooth_init = true; }
        s_level_smooth += (level - s_level_smooth) * 0.25f;
        (void)s_level_smooth;
        s_tx_f += (tx - s_tx_f) * 0.35f;
        s_ty_f += (ty - s_ty_f) * 0.35f;
        s_aura_f += (aura_d - s_aura_f) * 0.25f;
        tx = (int)lroundf(s_tx_f); ty = (int)lroundf(s_ty_f); aura_d = (int)lroundf(s_aura_f);
    }
    if (tx != s_last_tofu_x || ty != s_last_tofu_y) {
        s_last_tofu_x = tx;
        s_last_tofu_y = ty;
        lv_obj_align(s_tofu, LV_ALIGN_CENTER, tx, ty);
    }
    if (aura_d != s_last_aura_d) {
        s_last_aura_d = aura_d;
        lv_obj_set_size(s_aura, aura_d, aura_d);
    }

    /* Thinking sparkles beside Tofu's head. */
    bool show_dots = (mode == MUSE_MODE_THINKING);
    {
        static bool s_dots_shown;
        static int s_dot_dy[3] = {999, 999, 999};
        if (show_dots != s_dots_shown) {
            s_dots_shown = show_dots;
            for (int i = 0; i < 3; i++) lv_obj_set_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN, !show_dots);
        }
        if (show_dots) for (int i = 0; i < 3; i++) {
            int dy = sin_q8(now_s - (float)i * 0.173f, 5200) * 6 / 256;
            if (dy != s_dot_dy[i]) { s_dot_dy[i] = dy; lv_obj_align(s_dots[i], LV_ALIGN_CENTER, 58 + i * 15, -104 + dy); }
        }
    }

    /* Call button visual state. */
    if (in_call != s_last_in_call) {
        s_last_in_call = in_call;
        style_pill_btn(s_call_btn, in_call ? s_pal->call_live_bg : s_pal->call_idle_bg,
                       in_call ? s_pal->call_live_bg : s_pal->pill_border);
        lv_obj_set_style_text_color(s_call_lbl,
                                    lv_color_hex(in_call ? s_pal->call_live_fg : s_pal->call_idle_fg), 0);
        lv_label_set_text(s_call_lbl, in_call ? LV_SYMBOL_CLOSE : LV_SYMBOL_CALL);
    }

    /* Speaker / Mute button visual state. */
    if (s_mute_btn && speaker_on != s_last_speaker) {
        s_last_speaker = speaker_on;
        style_pill_btn(s_mute_btn, speaker_on ? s_pal->btn_bg : s_pal->mute_off_bg, s_pal->pill_border);
        lv_obj_set_style_text_color(s_mute_lbl,
                                    lv_color_hex(speaker_on ? s_pal->text : s_pal->mute_off_fg), 0);
        lv_label_set_text(s_mute_lbl, speaker_on ? LV_SYMBOL_VOLUME_MAX : LV_SYMBOL_MUTE);
    }

    /* In-call mic mute pill: visible only in a hands-free call (in_call
     * already excludes PTT turns), red while the mic is muted. */
    bool mic_muted = in_call && muse_voice_call_mic_muted();
    if (s_mic_btn) {
        lv_obj_set_flag(s_mic_btn, LV_OBJ_FLAG_HIDDEN, !in_call);
        if ((int)mic_muted != s_last_mic_muted) {
            s_last_mic_muted = (int)mic_muted;
            style_pill_btn(s_mic_btn, mic_muted ? s_pal->call_live_bg : s_pal->btn_bg,
                           mic_muted ? s_pal->call_live_bg : s_pal->pill_border);
            lv_obj_set_style_text_color(s_mic_lbl,
                                        lv_color_hex(mic_muted ? s_pal->call_live_fg : s_pal->text), 0);
            lv_label_set_text(s_mic_lbl, mic_muted ? "Mic muted" : "Mute mic");
            lv_obj_center(s_mic_lbl);
        }
    }

    /* Top status pill: Wi-Fi dot + state label + battery. */
    {
        static int s_wifi_dot_state = -1;
        if ((int)wifi_ok != s_wifi_dot_state) {
            s_wifi_dot_state = wifi_ok;
            lv_obj_set_style_bg_color(s_wifi_dot, lv_color_hex(wifi_ok ? 0x4BD4A0 : 0xF48A6B), 0);
        }
    }
    const char *st = "Tofu";
    if (!paired && ble_name && ble_name[0]) {
        st = ble_name;
    } else if (mic_muted && mode == MUSE_MODE_LISTENING) {
        st = "Mic muted";
    } else if (mode == MUSE_MODE_LISTENING) {
        st = "Listening";
    } else if (mode == MUSE_MODE_THINKING) {
        st = working ? "Working" : "Thinking";
    } else if (mode == MUSE_MODE_SPEAKING) {
        st = in_call ? "Speaking" : "Reply";
    } else if (in_call) {
        st = "Live";
    } else if (mode == MUSE_MODE_ERROR) {
        st = "Offline";
    }
    if (strcmp(st, s_last_status) != 0) {
        strlcpy(s_last_status, st, sizeof(s_last_status));
        lv_label_set_text(s_status_lbl, s_last_status);
    }

    char bbuf[24] = "";
    if (battery_pct >= 0) {
        snprintf(bbuf, sizeof(bbuf), "%s%d%%", (usb_power || charging) ? LV_SYMBOL_CHARGE " " : "", battery_pct);
    } else if (usb_power) {
        strlcpy(bbuf, LV_SYMBOL_CHARGE, sizeof(bbuf));
    }
    if (strcmp(bbuf, s_last_batt) != 0) {
        strlcpy(s_last_batt, bbuf, sizeof(s_last_batt));
        lv_label_set_text(s_batt_lbl, s_last_batt);
        lv_obj_set_flag(s_batt_lbl, LV_OBJ_FLAG_HIDDEN, bbuf[0] == '\0');
    }

    if (s_ping_lbl) {
        static int s_ping_key[3] = {999, 999, 999};
        if (s_ping_key[0] == wifi_ok && s_ping_key[1] == wifi_ping_ms && s_ping_key[2] == wifi_rssi) goto ping_done;
        s_ping_key[0] = wifi_ok; s_ping_key[1] = wifi_ping_ms; s_ping_key[2] = wifi_rssi;
        char pbuf[40];
        if (!wifi_ok) snprintf(pbuf, sizeof(pbuf), "WiFi off");
        else if (wifi_ping_ms == -1) snprintf(pbuf, sizeof(pbuf), "WiFi timeout %ddBm", wifi_rssi);
        else if (wifi_ping_ms < 0) snprintf(pbuf, sizeof(pbuf), "WiFi --ms %ddBm", wifi_rssi);
        else snprintf(pbuf, sizeof(pbuf), "WiFi %dms %ddBm", wifi_ping_ms, wifi_rssi);
        if (strcmp(pbuf, s_last_ping) != 0) {
            strlcpy(s_last_ping, pbuf, sizeof(s_last_ping));
            lv_label_set_text(s_ping_lbl, s_last_ping);
            lv_obj_align(s_ping_lbl, LV_ALIGN_TOP_MID, 0, 48);
            uint32_t col = !wifi_ok || wifi_ping_ms == -1 || wifi_ping_ms >= 200 ? 0xD6455D :
                           wifi_ping_ms >= 80 ? 0xD98A00 : 0x1E9E6A;
            if (wifi_ok && wifi_ping_ms < -1) col = s_pal->text_dim;
            lv_obj_set_style_text_color(s_ping_lbl, lv_color_hex(col), 0);
        }
        ping_done:;
    }

    /* Clean translucent lower caption card. */
    static char s_last_raw_cap[MUSE_CAPTION_MAX];
    if (strcmp(caption ? caption : "", s_last_raw_cap) != 0) {
        strlcpy(s_last_raw_cap, caption ? caption : "", sizeof(s_last_raw_cap));
        char clean_cap[MUSE_CAPTION_MAX];
        sanitize_caption(caption, clean_cap, sizeof(clean_cap));
        if (strcmp(clean_cap, s_last_caption) != 0) {
        strlcpy(s_last_caption, clean_cap, sizeof(s_last_caption));
            lv_label_set_text(s_cap_lbl, s_last_caption);
            lv_obj_set_flag(s_cap_card, LV_OBJ_FLAG_HIDDEN, s_last_caption[0] == '\0');
        }
    }

    const char *rev = review_pos ? review_pos : "";
    if (strcmp(rev, s_last_rev) != 0) {
        strlcpy(s_last_rev, rev, sizeof(s_last_rev));
        lv_label_set_text(s_rev_lbl, s_last_rev);
        lv_obj_set_flag(s_rev_lbl, LV_OBJ_FLAG_HIDDEN, s_last_rev[0] == '\0');
    }
}
